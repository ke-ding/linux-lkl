#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <time.h>
#include <math.h>
#include <stdatomic.h>
#include <lkl.h>
#include <lkl_host.h>
#include "rate_ctl.h"
#include "netio.h"
#include "main.h"
#include "log.h"

/* ------------------------------------------------------------------ */
/* Lock-free token bucket                                              */
/* ------------------------------------------------------------------ */

/* Refill tokens using CAS on last_update to serialise callers.
 * Atomic CAS loop for the refill + cap so concurrent consumers
 * never lose debited tokens to an uncapped store.
 */
static void tb_refill(struct token_bucket *tb)
{
	uint64_t now = ipacc_time_ms();
	uint64_t prev;
	uint64_t elapsed, new_tokens;
	uint64_t burst, old, desired;

	prev = atomic_load_explicit(&tb->last_update, memory_order_relaxed);
	if (now <= prev)
		return;
	if (!atomic_compare_exchange_strong(&tb->last_update, &prev, now))
		return;

	elapsed = now - prev;
	burst = atomic_load_explicit(&tb->burst, memory_order_relaxed);
	new_tokens = (uint64_t)atomic_load_explicit(&tb->rate,
				memory_order_relaxed) * elapsed / 1000ULL;
	if (new_tokens == 0)
		return;

	old = atomic_load_explicit(&tb->tokens, memory_order_relaxed);
	do {
		desired = old + new_tokens;
		if (desired > burst)
			desired = burst;
		if (desired == old)
			return;
	} while (!atomic_compare_exchange_weak(&tb->tokens, &old, desired));
}

/* Consume len tokens.  CAS loop; returns 1 on success. */
static int tb_consume(struct token_bucket *tb, uint64_t len)
{
	uint64_t cur = atomic_load_explicit(&tb->tokens,
					    memory_order_acquire);

	while (cur >= len) {
		if (atomic_compare_exchange_weak(&tb->tokens, &cur, cur - len))
			return 1;
	}
	return 0;
}

static void tb_refund(struct token_bucket *tb, uint64_t len)
{
	atomic_fetch_add(&tb->tokens, len);
}

/* ------------------------------------------------------------------ */
/* Lock-free SPSC ring buffer                                          */
/* ------------------------------------------------------------------ */

/* Producer: insert at tail.  Returns 1 on success, 0 if full. */
static int spsc_enqueue(struct rate_ctl *rc, void *data,
			int len, int class, uint64_t now)
{
	int tail = atomic_load_explicit(&rc->q_tail, memory_order_relaxed);
	int next = (tail + 1) % rc->q_capacity;
	int head = atomic_load_explicit(&rc->q_head, memory_order_acquire);

	if (next == head)
		return 0;	/* full */

	rc->queue[tail].data  = data;
	rc->queue[tail].len   = len;
	rc->queue[tail].class = class;
	rc->queue[tail].timestamp = now;

	atomic_fetch_add(&rc->q_bytes, len);
	atomic_store_explicit(&rc->q_tail, next, memory_order_release);
	return 1;
}

/* Consumer: peek at head WITHOUT freeing or advancing. */
static int spsc_peek(struct rate_ctl *rc, void **data, int *len,
		     int *class)
{
	int head = atomic_load_explicit(&rc->q_head, memory_order_relaxed);
	int tail = atomic_load_explicit(&rc->q_tail, memory_order_acquire);

	if (head == tail)
		return 0;	/* empty */

	*data  = rc->queue[head].data;
	*len   = rc->queue[head].len;
	*class = rc->queue[head].class;
	return 1;
}

/* Consumer: free head entry and advance head.
 * Only call AFTER confirming TX success — otherwise the entry
 * stays in queue for retry (no UAF).
 */
static void spsc_consume(struct rate_ctl *rc, int len)
{
	int head = atomic_load_explicit(&rc->q_head, memory_order_relaxed);
	int next = (head + 1) % rc->q_capacity;

	free(rc->queue[head].data);
	memset(&rc->queue[head], 0, sizeof(struct rate_ctl_entry));
	atomic_fetch_sub(&rc->q_bytes, len);
	atomic_store_explicit(&rc->q_head, next, memory_order_release);
}

static int spsc_empty(struct rate_ctl *rc)
{
	return atomic_load_explicit(&rc->q_head, memory_order_acquire) ==
	       atomic_load_explicit(&rc->q_tail, memory_order_acquire);
}

