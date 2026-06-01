#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <time.h>
#include <stdatomic.h>
#include <errno.h>
#include <lkl.h>
#include <lkl_host.h>
#include "pacing.h"
#include "netio.h"
#include "main.h"
#include "log.h"

/* ------------------------------------------------------------------ */
/* Lock-free SPSC ring buffer (generic, parameterised by pointers)     */
/* ------------------------------------------------------------------ */

/* Producer: insert at tail.  Returns 1 on success, 0 if full. */
static int spsc_enqueue(struct pacing_entry *q, _Atomic int *head,
			_Atomic int *tail, _Atomic uint64_t *bytes,
			int cap, void *data, int len)
{
	int t = atomic_load_explicit(tail, memory_order_relaxed);
	int next = (t + 1) % cap;
	int h = atomic_load_explicit(head, memory_order_acquire);

	if (next == h)
		return 0;	/* full */

	q[t].data  = data;
	q[t].len   = len;

	atomic_fetch_add(bytes, (uint64_t)len);
	atomic_store_explicit(tail, next, memory_order_release);
	return 1;
}

/* Consumer: peek at head WITHOUT freeing or advancing.
 * Returns 1 on success (writes data/len), 0 if empty. */
static int spsc_peek(struct pacing_entry *q, _Atomic int *head,
		     _Atomic int *tail, void **data, int *len)
{
	int h = atomic_load_explicit(head, memory_order_relaxed);
	int t = atomic_load_explicit(tail, memory_order_acquire);

	if (h == t)
		return 0;	/* empty */

	*data  = q[h].data;
	*len   = q[h].len;
	return 1;
}

/* Consumer: free head entry and advance head.
 * Only call AFTER confirming TX success — otherwise the entry
 * stays in queue for retry (no UAF). */
static void spsc_consume(struct pacing_entry *q, _Atomic int *head,
			 int cap, int len,
			 _Atomic uint64_t *bytes)
{
	int h = atomic_load_explicit(head, memory_order_relaxed);
	int next = (h + 1) % cap;

	free(q[h].data);
	atomic_fetch_sub(bytes, (uint64_t)len);
	atomic_store_explicit(head, next, memory_order_release);
}

static int spsc_empty(_Atomic int *head, _Atomic int *tail)
{
	return atomic_load_explicit(head, memory_order_acquire) ==
	       atomic_load_explicit(tail, memory_order_acquire);
}

static void spsc_drain_all(struct pacing_entry *q, _Atomic int *head,
			   _Atomic int *tail, int cap,
			   _Atomic uint64_t *bytes)
{
	while (!spsc_empty(head, tail)) {
		int h = atomic_load_explicit(head, memory_order_relaxed);

		free(q[h].data);
		atomic_store_explicit(head, (h + 1) % cap,
				      memory_order_release);
	}
	atomic_store_explicit(bytes, 0, memory_order_relaxed);
}

/* ------------------------------------------------------------------ */
/* Per-class helpers for the drain loop                                */
/* ------------------------------------------------------------------ */

static inline int tcp_empty(struct pacing *p)
{
	return spsc_empty(&p->tcp_head, &p->tcp_tail);
}

static inline int non_tcp_empty(struct pacing *p)
{
	return spsc_empty(&p->non_tcp_head, &p->non_tcp_tail);
}

static inline int tcp_peek(struct pacing *p, void **data, int *len)
{
	return spsc_peek(p->tcp_queue, &p->tcp_head, &p->tcp_tail,
			 data, len);
}

static inline int non_tcp_peek(struct pacing *p, void **data, int *len)
{
	return spsc_peek(p->non_tcp_queue, &p->non_tcp_head, &p->non_tcp_tail,
			 data, len);
}

static inline void tcp_consume(struct pacing *p, int len)
{
	spsc_consume(p->tcp_queue, &p->tcp_head,
		     p->tcp_capacity, len, &p->tcp_bytes);
}

static inline void non_tcp_consume(struct pacing *p, int len)
{
	spsc_consume(p->non_tcp_queue, &p->non_tcp_head,
		     p->non_tcp_capacity, len, &p->non_tcp_bytes);
}

/* ------------------------------------------------------------------ */
/* Stats helpers (called from drain thread only)                       */
/* ------------------------------------------------------------------ */

