#include <stdio.h>
#include <lkl.h>
#include <lkl_host.h>
#include "main.h"
#include "log.h"
#include "stats.h"
#include "lkl_proxy.h"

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
	ipacc_log(LOG_INFO, "Bytes NON-TCP: LAN->WAN: %llu  WAN->LAN: %llu",
		  (unsigned long long)ctx->stats.bytes_non_tcp_lan2wan,
		  (unsigned long long)ctx->stats.bytes_non_tcp_wan2lan);
	if (ctx->cfg.pacing.enabled) {
		ipacc_log(LOG_INFO, "WAN Pacing:");
		ipacc_log(LOG_INFO, "  Sent:    Pkts: %llu  Bytes: %llu",
			  (unsigned long long)ctx->pacing.stats.pkts_sent_total,
			  (unsigned long long)ctx->pacing.stats.bytes_sent_total);
		ipacc_log(LOG_INFO, "  Dropped: Pkts: %llu  Bytes: %llu",
			  (unsigned long long)ctx->pacing.stats.pkts_dropped,
			  (unsigned long long)ctx->pacing.stats.bytes_dropped);
		{
			uint64_t sum = ctx->pacing.stats.q_depth_sum;
			uint64_t n   = ctx->pacing.stats.q_depth_samples;
			uint64_t avg = n ? sum / n : 0;

			ipacc_log(LOG_INFO,
				  "  Q Depth: avg: %llu  max: %llu  samples: %llu",
				  (unsigned long long)avg,
				  (unsigned long long)ctx->pacing.stats.bytes_queued_max,
				  (unsigned long long)n);
		}
		ipacc_log(LOG_INFO, "  Max non-TCP share: %d%%",
			  ctx->pacing.max_non_tcp_pct);
	}
	ipacc_log(LOG_INFO, "SCPS-TP: negotiated: %llu  fallback: %llu",
		  (unsigned long long)ctx->stats.scps_tp_negotiated,
		  (unsigned long long)ctx->stats.scps_tp_fallback);
	ipacc_log(LOG_INFO, "MAC Pending: overflows: %llu  stale_drops: %llu (LAN: %llu, WAN: %llu)",
		  (unsigned long long)ctx->stats.mac_pending_overflow,
		  (unsigned long long)ctx->stats.tx_stale_drop,
		  (unsigned long long)ctx->stats.tx_stale_drop_lan,
		  (unsigned long long)ctx->stats.tx_stale_drop_wan);
	ipacc_log(LOG_INFO, "WAN Sock Writes: bytes: %llu  calls: %llu  eagain: %llu",
		  (unsigned long long)ctx->stats.wan_sock_write_bytes,
		  (unsigned long long)ctx->stats.wan_sock_write_calls,
		  (unsigned long long)ctx->stats.wan_sock_write_eagain);
	ipacc_log(LOG_INFO, "===========================");
}