static void spsc_drain_all(struct rate_ctl *rc)
{
	while (!spsc_empty(rc)) {
		int head = atomic_load_explicit(&rc->q_head,
						memory_order_relaxed);
		free(rc->queue[head].data);
		memset(&rc->queue[head], 0, sizeof(struct rate_ctl_entry));
		atomic_store_explicit(&rc->q_head,
				      (head + 1) % rc->q_capacity,
				      memory_order_release);
	}
	/* Single-threaded after thread join; no atomic needed */
	atomic_store_explicit(&rc->q_bytes, 0, memory_order_relaxed);
}

/* ------------------------------------------------------------------ */
/* PRNG, RED (single-writer: enqueue only)                             */
/* ------------------------------------------------------------------ */

static unsigned short ipacc_nrand48(unsigned short xsubi[3])
{
	uint64_t a = 0x5DEECE66DULL;
	uint64_t c = 0xBULL;
	uint64_t x = ((uint64_t)xsubi[0] << 32) |
		     ((uint64_t)xsubi[1] << 16) | xsubi[2];

	x = (a * x + c) & 0xFFFFFFFFFFFFULL;
	xsubi[0] = (unsigned short)((x >> 32) & 0xFFFF);
	xsubi[1] = (unsigned short)((x >> 16) & 0xFFFF);
	xsubi[2] = (unsigned short)(x & 0xFFFF);
	return (unsigned short)(x >> 17);
}

static void red_idle_decay(struct rate_ctl *rc, uint64_t now)
{
	uint64_t idle_ms;

	if (now <= rc->red.last_q_update)
		return;
	idle_ms = now - rc->red.last_q_update;
	if (idle_ms == 0)
		return;

	if (rc->red.avg_qlen > 0.0 && rc->red.w_q > 0.0) {
		double decay = pow(1.0 - rc->red.w_q, (double)idle_ms);

		rc->red.avg_qlen *= decay;
		if (rc->red.avg_qlen < 1.0)
			rc->red.avg_qlen = 0.0;
	}
	rc->red.last_q_update = now;
}

static int red_should_drop(struct rate_ctl *rc, uint64_t q_bytes,
			   uint64_t now)
{
	double avg, range, pb;
	unsigned short rnd;

	red_idle_decay(rc, now);

	rc->red.avg_qlen = (1.0 - rc->red.w_q) * rc->red.avg_qlen +
			   rc->red.w_q * (double)q_bytes;
	rc->red.last_q_update = now;

	avg = rc->red.avg_qlen;
	if (avg >= (double)rc->red.max_th)
		return 1;

	if (avg > (double)rc->red.min_th && rc->red.max_th > rc->red.min_th) {
		range = (double)(rc->red.max_th - rc->red.min_th);
		pb = rc->red.max_p * (avg - (double)rc->red.min_th) / range;
		rnd = ipacc_nrand48(rc->red.rand_seed);
		if ((double)rnd / 65536.0 < pb)
			return 1;
	}
	return 0;
}

/*
 * Update TX statistics.  Called from both the enqueue fast-path
 * (poll thread) and the drain thread.  Key counters use atomic ops.
 */
static void stats_tx(struct rate_ctl *rc, int len, int class)
{
	atomic_fetch_add(&rc->stats.bytes_sent_total, (uint64_t)len);
	atomic_fetch_add(&rc->stats.pkts_sent_total, 1ULL);
	atomic_fetch_add(&rc->bytes_sent[class], (uint64_t)len);
	if (class == RATE_CTL_CLASS_TCP) {
		atomic_fetch_add(&rc->stats.bytes_sent_tcp, (uint64_t)len);
		atomic_fetch_add(&rc->stats.pkts_sent_tcp, 1ULL);
	}
}

/* Rollback fast-path TX stats after EAGAIN. */
static void stats_tx_rollback(struct rate_ctl *rc, int len, int class)
{
	atomic_fetch_sub(&rc->stats.bytes_sent_total, (uint64_t)len);
	atomic_fetch_sub(&rc->stats.pkts_sent_total, 1ULL);
	atomic_fetch_sub(&rc->bytes_sent[class], (uint64_t)len);
	if (class == RATE_CTL_CLASS_TCP) {
		atomic_fetch_sub(&rc->stats.bytes_sent_tcp, (uint64_t)len);
		atomic_fetch_sub(&rc->stats.pkts_sent_tcp, 1ULL);
	}
}

