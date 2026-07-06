#ifndef IPACC_STATS_H
#define IPACC_STATS_H

#include <stdint.h>

struct ipacc_ctx;  /* forward declaration */

struct ipacc_stats {
	/* Session statistics */
	uint64_t  sessions_active;
	uint64_t  sessions_total;
	uint64_t  sessions_failed;
	uint64_t  sessions_timeout;

	/* Traffic statistics */
	uint64_t  bytes_tcp_lan2wan;
	uint64_t  bytes_tcp_wan2lan;
	uint64_t  bytes_non_tcp_lan2wan;
	uint64_t  bytes_non_tcp_wan2lan;

	/* TCP proxy statistics */
	uint64_t  syn_received_lan;
	uint64_t  syn_received_wan;
	uint64_t  sessions_established;

	/* SCPS-TP statistics */
	uint64_t  scps_tp_negotiated;
	uint64_t  scps_tp_fallback;
	uint64_t  tx_stale_drop;
	uint64_t  tx_stale_drop_lan;
	uint64_t  tx_stale_drop_wan;
	uint64_t  mac_pending_overflow;

	/* Diagnostic: WAN socket write tracking */
	uint64_t  wan_sock_write_bytes;
	uint64_t  wan_sock_write_calls;
	uint64_t  wan_sock_write_eagain;

	/* Non-TCP forwarding drop counter */
	uint64_t  non_tcp_tx_drops;

	/* UDP tunnel statistics */
	uint64_t  tunnel_tx_encap;
	uint64_t  tunnel_rx_decap;
	uint64_t  tunnel_rx_drop_short;
	uint64_t  tunnel_rx_drop_bad;
};

void ipacc_stats_dump(struct ipacc_ctx *ctx);

#endif /* IPACC_STATS_H */
