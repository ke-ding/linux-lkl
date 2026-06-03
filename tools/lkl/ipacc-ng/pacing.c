#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <time.h>
#include <stdatomic.h>
#include <errno.h>
#include <sys/timerfd.h>
#include <sys/eventfd.h>
#include <sys/poll.h>
#include <lkl.h>
#include <lkl_host.h>
#include "pacing.h"
#include "netio.h"
#include "main.h"
#include "log.h"

/*
 * Timer interval: clamp(MTU / bw_bytes, PACING_TIMER_MIN_NS).
 *
 * PACING_TIMER_MIN_NS (500 us): prevents busy-polling when credit
 * accumulates faster than 1 MTU per interval.  At 100 Mbps this
 * yields ~2000 fires/sec each earning ~6 MTU of credit.
 *
 * No upper bound is needed — eventfd guarantees the drain thread
 * wakes immediately when new data is enqueued, so a long timer at
 * low bandwidth is safe (the thread cannot "miss" data).
 */
#define PACING_TIMER_MIN_NS	500000ULL	/* 500 us */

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
 *
 * Idle wait between ticks is handled by the timerfd-based poll() loop
 * in drain_thread() — pacing_set_timer() arms the timer for
 * MTU/bw_bytes (clamped at 500us floor) after each drain cycle.
 *
 * The wall-clock-based credit model provides:
 *   - Automatic quota carry-over (credit persists across ticks)
 *   - Self-correcting drift (elapsed_ns from CLOCK_MONOTONIC absorbs all
 *     timer inaccuracies)
 *   - No busy-waiting — the drain thread sleeps on poll() between events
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

	/* Sample queue depth once per drain cycle (time-weighted avg). */
	{
		uint64_t tb = atomic_load_explicit(&p->tcp_bytes,
						   memory_order_relaxed);
		uint64_t nb = atomic_load_explicit(&p->non_tcp_bytes,
						   memory_order_relaxed);

		atomic_fetch_add(&p->stats.q_depth_sum, tb + nb);
		atomic_fetch_add(&p->stats.q_depth_samples, 1ULL);
	}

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

	/*
	 * Step 4 removed: idle sleep is now handled by the
	 * timerfd-based poll() loop in drain_thread().
	 */
}

/*
 * pacing_arm_timer - Arm or disarm the pacing timer for the next wakeup.
 *
 * Returns 1 if the timer was armed (queue has data, drain should wake on
 * timerfd only), or 0 if the timer was disarmed (queue empty, drain should
 * wake on datafd for the next enqueue).
 *
 * When the queue has data, waking on datafd creates a tight poll-wake-send
 * loop where each enqueue from the TCP stack prematurely interrupts poll().
 * By waking ONLY on the timer when data is already queued, each cycle earns
 * the full credit interval instead of micro-credits that waste overhead.
 */
static int pacing_arm_timer(struct pacing *p)
{
	int has_data = !tcp_empty(p) || !non_tcp_empty(p);
	struct itimerspec its;

	if (!has_data) {
		/* Queue empty: disarm timer, wake on eventfd only */
		memset(&its, 0, sizeof(its));
		if (timerfd_settime(p->timerfd, 0, &its, NULL) < 0)
			ipacc_log(LOG_WARN,
				  "pacing: timerfd_settime(disarm) failed: %s",
				  strerror(errno));
		return 0;
	}

	/*
	 * Queue has data.  Arm a one-shot timer for 1 MTU worth of
	 * credit — the drain thread polls timerfd+stopfd ONLY, so
	 * datafd wakeups cannot steal cycles.
	 */
	uint64_t interval_ns;

	interval_ns = (uint64_t)IPACC_MAX_FRAME * 1000000000ULL
		    / p->bw_bytes;

	if (interval_ns < PACING_TIMER_MIN_NS)
		interval_ns = PACING_TIMER_MIN_NS;

	its.it_value.tv_sec  = (time_t)(interval_ns / 1000000000ULL);
	its.it_value.tv_nsec = (long)(interval_ns % 1000000000ULL);
	its.it_interval.tv_sec  = 0;	/* one-shot */
	its.it_interval.tv_nsec = 0;

	if (timerfd_settime(p->timerfd, 0, &its, NULL) < 0)
		ipacc_log(LOG_WARN,
			  "pacing: timerfd_settime(arm) failed: %s",
			  strerror(errno));
	return 1;
}

