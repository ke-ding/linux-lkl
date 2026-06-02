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
 * Credit-accumulation drain loop.
 *
 * Each tick:
 *   1. Earn credit:  credit += elapsed_ns * bw_bytes / 1e9
 *   2. Clamp credit: credit = min(credit, pacing_burst)
 *   3. Consume credit via three-round scheduling
 *   4. If no data was sent, sleep for MTU/bw_bytes (dynamic, clamped)
 *
 * The wall-clock-based credit model provides:
 *   - Automatic quota carry-over (credit persists across ticks)
 *   - Self-correcting drift (elapsed_ns from CLOCK_MONOTONIC absorbs all
 *     nanosleep errors)
 *   - Dynamic idle interval (no fixed pacing_interval_us parameter)
 */
static void pacing_drain(struct pacing *p)
{
	void *data;
	int len;
	uint64_t batch = 0;
	uint64_t non_tcp_batch = 0;
	uint64_t now_ns;
	uint64_t elapsed_ns;
	struct timespec now_ts;
	uint64_t burst;

	/* --- Step 1: Earn credit from wall-clock time --- */
	clock_gettime(CLOCK_MONOTONIC, &now_ts);
	now_ns = (uint64_t)now_ts.tv_sec * 1000000000ULL +
		 (uint64_t)now_ts.tv_nsec;

	if (p->last_tick_ns > 0) {
		elapsed_ns = now_ns - p->last_tick_ns;

		/*
		 * Guard against clock jump (shouldn't happen with
		 * CLOCK_MONOTONIC but be defensive).  Cap elapsed at
		 * 1 second — beyond that the clock source is suspect.
		 */
		if (elapsed_ns > 1000000000ULL)
			elapsed_ns = 1000000000ULL;

		p->credit += elapsed_ns * p->bw_bytes / 1000000000ULL;
	}
	p->last_tick_ns = now_ns;

	/* --- Step 2: Clamp credit to downstream buffer capacity --- */
	burst = (uint64_t)atomic_load_explicit(&p->pacing_burst,
					       memory_order_relaxed);
	if (burst == 0)
		burst = 1500;	/* safety: at least 1 MTU */

	if (p->credit > burst)
		p->credit = burst;

	/* --- Step 3: Three-round scheduling --- */

	/* Snapshot queue state */
	int has_tcp     = !tcp_empty(p);
	int has_non_tcp = !non_tcp_empty(p);

	/* Reservation: only when both classes compete */
	int non_tcp_reserve = (has_tcp && has_non_tcp)
		? (int)(burst * (uint64_t)p->max_non_tcp_pct / 100ULL)
		: 0;

	/* R1: TCP first, within (credit - reservation) */
	{
		uint64_t limit = p->credit;

		if (has_tcp && has_non_tcp && (uint64_t)non_tcp_reserve < limit)
			limit -= (uint64_t)non_tcp_reserve;

		while (tcp_peek(p, &data, &len) &&
		       p->credit >= (uint64_t)len &&
		       batch + (uint64_t)len <= limit) {
			if (ipacc_netio_tx(p->wan_nio, data, len) <= 0)
				break;
			tcp_consume(p, len);
			stats_tx(p, len, PACING_CLASS_TCP);
			p->credit -= (uint64_t)len;
			batch     += len;
		}
	}

	/* R2: Non-TCP */
	{
		int tcp_still_has = !tcp_empty(p);
		uint64_t non_tcp_cap;

		if (tcp_still_has)
			non_tcp_cap = (uint64_t)non_tcp_reserve;
		else
			non_tcp_cap = p->credit;

		while (non_tcp_peek(p, &data, &len) &&
		       p->credit >= (uint64_t)len &&
		       batch + (uint64_t)len <= burst &&
		       non_tcp_batch + (uint64_t)len <= non_tcp_cap) {
			if (ipacc_netio_tx(p->wan_nio, data, len) <= 0)
				break;
			non_tcp_consume(p, len);
			stats_tx(p, len, PACING_CLASS_NON_TCP);
			p->credit     -= (uint64_t)len;
			batch         += len;
			non_tcp_batch += len;
		}
	}

	/* R3: TCP reclaim — unused non-TCP reservation */
	while (tcp_peek(p, &data, &len) &&
	       p->credit >= (uint64_t)len &&
	       batch + (uint64_t)len <= burst) {
		if (ipacc_netio_tx(p->wan_nio, data, len) <= 0)
			break;
		tcp_consume(p, len);
		stats_tx(p, len, PACING_CLASS_TCP);
		p->credit -= (uint64_t)len;
		batch     += len;
	}

	/* --- Step 4: Dynamic idle sleep --- */
	if (batch == 0) {
		/*
		 * Sleep just long enough to earn 1 MTU worth of credit.
		 * floor = 1ms  (nanosleep precision limit)
		 * ceil  = 100ms (prevent unbounded sleep at extreme low bw)
		 */
		uint64_t mtu_ns;

		if (p->bw_bytes > 0)
			mtu_ns = 1500ULL * 1000000000ULL / p->bw_bytes;
		else
			mtu_ns = 1000000ULL;	/* safety: 1ms */

		if (mtu_ns < 1000000ULL)
			mtu_ns = 1000000ULL;	/* 1ms floor */
		if (mtu_ns > 100000000ULL)
			mtu_ns = 100000000ULL;	/* 100ms ceil */

		struct timespec ts = {
			.tv_sec  = (time_t)(mtu_ns / 1000000000ULL),
			.tv_nsec = (long)(mtu_ns % 1000000000ULL)
		};

		while (nanosleep(&ts, &ts) == -1 && errno == EINTR)
			;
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
	p->credit       = 0;
	p->last_tick_ns = 0;
	if (p->bw_bytes == 0) {
		ipacc_log(LOG_ERR, "pacing: wan_bandwidth_bps too small");
		return -1;
	}

	atomic_store(&p->pacing_burst, resolved.pacing_burst);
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
		  "burst=%dB tcp_q=%d non_tcp_q=%d "
		  "max_non_tcp=%d%% v2 credit-model",
		  (unsigned long long)resolved.wan_bandwidth_bps,
		  resolved.wan_rtt_ms,
		  resolved.pacing_burst,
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
