#ifndef IPACC_PACING_H
#define IPACC_PACING_H

#include <stdint.h>
#include <lkl_host.h>

struct ipacc_netio;

#define PACING_CLASS_TCP	0
#define PACING_CLASS_NON_TCP	1

struct pacing_entry {
	void		*data;
	int		len;
};

struct pacing_stats {
	_Atomic uint64_t bytes_sent_total;
	_Atomic uint64_t pkts_sent_total;
	_Atomic uint64_t bytes_sent_tcp;
	_Atomic uint64_t pkts_sent_tcp;
	_Atomic uint64_t bytes_dropped;
	_Atomic uint64_t pkts_dropped;
	_Atomic uint64_t q_depth_samples;   /* drain-cycle samples */
	_Atomic uint64_t q_depth_sum;	    /* sum of sampled bytes */
	uint64_t	 bytes_queued_max; /* enqueue-only, no races */
};

/*
 * Dual-class lock-free pacer.  TCP and non-TCP traffic are enqueued into
 * separate SPSC ring buffers.  A dedicated drain thread sends packets at
 * the configured WAN bandwidth rate, using a three-round scheduling policy
 * that guarantees TCP priority while preventing non-TCP starvation.
 */
struct pacing {
	/* Per-class lock-free SPSC ring buffers */
	struct pacing_entry	*tcp_queue;
	_Atomic int		 tcp_head;
	_Atomic int		 tcp_tail;
	_Atomic uint64_t	 tcp_bytes;
	int			 tcp_capacity;		/* slots */

	struct pacing_entry	*non_tcp_queue;
	_Atomic int		 non_tcp_head;
	_Atomic int		 non_tcp_tail;
	_Atomic uint64_t	 non_tcp_bytes;
	int			 non_tcp_capacity;	/* slots */

	/* Pacing parameters */
	uint64_t	 bw_bytes;		/* WAN bandwidth bytes/sec */
	uint64_t	 credit;		/* credit accumulator (bytes) */
	uint64_t	 last_tick_ns;		/* CLOCK_MONOTONIC ns of last tick */
	_Atomic int	 pacing_burst;		/* max bytes per tick */

	int		 max_non_tcp_pct;

	/* Timer-based drain mechanism */
	int		 timerfd;		/* timerfd for credit wakeup */
	int		 datafd;		/* eventfd for enqueue notification */
	int		 stopfd;		/* eventfd for stop signal */

	/* Drain thread */
	lkl_thread_t	 drain_tid;
	_Atomic int	 drain_running;
	struct ipacc_netio *wan_nio;

	struct pacing_stats stats;
};

struct pacing_cfg {
	int		enabled;		/* 1 = on (default), 0 = off */
	uint64_t	wan_bandwidth_bps;	/* WAN bandwidth (bps) */
	int		wan_rtt_ms;		/* WAN RTT (ms) */
	int		pacing_burst;		/* max bytes per tick, 0 = auto */
	int		queue_factor;		/* TCP queue multiplier, 0 = auto */
	int		max_non_tcp_pct;	/* non-TCP bandwidth cap (%), default 10 */
};

/* BDP in bytes: (bandwidth_bps * rtt_ms) / 8000 */
#define BDP_BYTES(bw_bps, rtt_ms) \
	(((uint64_t)(bw_bps) * (uint64_t)(rtt_ms)) / 8000ULL)

int  pacing_init(struct pacing *p, const struct pacing_cfg *cfg,
		 struct ipacc_netio *wan_nio);
void pacing_stop(struct pacing *p);
void pacing_destroy(struct pacing *p);
int  pacing_enqueue(struct pacing *p, void *pkt, int len, int class);

#endif /* IPACC_PACING_H */
