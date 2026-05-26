#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <lkl.h>
#include <lkl_host.h>
#include "rate_ctl.h"
#include "netio.h"
#include "main.h"
#include "log.h"

/* Token bucket update - caller holds rc->lock */
static void rate_ctl_token_update_locked(struct rate_ctl *rc, uint64_t now)
{
	uint64_t elapsed_ms = now - rc->tb.last_update;

	if (elapsed_ms == 0)
		return;

	uint64_t new_tokens = rc->tb.rate * elapsed_ms / 1000ULL;

	if (new_tokens > 0) {
		rc->tb.tokens += new_tokens;
		if (rc->tb.tokens > rc->tb.burst)
			rc->tb.tokens = rc->tb.burst;
		rc->tb.last_update = now;
	}
}

/*
 * ipacc_nrand48 - POSIX-compatible linear congruential PRNG
 * Returns a pseudo-random 16-bit value. Avoids the global rand() lock.
 * Updates xsubi[3] in place as the 48-bit state.
 */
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

/*
 * RED exponential weighted moving average idle decay.
 * When the queue is empty for an extended period, the average queue length
 * should decay toward zero.
 * avg = avg * (1 - w_q)^m, where m approximates the number of missed updates.
 * Caller holds rc->lock.
 */
static void rate_ctl_red_idle_decay_locked(struct rate_ctl *rc, uint64_t now)
{
	uint64_t idle_ms;

	if (now <= rc->red.last_q_update)
		return;

	idle_ms = now - rc->red.last_q_update;
	if (idle_ms == 0)
		return;

	/* Apply exponential decay: avg *= (1 - w_q)^idle_ms */
	if (rc->red.avg_qlen > 0.0 && rc->red.w_q > 0.0) {
		double decay = pow(1.0 - rc->red.w_q, (double)idle_ms);

		rc->red.avg_qlen *= decay;
		if (rc->red.avg_qlen < 1.0)
			rc->red.avg_qlen = 0.0;
	}
	rc->red.last_q_update = now;
}

/*
 * Remove an entry at an arbitrary index from the ring buffer.
 * Entries between q_head and idx are rotated to the tail, then the
 * target entry at idx (which becomes q_head) is dropped.
 * Caller holds rc->lock.
 */
static void rate_ctl_dequeue_at_locked(struct rate_ctl *rc, int idx)
{
	int moved = 0;

	/* Rotate entries from q_head up to (but not including) idx to the tail */
	while (rc->q_head != idx) {
		/* Copy head entry to tail position */
		rc->queue[rc->q_tail] = rc->queue[rc->q_head];
		rc->q_tail = (rc->q_tail + 1) % rc->q_capacity;
		rc->q_count++; /* tail expands */

		/* Clear old head position */
		memset(&rc->queue[rc->q_head], 0, sizeof(struct rate_ctl_entry));
		rc->q_head = (rc->q_head + 1) % rc->q_capacity;
		moved++;
	}

	/* Drop the entry at idx (which is now at q_head) */
	rc->q_bytes -= rc->queue[rc->q_head].len;
	memset(&rc->queue[rc->q_head], 0, sizeof(struct rate_ctl_entry));
	rc->q_head = (rc->q_head + 1) % rc->q_capacity;
	rc->q_count -= (moved + 1);
}

/*
 * Pick the next entry to drain, respecting TCP priority scheduling.
 * Returns the ring buffer index, or -1 if queue is empty.
 * Sets *entry_class to the class of the selected entry.
 * Caller holds rc->lock.
 */
