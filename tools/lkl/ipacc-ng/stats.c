#include <stdio.h>
#include <lkl.h>
#include <lkl_host.h>
#include "main.h"
#include "log.h"
#include "stats.h"
#include "proxy.h"

void ipacc_stats_dump(struct ipacc_ctx *ctx)
{
	struct ipacc_session *sess;
	uint64_t bytes_l2w = 0, bytes_w2l = 0;
	/* packet counters accumulated in bytes counters below */

	lkl_mutex_lock(ctx->sessions.lock);
	list_for_each_entry(sess, &ctx->sessions.sessions, list) {
		bytes_l2w += sess->bytes_lan2wan;
		bytes_w2l += sess->bytes_wan2lan;
		if (sess->wan_fd >= 0)
			wan_tcp_info_dump(sess->wan_fd, ctx);
	}
	lkl_mutex_unlock(ctx->sessions.lock);

	/* Include bytes from already-closed sessions */
	bytes_l2w += ctx->stats.bytes_tcp_lan2wan;
	bytes_w2l += ctx->stats.bytes_tcp_wan2lan;

	ipacc_log(LOG_INFO, "=== ipacc-ng Statistics ===");
	ipacc_log(LOG_INFO, "Active Sessions: %d / %d (max)",
		  ctx->sessions.count, ctx->sessions.max_sessions);
	ipacc_log(LOG_INFO, "Total Sessions:   %llu",
		  (unsigned long long)ctx->sessions.total_created);
	ipacc_log(LOG_INFO, "Failed Sessions:  %llu (timeout: %llu)",
		  (unsigned long long)ctx->stats.sessions_failed,
		  (unsigned long long)ctx->stats.sessions_timeout);
	ipacc_log(LOG_INFO, "Bytes TCP:    LAN->WAN: %llu  WAN->LAN: %llu",
		  (unsigned long long)bytes_l2w,
		  (unsigned long long)bytes_w2l);
	ipacc_log(LOG_INFO, "Bytes NON-TCP: LAN->WAN: %llu  WAN->LAN: %llu  drops: %llu",
		  (unsigned long long)ctx->stats.bytes_non_tcp_lan2wan,
		  (unsigned long long)ctx->stats.bytes_non_tcp_wan2lan,
		  (unsigned long long)ctx->stats.non_tcp_tx_drops);
	ipacc_log(LOG_INFO, "Netdev TX: wouldblock: %llu  drops: %llu",
		  (unsigned long long)ctx->stats.tx_wouldblock,
		  (unsigned long long)ctx->stats.tx_hard_drops);
	ipacc_log(LOG_INFO, "Pacing: enabled");
	ipacc_log(LOG_INFO, "MAC Pending: overflows: %llu",
		  (unsigned long long)ctx->stats.syn_pending_overflow);
	if (ctx->cfg.tunnel.enabled) {
		ipacc_log(LOG_INFO,
			  "UDP Tunnel: tx=%llu rx=%llu drops: short=%llu bad=%llu",
			  (unsigned long long)ctx->stats.tunnel_tx_encap,
			  (unsigned long long)ctx->stats.tunnel_rx_decap,
			  (unsigned long long)ctx->stats.tunnel_rx_drop_short,
			  (unsigned long long)ctx->stats.tunnel_rx_drop_bad);
	}
	ipacc_log(LOG_INFO, "===========================");
}