/* ------------------------------------------------------------------ */
/* Drain loop (runs in dedicated host thread)                          */
/* ------------------------------------------------------------------ */

/*
 * Send up to pacing_burst bytes in one batch, then nanosleep() for
 * the serialisation time of the batch.  This prevents line-rate
 * bursts from overflowing a downstream shaper with a small buffer
 * (e.g. htb burst=50KB), eliminating EAGAIN as a bottleneck.
 *
 * When pacing_burst == 0, drains the entire queue in one burst
 * (legacy mode — the caller is responsible for sleep/retry).
 */
static void rate_ctl_drain(struct rate_ctl *rc)
{
	uint64_t batch_bytes = 0;
	uint64_t pacing;
	void *data;
	int len, class;

	pacing = atomic_load_explicit(&rc->pacing_burst,
				      memory_order_relaxed);
	tb_refill(&rc->tb);

	while (spsc_peek(rc, &data, &len, &class)) {
		/* Batch limit: stop if next packet would exceed the
		 * pacing burst (but always send at least one packet).
		 */
		if (pacing > 0 && batch_bytes + (uint64_t)len > pacing &&
		    batch_bytes > 0)
			break;

		if (!tb_consume(&rc->tb, (uint64_t)len))
			break;		/* no tokens */

		if (ipacc_netio_tx(rc->wan_nio, data, len) <= 0) {
			tb_refund(&rc->tb, (uint64_t)len);
			break;		/* EAGAIN */
		}

		spsc_consume(rc, len);
		stats_tx(rc, len, class);
		batch_bytes += len;
	}

	/* Pace: sleep for the time it takes the wire to serialise
	 * this batch at the WAN bandwidth.
	 */
	if (pacing > 0 && batch_bytes > 0) {
		uint64_t bw = atomic_load_explicit(&rc->tb.rate,
						   memory_order_relaxed);
		uint64_t ns;

		/* batch_bytes * 1e9 / bw, avoiding 64-bit overflow
		 * up to ~18 GB batches at 1 byte/sec (impossible).
		 */
		ns = batch_bytes * 1000000000ULL / bw;
		if (ns > 0) {
			struct timespec ts = {
				.tv_sec  = (time_t)(ns / 1000000000ULL),
				.tv_nsec = (long)(ns % 1000000000ULL)
			};

			nanosleep(&ts, NULL);
		}
	}
}

static void drain_thread(void *arg)
{
	struct rate_ctl *rc = arg;
	int running = 1;

	while (running) {
		/*
		 * rate_ctl_drain handles both TX and pacing internally.
		 * When pacing is enabled, the nanosleep inside
		 * rate_ctl_drain already controls the output rate to
		 * match the configured WAN bandwidth — no extra sleep
		 * is needed.  Without pacing, the outer sleep provides
		 * backoff on EAGAIN / no-token.
		 */
		rate_ctl_drain(rc);

		if (spsc_empty(rc)) {
			/*
			 * When pacing is active, the nanosleep inside
			 * rate_ctl_drain already controls the output rate.
			 * Sleeping here would add per-batch overhead and
			 * drop throughput below the configured bandwidth.
			 */
			if (atomic_load(&rc->pacing_burst) == 0)
				usleep(10000);
			/* else: pacing active, retry immediately */
		} else if (atomic_load(&rc->pacing_burst) == 0) {
			usleep(2000);	/* EAGAIN / no-token retry */
		}

		running = atomic_load_explicit(&rc->drain_running,
					       memory_order_acquire);
	}

	/* Final drain */
	rate_ctl_drain(rc);
}

/* ------------------------------------------------------------------ */
/* Public API                                                          */
/* ------------------------------------------------------------------ */

int rate_ctl_init(struct rate_ctl *rc, const struct rate_ctl_cfg *cfg,
		  struct ipacc_netio *wan_nio)
{
	uint64_t bdp;
	uint64_t now_ns;

	/*
	 * The token bucket uses _Atomic uint64_t, which may require
	 * libatomic emulation on 32-bit platforms lacking 64-bit atomics
	 * (e.g. ARMv6, i486).  Fail early with a clear diagnostic.
	 */
	if (!atomic_is_lock_free(&rc->tb.tokens)) {
		ipacc_log(LOG_ERR,
			  "rate_ctl: _Atomic uint64_t not lock-free "
			  "on this platform");
		return -1;
	}