static int rate_ctl_pick_next_locked(struct rate_ctl *rc, int *entry_class)
{
	int total_bytes = 0;
	int non_tcp_bytes = 0;
	int i;

	if (rc->q_count == 0)
		return -1;

	/* Compute byte-weighted non-TCP ratio across the whole queue */
	for (i = 0; i < rc->q_count; i++) {
		int idx = (rc->q_head + i) % rc->q_capacity;

		total_bytes += rc->queue[idx].len;
		if (rc->queue[idx].class != RATE_CTL_CLASS_TCP)
			non_tcp_bytes += rc->queue[idx].len;
	}

	double non_tcp_ratio = (total_bytes > 0) ?
		(double)non_tcp_bytes / (double)total_bytes : 0.0;

	/*
	 * If non-TCP ratio is below the configured minimum, prefer non-TCP
	 * to prevent starvation. Otherwise, prefer TCP.
	 */
	int preferred_class;
	int fallback_class;

	if (rc->tcp_priority && non_tcp_ratio < rc->min_non_tcp_ratio) {
		preferred_class = RATE_CTL_CLASS_NON_TCP;
		fallback_class = RATE_CTL_CLASS_TCP;
	} else {
		preferred_class = RATE_CTL_CLASS_TCP;
		fallback_class = RATE_CTL_CLASS_NON_TCP;
	}

	/* Scan for preferred class first */
	for (i = 0; i < rc->q_count; i++) {
		int idx = (rc->q_head + i) % rc->q_capacity;

		if (rc->queue[idx].class == preferred_class) {
			*entry_class = preferred_class;
			return idx;
		}
	}

	/* Scan for fallback class */
	for (i = 0; i < rc->q_count; i++) {
		int idx = (rc->q_head + i) % rc->q_capacity;

		if (rc->queue[idx].class == fallback_class) {
			*entry_class = fallback_class;
			return idx;
		}
	}

	/* Should not reach here if queue is non-empty, but handle gracefully */
	*entry_class = rc->queue[rc->q_head].class;
	return rc->q_head;
}

/* Update statistics after successful transmit */
static void rate_ctl_stats_tx(struct rate_ctl *rc, int len, int class)
{
	rc->stats.bytes_sent_total += len;
	rc->stats.pkts_sent_total++;
	rc->bytes_sent[class] += len;
	if (class == RATE_CTL_CLASS_TCP) {
		rc->stats.bytes_sent_tcp += len;
		rc->stats.pkts_sent_tcp++;
	}
}

/* Rollback statistics when fast-path TX fails */
static void rate_ctl_stats_tx_rollback(struct rate_ctl *rc, int len, int class)
{
	rc->stats.bytes_sent_total -= len;
	rc->stats.pkts_sent_total--;
	rc->bytes_sent[class] -= len;
	if (class == RATE_CTL_CLASS_TCP) {
		rc->stats.bytes_sent_tcp -= len;
		rc->stats.pkts_sent_tcp--;
	}
}

int rate_ctl_init(struct rate_ctl *rc, const struct rate_ctl_cfg *cfg)
{
	uint64_t bdp;
	uint64_t now_ns;

	memset(rc, 0, sizeof(*rc));

	/* Token bucket */
	rc->tb.rate = cfg->wan_bandwidth_bps / 8;	/* bytes/sec */
	rc->tb.burst = rc->tb.rate * cfg->burst_factor;
	rc->tb.tokens = rc->tb.burst;
	rc->tb.last_update = ipacc_time_ms();

	/* RED: bandwidth percentage -> byte threshold conversion */
	bdp = BDP_BYTES(cfg->wan_bandwidth_bps, cfg->wan_rtt_ms);
	rc->red.min_th = (uint64_t)((double)bdp * cfg->red_min_th_pct / 100.0);
	rc->red.max_th = (uint64_t)((double)bdp * cfg->red_max_th_pct / 100.0);
	rc->red.max_p = cfg->red_max_p;
	rc->red.w_q = cfg->red_w_q;
	rc->red.avg_qlen = 0.0;
	rc->red.last_q_update = ipacc_time_ms();
	now_ns = lkl_host_ops.time();
	rc->red.rand_seed[0] = (unsigned short)(now_ns & 0xFFFF);
	rc->red.rand_seed[1] = (unsigned short)((now_ns >> 16) & 0xFFFF);
	rc->red.rand_seed[2] = (unsigned short)((now_ns >> 32) & 0xFFFF);

	/* Scheduling */
	rc->tcp_priority = cfg->tcp_priority;
	rc->min_non_tcp_ratio = cfg->min_non_tcp_ratio;

	/* Queue: initial capacity 2048 entries */
	rc->q_capacity = 2048;
	rc->q_bytes_max = (uint64_t)((double)bdp * cfg->red_max_th_pct / 100.0);
	if (rc->q_bytes_max < 128 * 1024ULL)
		rc->q_bytes_max = 128 * 1024ULL;
	rc->queue = calloc(rc->q_capacity, sizeof(struct rate_ctl_entry));
	if (!rc->queue)
		return -1;

	rc->lock = lkl_host_ops.mutex_alloc(1);
	if (!rc->lock) {
		free(rc->queue);
		rc->queue = NULL;
		return -1;
	}

	return 0;
}