static void drain_thread(void *arg)
{
	struct pacing *p = arg;
	/* When timer_armed=1: poll timerfd+stopfd only (skip datafd).
	 * When timer_armed=0: poll datafd+stopfd (wait for first enqueue). */
	int timer_armed = 0;
	int running = 1;

	while (running) {
		int ret;
		int nfds;

		if (timer_armed) {
			/* Draining: wake on timer (credit) or stop only */
			struct pollfd pfds[2];

			pfds[0].fd = p->timerfd;
			pfds[0].events = POLLIN;
			pfds[1].fd = p->stopfd;
			pfds[1].events = POLLIN;
			nfds = 2;

			do {
				ret = poll(pfds, nfds, -1);
			} while (ret < 0 && errno == EINTR);

			if (ret < 0) {
				ipacc_log(LOG_ERR, "pacing: poll(timer) failed: %s",
					  strerror(errno));
				break;
			}

			if (pfds[1].revents & POLLIN) {
				uint64_t val;

				read(p->stopfd, &val, sizeof(val));
				running = atomic_load_explicit(
					&p->drain_running,
					memory_order_acquire);
				if (!running)
					break;
				continue;
			}

			if (pfds[0].revents & POLLIN) {
				uint64_t expirations;

				read(p->timerfd, &expirations,
				     sizeof(expirations));
			}
		} else {
			/* Idle: wake on data or stop only */
			struct pollfd pfds[2];

			pfds[0].fd = p->datafd;
			pfds[0].events = POLLIN;
			pfds[1].fd = p->stopfd;
			pfds[1].events = POLLIN;
			nfds = 2;

			do {
				ret = poll(pfds, nfds, -1);
			} while (ret < 0 && errno == EINTR);

			if (ret < 0) {
				ipacc_log(LOG_ERR, "pacing: poll(data) failed: %s",
					  strerror(errno));
				break;
			}

			if (pfds[1].revents & POLLIN) {
				uint64_t val;

				read(p->stopfd, &val, sizeof(val));
				running = atomic_load_explicit(
					&p->drain_running,
					memory_order_acquire);
				if (!running)
					break;
				continue;
			}

			if (pfds[0].revents & POLLIN) {
				uint64_t val;

				read(p->datafd, &val, sizeof(val));
			}
		}

		/* Drain: earn credit, three-round scheduling, send */
		pacing_drain(p);

		/* Arm timer if queue still has data, disarm otherwise */
		timer_armed = pacing_arm_timer(p);

		running = atomic_load_explicit(&p->drain_running,
					       memory_order_acquire);
	}

	/* Final drain before thread exit */
	pacing_drain(p);
}

/* ------------------------------------------------------------------ */
/* Public API                                                          */
/* ------------------------------------------------------------------ */

static void resolve_defaults(struct pacing_cfg *cfg)
{
	if (cfg->pacing_burst <= 0)
		cfg->pacing_burst = 131072;	/* 128 KB */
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

	/* Create timerfd for pacing wakeups */
	p->timerfd = timerfd_create(CLOCK_MONOTONIC,
				    TFD_NONBLOCK | TFD_CLOEXEC);
	if (p->timerfd < 0) {
		ipacc_log(LOG_ERR, "pacing: timerfd_create failed: %s",
			  strerror(errno));
		goto err_timerfd;
	}

	/* Create eventfd for enqueue notification */
	p->datafd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
	if (p->datafd < 0) {
		ipacc_log(LOG_ERR, "pacing: eventfd(data) failed: %s",
			  strerror(errno));
		goto err_datafd;
	}

	/* Create eventfd for stop signal */
	p->stopfd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
	if (p->stopfd < 0) {
		ipacc_log(LOG_ERR, "pacing: eventfd(stop) failed: %s",
			  strerror(errno));
		goto err_stopfd;
	}

	/* Disarm timer initially — armed on first drain cycle */
	{
		struct itimerspec disarm = {{0, 0}, {0, 0}};

		timerfd_settime(p->timerfd, 0, &disarm, NULL);
	}

	atomic_store(&p->drain_running, 1);
	p->drain_tid = lkl_host_ops.thread_create(drain_thread, p);
	if (!p->drain_tid) {
		ipacc_log(LOG_ERR, "pacing: thread_create failed");
		goto err_thread;
	}

	ipacc_log(LOG_INFO,
		  "pacing: enabled bw=%llubps rtt=%dms "
		  "burst=%dB tcp_q=%d non_tcp_q=%d "
		  "max_non_tcp=%d%% timer-based",
		  (unsigned long long)resolved.wan_bandwidth_bps,
		  resolved.wan_rtt_ms,
		  resolved.pacing_burst,
		  p->tcp_capacity, p->non_tcp_capacity,
		  p->max_non_tcp_pct);

	return 0;

err_thread:
	close(p->stopfd);
	p->stopfd = -1;
err_stopfd:
	close(p->datafd);
	p->datafd = -1;
err_datafd:
	close(p->timerfd);
	p->timerfd = -1;
err_timerfd:
	free(p->non_tcp_queue);
	p->non_tcp_queue = NULL;
	free(p->tcp_queue);
	p->tcp_queue = NULL;
	return -1;
}

void pacing_stop(struct pacing *p)
{
	if (!p)
		return;

	atomic_store_explicit(&p->drain_running, 0, memory_order_release);

	/* Wake drain thread from poll() */
	if (p->stopfd >= 0) {
		static const uint64_t one = 1;

		write(p->stopfd, &one, sizeof(one));
	}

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

	/* Close timer-based drain fds */
	if (p->timerfd >= 0) {
		close(p->timerfd);
		p->timerfd = -1;
	}
	if (p->datafd >= 0) {
		close(p->datafd);
		p->datafd = -1;
	}
	if (p->stopfd >= 0) {
		close(p->stopfd);
		p->stopfd = -1;
	}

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

	/*
	 * Signal drain thread that new data is available.
	 * Non-blocking write — failure is harmless (data is enqueued
	 * regardless; drain thread finds it on next timer/event wake).
	 */
	{
		static const uint64_t one = 1;

		write(p->datafd, &one, sizeof(one));
	}

	return 0;
}
