#ifndef IPACC_STATS_H
#define IPACC_STATS_H

#include <stdint.h>

struct ipacc_ctx;  /* forward declaration */

struct ipacc_stats {
	uint64_t  sessions_failed;
	uint64_t  sessions_timeout;

	uint64_t  bytes_tcp_lan2wan;
	uint64_t  bytes_tcp_wan2lan;
	uint64_t  bytes_non_tcp_lan2wan;
	uint64_t  bytes_non_tcp_wan2lan;

	uint64_t  syn_pending_overflow;

	uint64_t  non_tcp_tx_drops;

	/* LKL netdev TX path: would-block retries and hard-error drops */
	uint64_t  tx_wouldblock;
	uint64_t  tx_hard_drops;

	uint64_t  tunnel_tx_encap;
	uint64_t  tunnel_rx_decap;
	uint64_t  tunnel_rx_drop_short;
	uint64_t  tunnel_rx_drop_bad;
};

void ipacc_stats_dump(struct ipacc_ctx *ctx);

#endif /* IPACC_STATS_H */