	memset(rc, 0, sizeof(*rc));

	{
		uint64_t rate = cfg->wan_bandwidth_bps / 8;
		uint64_t burst = rate * cfg->burst_factor;

		atomic_store(&rc->tb.rate, rate);
		atomic_store(&rc->tb.burst, burst);
		atomic_store(&rc->tb.tokens, burst);
		atomic_store(&rc->tb.last_update, ipacc_time_ms());
	}

	bdp = BDP_BYTES(cfg->wan_bandwidth_bps, cfg->wan_rtt_ms);
	rc->red.min_th = (uint64_t)((double)bdp * cfg->red_min_th_pct / 100.0);
	rc->red.max_th = (uint64_t)((double)bdp * cfg->red_max_th_pct / 100.0);
	/* Guarantee minimum RED thresholds so the queue can hold at
	 * least a few packets even at RTT=0 or very low BDP.
	 * Without this, max_th=0 causes RED to drop everything.
	 */
	if (rc->red.min_th < 50000ULL)  rc->red.min_th = 50000ULL;
	if (rc->red.max_th < 100000ULL) rc->red.max_th = 100000ULL;
	rc->red.max_p  = cfg->red_max_p;
	rc->red.w_q    = cfg->red_w_q;
	rc->red.avg_qlen = 0.0;
	rc->red.last_q_update = ipacc_time_ms();
	now_ns = lkl_host_ops.time();
	rc->red.rand_seed[0] = (unsigned short)(now_ns & 0xFFFF);
	rc->red.rand_seed[1] = (unsigned short)((now_ns >> 16) & 0xFFFF);
	rc->red.rand_seed[2] = (unsigned short)((now_ns >> 32) & 0xFFFF);

	rc->tcp_priority = cfg->tcp_priority;
	rc->min_non_tcp_ratio = cfg->min_non_tcp_ratio;
	atomic_store(&rc->pacing_burst, (uint64_t)cfg->pacing_burst);

	/* Ring capacity: at least 2× BDP worth of packets so the
	 * queue can absorb LKL line-rate bursts during pacing sleep.
	 * 2× BDP / 1500 ≈ 13800 for 100Mbps/800ms; cap at 65536.
	 */
	{
		uint64_t bdp_pkts = bdp / 1500ULL;

		rc->q_capacity = (int)(bdp_pkts * 2);
		if (rc->q_capacity < 2048)
			rc->q_capacity = 2048;
		if (rc->q_capacity > 65536)
			rc->q_capacity = 65536;
	}
	{
		uint64_t qmax = (uint64_t)((double)bdp *
				cfg->red_max_th_pct / 100.0);

		if (qmax < 128 * 1024ULL)
			qmax = 128 * 1024ULL;
		atomic_store(&rc->q_bytes_max, qmax);
	}
	rc->queue = calloc(rc->q_capacity, sizeof(struct rate_ctl_entry));
	if (!rc->queue)
		return -1;
	atomic_store(&rc->q_head, 0);
	atomic_store(&rc->q_tail, 0);
	atomic_store(&rc->q_bytes, 0);

	rc->wan_nio = wan_nio;

	atomic_store(&rc->drain_running, 1);
	rc->drain_tid = lkl_host_ops.thread_create(drain_thread, rc);
	if (!rc->drain_tid) {
		free(rc->queue);
		rc->queue = NULL;
		return -1;
	}

	return 0;
}

void rate_ctl_destroy(struct rate_ctl *rc)
{
	if (!rc)
		return;

	atomic_store(&rc->drain_running, 0);
	if (rc->drain_tid) {
		lkl_host_ops.thread_join(rc->drain_tid);
		rc->drain_tid = 0;
	}

	/* Drain thread has joined — queue access is now single-threaded */
	spsc_drain_all(rc);
	free(rc->queue);
	rc->queue = NULL;
	memset(rc, 0, sizeof(*rc));
}

int rate_ctl_enqueue(struct rate_ctl *rc, void *pkt, int len, int class,
		     struct ipacc_netio *wan_nio)
{
	uint64_t q_bytes;
	uint64_t q_bytes_max;
	uint64_t now = ipacc_time_ms();
	int ret;