static void stats_tx(struct pacing *p, int len, int class)
{
	atomic_fetch_add(&p->stats.bytes_sent_total, (uint64_t)len);
	atomic_fetch_add(&p->stats.pkts_sent_total, 1ULL);
	if (class == PACING_CLASS_TCP) {
		atomic_fetch_add(&p->stats.bytes_sent_tcp, (uint64_t)len);
		atomic_fetch_add(&p->stats.pkts_sent_tcp, 1ULL);
	}
}

/* ------------------------------------------------------------------ */
/* Drain loop (runs in dedicated host thread)                          */
/* ------------------------------------------------------------------ */

/*
 * Three-round scheduling:
 *
 *   Round 1: Drain TCP, reserving space for non-TCP only when both
 *            classes have queued data.
 *   Round 2: Drain non-TCP.  If TCP was emptied in Round 1, non-TCP
 *            gets the remaining pacing_burst budget (full bandwidth).
 *            If TCP still has data, non-TCP is capped at its
 *            configured max_non_tcp_pct share.
 *   Round 3: Reclaim — if non-TCP didn't use its full reservation,
 *            TCP takes the remainder.
 *
 * Rate enforcement: nanosleep(batch_bytes / BW_bytes) after each
 * tick so the average egress rate matches the WAN bandwidth.
 */
static void pacing_drain(struct pacing *p)
{
	void *data;
	int len;
	uint64_t batch = 0;
	uint64_t non_tcp_batch = 0;
	int burst;

	burst = atomic_load_explicit(&p->pacing_burst, memory_order_relaxed);
	if (burst <= 0)
		burst = 1500;	/* safety: at least 1 MTU */

	/*
	 * Snapshot queue state.  The drain thread is the sole consumer,
	 * so these stay accurate throughout the tick.
	 */
	int has_tcp     = !tcp_empty(p);
	int has_non_tcp = !non_tcp_empty(p);

	/*
	 * Reservation: only when both classes actively compete for
	 * bandwidth.  When only one class has data, it gets the full
	 * pacing_burst — no bandwidth is wasted.
	 */
	int non_tcp_reserve = (has_tcp && has_non_tcp)
		? (int)((uint64_t)burst * (uint64_t)p->max_non_tcp_pct / 100ULL)
		: 0;

	/*
	 * Round 1: Drain TCP, leaving reservation if non-TCP present.
	 */
	{
		uint64_t limit;

		limit = (uint64_t)burst;
		if (has_tcp && has_non_tcp)
			limit -= (uint64_t)non_tcp_reserve;

		while (tcp_peek(p, &data, &len) &&
		       batch + (uint64_t)len <= limit) {
			if (ipacc_netio_tx(p->wan_nio, data, len) <= 0)
				break;		/* EAGAIN — retry next tick */
			tcp_consume(p, len);
			stats_tx(p, len, PACING_CLASS_TCP);
			batch += len;
		}
	}

	/*
	 * Round 2: Non-TCP.
	 *
	 * Dynamic cap: if TCP was drained in Round 1, non-TCP gets the
	 * remaining budget (no waste).  If TCP still has data, non-TCP
	 * is capped at its configured share.
	 */
	{
		int tcp_still_has = !tcp_empty(p);
		uint64_t non_tcp_cap = tcp_still_has
			? (uint64_t)non_tcp_reserve
			: (uint64_t)burst - batch;

		while (non_tcp_peek(p, &data, &len) &&
		       batch + (uint64_t)len <= (uint64_t)burst &&
		       non_tcp_batch + (uint64_t)len <= non_tcp_cap) {
			if (ipacc_netio_tx(p->wan_nio, data, len) <= 0)
				break;
			non_tcp_consume(p, len);
			stats_tx(p, len, PACING_CLASS_NON_TCP);
			batch += len;
			non_tcp_batch += len;
		}
	}

	/*
	 * Round 3: Reclaim.  If non-TCP didn't use its full
	 * reservation, TCP can take the remainder.
	 */
	while (tcp_peek(p, &data, &len) &&
	       batch + (uint64_t)len <= (uint64_t)burst) {
		if (ipacc_netio_tx(p->wan_nio, data, len) <= 0)
			break;
		tcp_consume(p, len);
		stats_tx(p, len, PACING_CLASS_TCP);
		batch += len;
	}

	/* Rate enforcement: sleep for the serialisation time of the batch */
	if (batch > 0) {
		uint64_t ns = batch * 1000000000ULL / p->bw_bytes;

		if (ns > 0) {
			struct timespec ts = {
				.tv_sec  = (time_t)(ns / 1000000000ULL),
				.tv_nsec = (long)(ns % 1000000000ULL)
			};

			while (nanosleep(&ts, &ts) == -1 && errno == EINTR)
				;	/* EINTR: resume with remaining time */
		}
	} else {
		int ival = atomic_load_explicit(&p->pacing_interval_us,
						memory_order_relaxed);

		if (ival > 0) {
			struct timespec ts = {
				.tv_sec  = 0,
				.tv_nsec = (long)((uint64_t)ival * 1000ULL)
			};

			while (nanosleep(&ts, &ts) == -1 && errno == EINTR)
				; /* EINTR: resume with remaining time */
		}
	}
}