int rate_ctl_enqueue(struct rate_ctl *rc, void *pkt, int len, int class,
		     struct ipacc_netio *wan_nio)
{
	uint64_t now;
	int ret;

	lkl_mutex_lock(rc->lock);

	now = ipacc_time_ms();
	rate_ctl_token_update_locked(rc, now);

	/*
	 * Fast path: sufficient tokens and empty queue -> transmit directly
	 * without queueing, avoiding allocation and copy overhead.
	 */
	if (rc->tb.tokens >= (uint64_t)len && rc->q_count == 0) {
		rc->tb.tokens -= len;
		rate_ctl_stats_tx(rc, len, class);
		lkl_mutex_unlock(rc->lock);

		ret = ipacc_netio_tx(wan_nio, pkt, len);
		if (ret > 0)
			return 0;

		/*
		 * Fast path TX failed (EAGAIN or error). Roll back
		 * stats and tokens, then fall through to slow path
		 * so the packet is queued instead of dropped.
		 * Dropping here would cause TCP cwnd collapse since
		 * the loss is unrelated to congestion.
		 */
		lkl_mutex_lock(rc->lock);
		rc->tb.tokens += len;
		rate_ctl_stats_tx_rollback(rc, len, class);
		/* lock held, fall through to slow path */
	}

	/* Slow path: queue the packet with RED active queue management */

	/* Apply RED idle decay before updating avg_qlen */
	rate_ctl_red_idle_decay_locked(rc, now);

	/* Check if queue is full (byte limit or capacity limit) */
	if (rc->q_bytes + len > rc->q_bytes_max ||
	    rc->q_count >= rc->q_capacity) {
		rc->stats.bytes_dropped += len;
		rc->stats.pkts_dropped++;
		rc->red.drop_count++;
		lkl_mutex_unlock(rc->lock);
		return -1;
	}

	/*
	 * RED EWMA update: avg = (1 - w_q) * avg + w_q * inst_qlen
	 * Use instantaneous queue length in bytes for min_th/max_th comparison.
	 */
	rc->red.avg_qlen = (1.0 - rc->red.w_q) * rc->red.avg_qlen +
			   rc->red.w_q * (double)rc->q_bytes;
	rc->red.last_q_update = now;

	/* RED drop decision */
	if (rc->red.avg_qlen >= (double)rc->red.max_th) {
		/* Hard drop: average queue exceeds max threshold */
		rc->stats.bytes_dropped += len;
		rc->stats.pkts_dropped++;
		rc->red.drop_count++;
		rc->red.total_enqueued++;
		lkl_mutex_unlock(rc->lock);
		return -1;
	}

	if (rc->red.avg_qlen > (double)rc->red.min_th) {
		/*
		 * Probabilistic drop: linear probability from 0 at min_th
		 * to max_p at max_th.
		 */
		double range = (double)(rc->red.max_th - rc->red.min_th);

		if (range > 0.0) {
			double pb = rc->red.max_p *
				(rc->red.avg_qlen - (double)rc->red.min_th) /
				range;
			unsigned short rnd = ipacc_nrand48(rc->red.rand_seed);

			if ((double)rnd / 65536.0 < pb) {
				rc->stats.bytes_dropped += len;
				rc->stats.pkts_dropped++;
				rc->red.drop_count++;
				rc->red.total_enqueued++;
				lkl_mutex_unlock(rc->lock);
				return -1;
			}
		}
	}

	/* Accept the packet: allocate copy and enqueue */
	{
		void *data = malloc(len);

		if (!data) {
			rc->stats.bytes_dropped += len;
			rc->stats.pkts_dropped++;
			rc->red.drop_count++;
			rc->red.total_enqueued++;
			lkl_mutex_unlock(rc->lock);
			return -1;
		}

		memcpy(data, pkt, len);

		rc->queue[rc->q_tail].data = data;
		rc->queue[rc->q_tail].len = len;
		rc->queue[rc->q_tail].class = class;
		rc->queue[rc->q_tail].timestamp = now;

		rc->q_tail = (rc->q_tail + 1) % rc->q_capacity;
		rc->q_count++;
		rc->q_bytes += len;
		rc->red.total_enqueued++;

		/* Track peak queue depth */
		if (rc->q_bytes > rc->stats.bytes_queued_max)
			rc->stats.bytes_queued_max = rc->q_bytes;
	}

