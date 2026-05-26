#ifndef IPACC_RATE_CTL_H
#define IPACC_RATE_CTL_H

#include <stdint.h>

struct ipacc_netio;

/* Rate control traffic classes */
#define RATE_CTL_CLASS_TCP	0
#define RATE_CTL_CLASS_NON_TCP	1
#define RATE_CTL_CLASS_NUM	2

/* Rate control entry */
struct rate_ctl_entry {
	void		*data;
	int		len;
	int		class;
	uint64_t	timestamp;
};

/* Token bucket */
struct token_bucket {
	uint64_t	tokens;
	uint64_t	rate;		/* bytes/sec */
	uint64_t	burst;
	uint64_t	last_update;	/* ms */
};

/* RED state */
struct red_state {
	uint64_t	min_th;		/* bytes */
	uint64_t	max_th;		/* bytes */
	double		max_p;
	double		avg_qlen;	/* EWMA average queue length */
	double		w_q;		/* EWMA weight */
	uint64_t	last_q_update;	/* ms */
	unsigned short	rand_seed[3];
	uint64_t	drop_count;
	uint64_t	total_enqueued;
};

/* Rate control statistics */
struct rate_ctl_stats {
	uint64_t  bytes_sent_total;
	uint64_t  pkts_sent_total;
	uint64_t  bytes_sent_tcp;
	uint64_t  pkts_sent_tcp;
	uint64_t  bytes_dropped;
	uint64_t  pkts_dropped;
	uint64_t  bytes_queued_max;
};

/* Rate control main structure */
struct rate_ctl {
	struct token_bucket	tb;
	struct red_state	red;

	struct rate_ctl_entry	*queue;
	int			q_head;
	int			q_tail;
	int			q_count;
	uint64_t		q_bytes;
	int			q_capacity;
	uint64_t		q_bytes_max;

	int			tcp_priority;
	double			min_non_tcp_ratio;
	uint64_t		bytes_sent[2];

	struct lkl_mutex	*lock;

	struct rate_ctl_stats	stats;
};

/* Rate control configuration */
struct rate_ctl_cfg {
	int       enabled;		/* 0=disabled (default), 1=enabled */
	uint64_t  wan_bandwidth_bps;
	int       wan_rtt_ms;
	double    red_min_th_pct;
	double    red_max_th_pct;
	double    red_max_p;
	double    red_w_q;
	int       tcp_priority;
	double    min_non_tcp_ratio;
	int       burst_factor;
};

/* BDP calculation: (bandwidth_bps * rtt_ms) / (8 * 1000) */
#define BDP_BYTES(bw_bps, rtt_ms) \
	(((uint64_t)(bw_bps) * (uint64_t)(rtt_ms)) / 8000ULL)

int  rate_ctl_init(struct rate_ctl *rc, const struct rate_ctl_cfg *cfg);
void rate_ctl_destroy(struct rate_ctl *rc);
int  rate_ctl_enqueue(struct rate_ctl *rc, void *pkt, int len, int class,
		      struct ipacc_netio *wan_nio);
int  rate_ctl_drain(struct rate_ctl *rc, struct ipacc_netio *wan_nio);
void rate_ctl_update(struct rate_ctl *rc, const struct rate_ctl_cfg *cfg);

#endif /* IPACC_RATE_CTL_H */