static void drain_thread(void *arg)
{
	struct pacing *p = arg;
	int running = 1;

	while (running) {
		pacing_drain(p);
		running = atomic_load_explicit(&p->drain_running,
					       memory_order_acquire);
	}

	/* Final drain before exit */
	pacing_drain(p);
}

/* ------------------------------------------------------------------ */
/* Public API                                                          */
/* ------------------------------------------------------------------ */

static void resolve_defaults(struct pacing_cfg *cfg)
{
	if (cfg->pacing_burst <= 0)
		cfg->pacing_burst = 100000;	/* 100 KB */
	if (cfg->pacing_interval_us <= 0)
		cfg->pacing_interval_us = 1000;	/* 1 ms */
	else if (cfg->pacing_interval_us > 999999)
		cfg->pacing_interval_us = 999999;
	if (cfg->queue_factor <= 0)
		cfg->queue_factor = 8;
	if (cfg->max_non_tcp_pct <= 0 || cfg->max_non_tcp_pct > 100)
		cfg->max_non_tcp_pct = 10;
}

int pacing_init(struct pacing *p, const struct pacing_cfg *cfg,
		struct ipacc_netio *wan_nio)
{
	uint64_t bdp;
	int tcp_pkts;
	struct pacing_cfg resolved = *cfg;

	/*
	 * _Atomic int may require libatomic emulation on 32-bit platforms
	 * lacking native 32-bit atomics (e.g. ARMv6, i486).
	 */
	if (!atomic_is_lock_free(&p->tcp_head)) {
		ipacc_log(LOG_ERR,
			  "pacing: _Atomic int not lock-free on this platform");
		return -1;
	}

	memset(p, 0, sizeof(*p));

	/* Resolve auto defaults */
	resolve_defaults(&resolved);

	p->bw_bytes = resolved.wan_bandwidth_bps / 8;
	if (p->bw_bytes == 0) {
		ipacc_log(LOG_ERR, "pacing: wan_bandwidth_bps too small");
		return -1;
	}

	atomic_store(&p->pacing_burst, resolved.pacing_burst);
	atomic_store(&p->pacing_interval_us, resolved.pacing_interval_us);
	p->max_non_tcp_pct = resolved.max_non_tcp_pct;

	/*
	 * TCP queue sizing:
	 *   capacity = max(pacing_burst × queue_factor,  BDP / 4)
	 *
	 * pacing_burst × queue_factor covers pacing jitter and
	 * statistical multiplexing of multiple TCP flows.
	 * BDP / 4 absorbs large-window bursts from BBR probe_bw
	 * (1.25× gain) and non-pacing congestion-control algorithms.
	 *
	 * Clamped to [128, 16384] packets.
	 */
	bdp = BDP_BYTES(resolved.wan_bandwidth_bps, resolved.wan_rtt_ms);
	{
		uint64_t tcp_bytes;
		uint64_t bdp_floor;
		int factor;

		factor = resolved.queue_factor;
		tcp_bytes = (uint64_t)resolved.pacing_burst *
			    (uint64_t)factor;
		bdp_floor = bdp / 4ULL;

		if (bdp_floor > tcp_bytes)
			tcp_bytes = bdp_floor;

		tcp_pkts = (int)(tcp_bytes / 1500ULL);
		if (tcp_pkts < 128)
			tcp_pkts = 128;
		if (tcp_pkts > 16384)
			tcp_pkts = 16384;
	}

	p->tcp_capacity = tcp_pkts;
	p->tcp_queue = calloc((size_t)tcp_pkts, sizeof(struct pacing_entry));
	if (!p->tcp_queue)
		return -1;
	atomic_store(&p->tcp_head, 0);
	atomic_store(&p->tcp_tail, 0);
	atomic_store(&p->tcp_bytes, 0);