	(void)wan_nio;	/* drain thread uses rc->wan_nio */

	tb_refill(&rc->tb);

	/*
	 * Fast path: tokens available + queue empty → direct TX.
	 * When pacing is active, skip the fast path so ALL packets go
	 * through the drain thread, which paces them to the WAN rate.
	 * Without this, the fast path bursts at line rate and quickly
	 * exhausts the downstream shaper (htb) burst, causing EAGAIN.
	 */
	if (atomic_load(&rc->pacing_burst) > 0)
		goto slow_path;

	q_bytes = atomic_load_explicit(&rc->q_bytes, memory_order_relaxed);
	if (q_bytes == 0 && tb_consume(&rc->tb, (uint64_t)len)) {
		stats_tx(rc, len, class);
		ret = ipacc_netio_tx(rc->wan_nio, pkt, len);
		if (ret > 0)
			return 0;	/* fast path success */

		/* TX failed (EAGAIN).  Roll back stats + tokens, then
		 * fall through to enqueue so the packet is not lost.
		 */
		stats_tx_rollback(rc, len, class);
		tb_refund(&rc->tb, len);
	}

slow_path:
	/* Slow path: enqueue into ring buffer */
	q_bytes = atomic_load_explicit(&rc->q_bytes, memory_order_relaxed);
	q_bytes_max = atomic_load_explicit(&rc->q_bytes_max,
					   memory_order_relaxed);

	if (q_bytes + (uint64_t)len > q_bytes_max) {
		atomic_fetch_add(&rc->stats.bytes_dropped, (uint64_t)len);
		atomic_fetch_add(&rc->stats.pkts_dropped, 1ULL);
		rc->red.drop_count++;
		return -1;
	}

	if (red_should_drop(rc, q_bytes, now)) {
		atomic_fetch_add(&rc->stats.bytes_dropped, (uint64_t)len);
		atomic_fetch_add(&rc->stats.pkts_dropped, 1ULL);
		rc->red.drop_count++;
		rc->red.total_enqueued++;
		return -1;
	}

	{
		void *copy = malloc(len);

		if (!copy) {
			atomic_fetch_add(&rc->stats.bytes_dropped, (uint64_t)len);
			atomic_fetch_add(&rc->stats.pkts_dropped, 1ULL);
			rc->red.drop_count++;
			rc->red.total_enqueued++;
			return -1;
		}
		memcpy(copy, pkt, len);

		if (!spsc_enqueue(rc, copy, len, class, now)) {
			free(copy);
			atomic_fetch_add(&rc->stats.bytes_dropped, (uint64_t)len);
			atomic_fetch_add(&rc->stats.pkts_dropped, 1ULL);
			rc->red.drop_count++;
			return -1;
		}

		rc->red.total_enqueued++;
		q_bytes = atomic_load_explicit(&rc->q_bytes,
					       memory_order_relaxed);
		if (q_bytes > rc->stats.bytes_queued_max)
			rc->stats.bytes_queued_max = q_bytes;
	}

	return 0;
}

void rate_ctl_update(struct rate_ctl *rc, const struct rate_ctl_cfg *cfg)
{
	uint64_t bdp;
	uint64_t rate, burst, qmax;

	rate = cfg->wan_bandwidth_bps / 8;
	burst = rate * cfg->burst_factor;
	atomic_store(&rc->tb.rate, rate);
	atomic_store(&rc->tb.burst, burst);

	bdp = BDP_BYTES(cfg->wan_bandwidth_bps, cfg->wan_rtt_ms);
	rc->red.min_th = (uint64_t)((double)bdp * cfg->red_min_th_pct / 100.0);
	rc->red.max_th = (uint64_t)((double)bdp * cfg->red_max_th_pct / 100.0);
	rc->red.max_p = cfg->red_max_p;
	rc->red.w_q   = cfg->red_w_q;

	qmax = (uint64_t)((double)bdp * cfg->red_max_th_pct / 100.0);
	if (qmax < 128 * 1024ULL)
		qmax = 128 * 1024ULL;
	atomic_store(&rc->q_bytes_max, qmax);

	rc->tcp_priority = cfg->tcp_priority;
	rc->min_non_tcp_ratio = cfg->min_non_tcp_ratio;
	atomic_store(&rc->pacing_burst, (uint64_t)cfg->pacing_burst);
}
