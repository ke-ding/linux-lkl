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

	uint64_t  sessions_established;

	uint64_t  mac_pending_overflow;

	uint64_t  wan_sock_write_bytes;
	uint64_t  wan_sock_write_calls;
	uint64_t  wan_sock_write_eagain;

	uint64_t  non_tcp_tx_drops;

	uint64_t  tunnel_tx_encap;
	uint64_t  tunnel_rx_decap;
	uint64_t  tunnel_rx_drop_short;
	uint64_t  tunnel_rx_drop_bad;
};

void ipacc_stats_dump(struct ipacc_ctx *ctx);

#endif /* IPACC_STATS_H */