	/*
	 * Non-TCP queue: fixed 128 packets.  Non-TCP traffic (ARP, ICMP,
	 * DNS, UDP) has no congestion control and produces far smaller
	 * bursts than TCP.  128 pkts ≈ 192 KB is generous.
	 */
	p->non_tcp_capacity = 128;
	p->non_tcp_queue = calloc(128, sizeof(struct pacing_entry));
	if (!p->non_tcp_queue) {
		free(p->tcp_queue);
		p->tcp_queue = NULL;
		return -1;
	}
	atomic_store(&p->non_tcp_head, 0);
	atomic_store(&p->non_tcp_tail, 0);
	atomic_store(&p->non_tcp_bytes, 0);

	p->wan_nio = wan_nio;

	atomic_store(&p->drain_running, 1);
	p->drain_tid = lkl_host_ops.thread_create(drain_thread, p);
	if (!p->drain_tid) {
		free(p->non_tcp_queue);
		p->non_tcp_queue = NULL;
		free(p->tcp_queue);
		p->tcp_queue = NULL;
		return -1;
	}

	ipacc_log(LOG_INFO,
		  "pacing: enabled bw=%llubps rtt=%dms "
		  "burst=%dB interval=%dus tcp_q=%d non_tcp_q=%d "
		  "max_non_tcp=%d%%",
		  (unsigned long long)resolved.wan_bandwidth_bps,
		  resolved.wan_rtt_ms,
		  resolved.pacing_burst,
		  resolved.pacing_interval_us,
		  p->tcp_capacity, p->non_tcp_capacity,
		  p->max_non_tcp_pct);

	return 0;
}

void pacing_stop(struct pacing *p)
{
	if (!p)
		return;

	atomic_store(&p->drain_running, 0);
	if (p->drain_tid) {
		lkl_host_ops.thread_join(p->drain_tid);
		p->drain_tid = 0;
	}
}

void pacing_destroy(struct pacing *p)
{
	if (!p)
		return;

	pacing_stop(p);

	/* Drain thread has joined — queue access is now single-threaded */
	spsc_drain_all(p->tcp_queue, &p->tcp_head, &p->tcp_tail,
		       p->tcp_capacity, &p->tcp_bytes);
	free(p->tcp_queue);
	p->tcp_queue = NULL;

	spsc_drain_all(p->non_tcp_queue, &p->non_tcp_head, &p->non_tcp_tail,
		       p->non_tcp_capacity, &p->non_tcp_bytes);
	free(p->non_tcp_queue);
	p->non_tcp_queue = NULL;

	memset(p, 0, sizeof(*p));
}

int pacing_enqueue(struct pacing *p, void *pkt, int len, int class)
{
	struct pacing_entry *q;
	_Atomic int *head, *tail;
	_Atomic uint64_t *bytes;
	int cap;
	void *copy;

	/* Select the target queue */
	if (class == PACING_CLASS_TCP) {
		q     = p->tcp_queue;
		head  = &p->tcp_head;
		tail  = &p->tcp_tail;
		bytes = &p->tcp_bytes;
		cap   = p->tcp_capacity;
	} else {
		q     = p->non_tcp_queue;
		head  = &p->non_tcp_head;
		tail  = &p->non_tcp_tail;
		bytes = &p->non_tcp_bytes;
		cap   = p->non_tcp_capacity;
	}

	/* Copy packet for asynchronous ownership transfer */
	copy = malloc(len);
	if (!copy) {
		atomic_fetch_add(&p->stats.bytes_dropped, (uint64_t)len);
		atomic_fetch_add(&p->stats.pkts_dropped, 1ULL);
		return -1;
	}
	memcpy(copy, pkt, len);

	if (!spsc_enqueue(q, head, tail, bytes, cap, copy, len)) {
		free(copy);
		atomic_fetch_add(&p->stats.bytes_dropped, (uint64_t)len);
		atomic_fetch_add(&p->stats.pkts_dropped, 1ULL);
		return -1;
	}

	/* Track peak queue depth across both queues */
	{
		uint64_t tb = atomic_load_explicit(&p->tcp_bytes,
						   memory_order_relaxed);
		uint64_t nb = atomic_load_explicit(&p->non_tcp_bytes,
						   memory_order_relaxed);
		uint64_t total = tb + nb;

		if (total > p->stats.bytes_queued_max)
			p->stats.bytes_queued_max = total;
	}

	return 0;
}