	lkl_mutex_unlock(rc->lock);
	return 0;
}

int rate_ctl_drain(struct rate_ctl *rc, struct ipacc_netio *wan_nio)
{
	int sent = 0;
	uint64_t now;

	lkl_mutex_lock(rc->lock);

	now = ipacc_time_ms();
	rate_ctl_token_update_locked(rc, now);

	while (rc->q_count > 0 && rc->tb.tokens > 0) {
		struct rate_ctl_entry *entry;
		int idx;
		int entry_class;
		int ret;

		/* Select next entry based on scheduling policy */
		if (rc->tcp_priority)
			idx = rate_ctl_pick_next_locked(rc, &entry_class);
		else {
			idx = rc->q_head;
			entry_class = rc->queue[rc->q_head].class;
		}

		if (idx < 0)
			break;

		entry = &rc->queue[idx];

		/* Not enough tokens for this entry - stop draining */
		if (rc->tb.tokens < (uint64_t)entry->len)
			break;

		/* Snapshot entry fields before releasing lock for TX.
		 * While the lock is released, a concurrent enqueue could
		 * wrap the ring buffer tail around and overwrite this slot.
		 */
		{
			void *tx_data = entry->data;
			int tx_len = entry->len;

			lkl_mutex_unlock(rc->lock);
			ret = ipacc_netio_tx(wan_nio, tx_data, tx_len);
			lkl_mutex_lock(rc->lock);

			if (ret <= 0) {
				/* TX failed (ret<0) or blocked (ret==0 EAGAIN).
				 * Stop draining, entry stays in queue for retry.
				 */
				break;
			}

			rc->tb.tokens -= tx_len;
			rate_ctl_stats_tx(rc, tx_len, entry_class);
		}

		/* Free entry data and remove from ring buffer */
		free(entry->data);
		rate_ctl_dequeue_at_locked(rc, idx);
		sent++;
	}

	lkl_mutex_unlock(rc->lock);
	return sent;
}

void rate_ctl_destroy(struct rate_ctl *rc)
{
	if (!rc)
		return;

	/* Free all queued entries */
	if (rc->queue) {
		int i;

		for (i = 0; i < rc->q_capacity; i++) {
			if (rc->queue[i].data) {
				free(rc->queue[i].data);
				rc->queue[i].data = NULL;
			}
		}
		free(rc->queue);
		rc->queue = NULL;
	}

	if (rc->lock) {
		lkl_host_ops.mutex_free(rc->lock);
		rc->lock = NULL;
	}

	memset(rc, 0, sizeof(*rc));
}

void rate_ctl_update(struct rate_ctl *rc, const struct rate_ctl_cfg *cfg)
{
	uint64_t bdp;

	lkl_mutex_lock(rc->lock);

	/* Update token bucket parameters */
	rc->tb.rate = cfg->wan_bandwidth_bps / 8;
	rc->tb.burst = rc->tb.rate * cfg->burst_factor;
	if (rc->tb.tokens > rc->tb.burst)
		rc->tb.tokens = rc->tb.burst;

	/* Recalculate RED thresholds from new config */
	bdp = BDP_BYTES(cfg->wan_bandwidth_bps, cfg->wan_rtt_ms);
	rc->red.min_th = (uint64_t)((double)bdp * cfg->red_min_th_pct / 100.0);
	rc->red.max_th = (uint64_t)((double)bdp * cfg->red_max_th_pct / 100.0);
	rc->red.max_p = cfg->red_max_p;
	rc->red.w_q = cfg->red_w_q;

	/* Update queue byte limit */
	rc->q_bytes_max = (uint64_t)((double)bdp * cfg->red_max_th_pct / 100.0);
	if (rc->q_bytes_max < 128 * 1024ULL)
		rc->q_bytes_max = 128 * 1024ULL;

	/* Update scheduling parameters */
	rc->tcp_priority = cfg->tcp_priority;
	rc->min_non_tcp_ratio = cfg->min_non_tcp_ratio;

	lkl_mutex_unlock(rc->lock);
}
