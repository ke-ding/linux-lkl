#ifndef IPACC_RATE_CTL_H
#define IPACC_RATE_CTL_H

#include <stdint.h>
#include <lkl_host.h>

struct ipacc_netio;

#define RATE_CTL_CLASS_TCP	0
#define RATE_CTL_CLASS_NON_TCP	1
#define RATE_CTL_CLASS_NUM	2

struct rate_ctl_entry {
	void		*data;
	int		len;
	int		class;
	uint64_t	timestamp;
};

/*
 * Lock-free token bucket.
 * tokens → fetch_add / CAS consume
 * rate, burst → immutable after init (atomic for update safety)
 * last_update → CAS serialises time-based refill
 */
struct token_bucket {
	_Atomic uint64_t tokens;
	_Atomic uint64_t rate;		/* bytes/sec */
	_Atomic uint64_t burst;
	_Atomic uint64_t last_update;	/* ms */
};

/*
 * RED state — single-writer: enqueue (poll thread) only.
 * REQUIRES LKL to run in !SMP mode (single vCPU).
 */
struct red_state {
	uint64_t	min_th;
	uint64_t	max_th;
	double		max_p;
	double		avg_qlen;
	double		w_q;
	uint64_t	last_q_update;
	unsigned short	rand_seed[3];
	uint64_t	drop_count;
	uint64_t	total_enqueued;
};

struct rate_ctl_stats {
	_Atomic uint64_t bytes_sent_total;
	_Atomic uint64_t pkts_sent_total;
	_Atomic uint64_t bytes_sent_tcp;
	_Atomic uint64_t pkts_sent_tcp;
	_Atomic uint64_t bytes_dropped;
	_Atomic uint64_t pkts_dropped;
	uint64_t	 bytes_queued_max; /* enqueue-only, no races */
};

/*
 * Lock-free SPSC ring buffer + atomic token bucket + dedicated drain
 * thread.  Enqueue (poll thread) is lock-free; drain runs in its own
 * host thread and never blocks the main loop.
 */
struct rate_ctl {
	struct token_bucket	tb;

	struct rate_ctl_entry	*queue;
	_Atomic int		q_head;
	_Atomic int		q_tail;
	_Atomic uint64_t	q_bytes;
	int			q_capacity;
	_Atomic uint64_t	q_bytes_max;

	/* RED (single-writer: enqueue only) */
	struct red_state	red;

	int			tcp_priority;
	double			min_non_tcp_ratio;
	_Atomic uint64_t	bytes_sent[2];

	/* Pacing: max bytes per batch before nanosleep.
	 * 0 = disabled (legacy burst-then-EAGAIN mode). */
	_Atomic uint64_t	pacing_burst;

	/* Drain thread */
	lkl_thread_t		drain_tid;
	_Atomic int		drain_running;
	struct ipacc_netio	*wan_nio;

	struct rate_ctl_stats	stats;
};

struct rate_ctl_cfg {
	int       enabled;
	uint64_t  wan_bandwidth_bps;
	int       wan_rtt_ms;
	double    red_min_th_pct;
	double    red_max_th_pct;
	double    red_max_p;
	double    red_w_q;
	int       tcp_priority;
	double    min_non_tcp_ratio;
	int       burst_factor;
	int       pacing_burst;		/* 0=disabled, bytes per TX batch */
};

#define BDP_BYTES(bw_bps, rtt_ms) \
	(((uint64_t)(bw_bps) * (uint64_t)(rtt_ms)) / 8000ULL)

int  rate_ctl_init(struct rate_ctl *rc, const struct rate_ctl_cfg *cfg,
		   struct ipacc_netio *wan_nio);
void rate_ctl_destroy(struct rate_ctl *rc);
int  rate_ctl_enqueue(struct rate_ctl *rc, void *pkt, int len, int class,
		      struct ipacc_netio *wan_nio);
void rate_ctl_update(struct rate_ctl *rc, const struct rate_ctl_cfg *cfg);

#endif /* IPACC_RATE_CTL_H */
