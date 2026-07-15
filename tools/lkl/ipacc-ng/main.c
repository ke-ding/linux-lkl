#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <signal.h>
#include <unistd.h>
#include <time.h>
#include <arpa/inet.h>
#include <sys/time.h>
#include <lkl.h>
#include <lkl_host.h>
#include "main.h"
#include "config.h"
#include "netio.h"
#include "log.h"
#include "stats.h"
#include "session.h"
#include "tcp_hook.h"
#include "proxy.h"
#include "license.h"
#include "anti_re.h"
#include "netio_udp_tunnel.h"
#include <lkl/linux/netlink.h>
#include <lkl/linux/rtnetlink.h>
#include <lkl/linux/pkt_sched.h>
#include <lkl/linux/if_ether.h>

/*
 * Local definition of AF_PACKET socket address.
 * This mirrors struct sockaddr_ll from linux/if_packet.h
 * which is not exported by the LKL userspace headers.
 */
struct lkl_sockaddr_ll {
	unsigned short  sll_family;
	unsigned short  sll_protocol;
	int		    sll_ifindex;
	unsigned short  sll_hatype;
	unsigned char   sll_pkttype;
	unsigned char   sll_halen;
	unsigned char   sll_addr[8];
};

/*
 * Tuning constants — all sizing values in bytes unless otherwise noted.
 *
 * Bandwidth-delay-product (BDP) derived sizing:
 *   bdp_bytes   = bw_bps * rtt_s
 *   per_conn_buf= 2 * bdp_bytes   (send + receive window)
 *
 * SO_SNDBUF on the WAN AF_PACKET socket follows:
 *   one_way_bdp = bdp_bytes / 2
 *   so_sndbuf   = one_way_bdp / 2   (kernel doubles the setsockopt value)
 *   → effective send queue = one_way_bdp
 *
 * ==========================================================================
 */

/* qdisc HTB -------------------------------------------------------------- */
#define DEFAULT_PACING_BURST	(128 * 1024)	/* default HTB burst (128 KB),
						   matches a pacing_burst batch +
						   MTU-sized frames for both classes */
#define MIN_NON_TCP_BURST	1600		/* minimum non-TCP burst (bytes),
						   enough for one jumbo frame */
#define DEFAULT_NON_TCP_PCT	10		/* default non-TCP bandwidth
						   guarantee (%) */

/* initcwnd --------------------------------------------------------------- */
#define MSS			1448		/* effective TCP MSS (1500 - IP -
					   TCP hdr), used for cwnd→segments */
#define INITCWND_DIVISOR	16		/* initcwnd = BDP_mss / DIVISOR;
					   ~4 RTT to fill the pipe with BBR */
#define MIN_INITCWND		10		/* floor: 10 segments (~14 KB),
					   enough for IW10 compliance */
#define MAX_INITCWND		500		/* cap: avoid excessive line-rate
					   burst on very large BDP links */

/* per-socket buffer bounds ------------------------------------------------ */
#define MIN_PER_SOCKET_BUF	(256 * 1024)		/* 256 KB floor */
#define MAX_PER_SOCKET_BUF	(256ULL * 1024 * 1024)	/* 256 MB ceiling */

/* TSQ limit floor: one full-size Ethernet frame + headroom for
 * encapsulation overhead.  Prevents tcp_limit_output_bytes from
 * being set below what a single packet requires. */
#define MIN_TSQ_LIMIT		1600

/* AF_PACKET WAN send buffer ---------------------------------------------- */
#define MIN_WAN_SNDBUF		(256 * 1024)	/* minimum SO_SNDBUF on the
						   WAN raw socket; below the
						   kernel default (~208 KB),
						   enough for pacing_burst +
						   headroom */

/* TCP stack sysctl ------------------------------------------------------- */
#define TCP_RMEM_MIN		4096		/* tcp_rmem[0]: min receive
						   buffer per socket */
#define TCP_RMEM_DEFAULT	(128 * 1024)	/* tcp_rmem[1]: default receive
						   buffer (128 KB), above the
						   kernel default to absorb
						   initial cwnd bursts */
#define TCP_WMEM_MIN		4096		/* tcp_wmem[0]: min send buffer */
#define TCP_WMEM_DEF_MIN	65536		/* tcp_wmem[1] floor (64 KB),
						   large enough that LAN-side
						   accepted sockets are not
						   send-window-limited */
#define TCP_LIMIT_OUTPUT_BYTES_MIN (128 * 1024)	/* TSQ per-socket floor (128 KB),
						   well above MIN_INITCWND×MSS
						   (~14 KB); matches kernel's
						   historical default */
#define TCP_RTO_MIN_US		2000000		/* RTO minimum: 2 seconds,
						   gives headroom for RTTs up
						   to ~2 s (LEO satellite) */

struct ipacc_ctx *g_ctx;

void ipacc_sig_handler(int signo)
{
	switch (signo) {
	case SIGTERM:
	case SIGINT:
		g_ctx->sig.terminate = 1;
		g_ctx->sig.running = 0;
		break;
	case SIGUSR1:
		g_ctx->sig.stats = 1;
		break;
	}
}

static int ipacc_sig_init(void)
{
	struct sigaction sa;

	memset(&sa, 0, sizeof(sa));
	sa.sa_handler = ipacc_sig_handler;
	sigemptyset(&sa.sa_mask);
	sa.sa_flags = 0;

	if (sigaction(SIGTERM, &sa, NULL) < 0) {
		perror("sigaction(SIGTERM)");
		return ERR_GENERIC;
	}

	if (sigaction(SIGINT, &sa, NULL) < 0) {
		perror("sigaction(SIGINT)");
		return ERR_GENERIC;
	}

	if (sigaction(SIGUSR1, &sa, NULL) < 0) {
		perror("sigaction(SIGUSR1)");
		return ERR_GENERIC;
	}

	return 0;
}

/*
 * qdisc_setup - Configure HTB+FQ qdisc on the WAN netdev.
 *
 * Three-level hierarchy (root qdisc → inner class → leaf classes):
 *
 *   root 1:0          htb  default 1:20
 *     class 1:1       htb  rate=100% ceil=100%        (inner aggregator)
 *       class 1:10    htb  rate=(100-N)% ceil=100% prio 1  → FQ  (TCP)
 *       class 1:20    htb  rate=N%       ceil=100% prio 2  → FQ  (non-TCP)
 *
 * cls_flower: ip_proto==6 → class 1:10.  Unmatched → default 1:20.
 *
 * The inner class 1:1 at 100% line rate allows its children to borrow
 * from each other: when non-TCP is idle TCP can use the full pipe, and
 * vice versa.  Prio 1 (TCP) > prio 2 (non-TCP) gives TCP strict
 * precedence when both classes contend.
 */
static int qdisc_setup(struct ipacc_ctx *ctx)
{
	int ifindex;
	uint64_t wan_bps, tcp_rate, non_tcp_rate, burst, tcp_burst, non_tcp_burst;
	int non_tcp_pct, ret;
	uint32_t root_handle  = LKL_TC_H_MAKE(1 << 16, 0);
	uint32_t inner_handle = LKL_TC_H_MAKE(1 << 16, 1);
	uint32_t tcp_handle   = LKL_TC_H_MAKE(1 << 16, 10);
	uint32_t nontcp_handle = LKL_TC_H_MAKE(1 << 16, 20);

	ifindex = lkl_netdev_get_ifindex(ctx->wan_nd_id);
	if (ifindex < 0) {
		ipacc_log(LOG_ERR, "pacing: failed to get WAN ifindex");
		return -1;
	}

	wan_bps = ctx->cfg.qdisc.wan_bandwidth_bps;
	non_tcp_pct = ctx->cfg.qdisc.max_non_tcp_pct;
	if (non_tcp_pct < 0 || non_tcp_pct > 100)
		non_tcp_pct = DEFAULT_NON_TCP_PCT;

	tcp_rate     = wan_bps * (uint64_t)(100 - non_tcp_pct) / 100ULL;
	non_tcp_rate = wan_bps * (uint64_t)non_tcp_pct / 100ULL;

	burst = (uint64_t)ctx->cfg.qdisc.pacing_burst;
	if (burst <= 0)
		burst = DEFAULT_PACING_BURST;
	non_tcp_burst = burst * (uint64_t)non_tcp_pct / 100ULL;
	if (non_tcp_burst < MIN_NON_TCP_BURST)
		non_tcp_burst = MIN_NON_TCP_BURST;
	tcp_burst = burst * (uint64_t)(100 - non_tcp_pct) / 100ULL;
	if (tcp_burst < MIN_NON_TCP_BURST)
		tcp_burst = MIN_NON_TCP_BURST;

	/* 1. HTB root qdisc, default → non-TCP class 1:20 */
	ret = lkl_htb_root_add(ifindex, nontcp_handle);
	if (ret < 0) {
		ipacc_log(LOG_ERR, "pacing: root setup failed: %s",
			  lkl_strerror(ret));
		return ret;
	}

	/* 2. Inner class 1:1 — 100% line rate aggregator */
	ret = lkl_htb_class_add(ifindex, root_handle, inner_handle,
				wan_bps, wan_bps, burst, burst, 0);
	if (ret < 0) {
		ipacc_log(LOG_ERR, "pacing: class setup failed: %s",
			  lkl_strerror(ret));
		return ret;
	}

	/* 3. TCP leaf class 1:10 — guaranteed (100-N)%, ceil 100%, prio 1 */
	ret = lkl_htb_class_add(ifindex, inner_handle, tcp_handle,
				tcp_rate, wan_bps, tcp_burst, burst, 1);
	if (ret < 0) {
		ipacc_log(LOG_ERR, "pacing: TCP class setup failed: %s",
			  lkl_strerror(ret));
		return ret;
	}

	/* 4. Non-TCP leaf class 1:20 — guaranteed N%, ceil 100%, prio 2 */
	ret = lkl_htb_class_add(ifindex, inner_handle, nontcp_handle,
				non_tcp_rate, wan_bps, non_tcp_burst, burst, 2);
	if (ret < 0) {
		ipacc_log(LOG_ERR, "pacing: non-TCP class setup failed: %s",
			  lkl_strerror(ret));
		return ret;
	}

	/* 5. FQ leaf qdiscs on both leaf classes */
	ret = lkl_qdisc_add(ifindex, "1:a", "fq");   /* minor 10 in hex */
	if (ret < 0) {
		ipacc_log(LOG_ERR, "pacing: scheduler on TCP failed: %s",
			  lkl_strerror(ret));
		return ret;
	}
	ret = lkl_qdisc_add(ifindex, "1:14", "fq");  /* minor 20 in hex */
	if (ret < 0) {
		ipacc_log(LOG_ERR, "pacing: scheduler on non-TCP failed: %s",
			  lkl_strerror(ret));
		return ret;
	}

	/* 6. cls_flower: ip_proto==6 → TCP class 1:10 */
	ret = lkl_flower_filter_add(ifindex, root_handle, tcp_handle, 6);
	if (ret < 0)
		ipacc_log(LOG_WARN,
			  "pacing: classifier not available: %s",
			  lkl_strerror(ret));

	/*
	 * 7. defcls already set to 1:20 via lkl_htb_root_add above.
	 *    Unclassified (non-TCP) traffic falls through to the
	 *    non-TCP class automatically.
	 */

	ipacc_log(LOG_INFO,
		  "pacing: configured on eth%d bw=%llubps tcp=%llubps "
		  "non_tcp=%llubps burst=%llu pct=%d%%",
		  ifindex,
		  (unsigned long long)wan_bps,
		  (unsigned long long)tcp_rate,
		  (unsigned long long)non_tcp_rate,
		  (unsigned long long)burst, non_tcp_pct);

	return 0;
}

int ipacc_init(struct ipacc_ctx *ctx)
{
	char cmdline[256];

	/*
	 * 0. Compute BDP and set host wmem_max BEFORE creating AF_PACKET
	 *    sockets so SO_SNDBUF takes effect.
	 *
	 *    AF_PACKET socket send buffer sizing:
	 *      Each packet sent via sendto() stays in the socket send
	 *      buffer until the kernel TX-completes it — with a netem
	 *      qdisc, that takes one_way (= RTT/2) of delay.  At rate
	 *      BW bytes/sec the steady-state buffer occupancy is
	 *      one_way_BDP = BW × RTT/2 = BDP / 2.
	 *
	 *      The kernel doubles the SO_SNDBUF value, so to achieve
	 *      effective buffer = one_way_BDP we set:
	 *        SO_SNDBUF = one_way_BDP / 2 = BDP / 4
	 *
	 *      Lower bound: 256 KB (above the kernel default of ~208 KB,
	 *      enough for a pacing_burst batch + a few MTU frames).
	 *      No hard upper bound — BDP/4 scales naturally with the
	 *      configured bandwidth and RTT.  (With pacing enabled the
	 *      actual buffer occupancy is bounded by pacing_burst,
	 *      far below BDP/4, so the effective footprint is modest.)
	 */
	{
		uint64_t bdp, per_buf, one_way;
		int wan_sndbuf;
		char wmem_str[32];
		FILE *f;

		bdp = BDP_BYTES(ctx->cfg.qdisc.wan_bandwidth_bps,
				ctx->cfg.qdisc.wan_rtt_ms);

		/* per_buf = 2 × BDP for LKL TCP buffer sizing */
		per_buf = bdp * 2;
		if (per_buf < MIN_PER_SOCKET_BUF)
			per_buf = MIN_PER_SOCKET_BUF;
		if (per_buf > MAX_PER_SOCKET_BUF)
			per_buf = MAX_PER_SOCKET_BUF;
		ctx->per_socket_buf = per_buf;

		/*
		 * SO_SNDBUF = one_way_BDP / 2:
		 *   one_way_BDP = BDP / 2  (half the round-trip time)
		 *   kernel doubles SO_SNDBUF → effective = one_way_BDP
		 *   → set SO_SNDBUF = one_way_BDP / 2 = BDP / 4
		 */
		one_way = bdp / 2;
		wan_sndbuf = (int)(one_way / 2);
		if (wan_sndbuf < MIN_WAN_SNDBUF)
			wan_sndbuf = MIN_WAN_SNDBUF;

		/*
		 * wmem_max must be >= 2 × SO_SNDBUF for the setsockopt
		 * to take effect.  Set it to one_way_BDP (= 4 × SO_SNDBUF)
		 * for headroom.
		 */
		snprintf(wmem_str, sizeof(wmem_str), "%lu",
			 (unsigned long)one_way);
		f = fopen("/proc/sys/net/core/wmem_max", "w");
		if (f) {
			fprintf(f, "%s\n", wmem_str);
			fclose(f);
		}
	}

	/* 1. Create netio backends */
#ifdef LKL_HOST_CONFIG_IPACC_TEST_MODE
	if (ctx->cfg.test_mode) {
		char wan_fd_str[16];

		/* LAN: rawsock on TAP (created by test harness) */
		ctx->lan_netio = ipacc_netio_create(ctx->cfg.net.lan_ifname,
						    IO_MODE_RAWSOCK);
		if (!ctx->lan_netio) {
			ipacc_log(LOG_ERR, "Failed to create LAN netio on %s",
				  ctx->cfg.net.lan_ifname);
			goto err_none;
		}

		/* WAN: fd-based on socketpair fd from --wan-fd */
		snprintf(wan_fd_str, sizeof(wan_fd_str), "%d",
			 ctx->cfg.net.wan_fd);
		ctx->wan_netio = ipacc_netio_create(wan_fd_str, IO_MODE_FD);
		if (!ctx->wan_netio) {
			ipacc_log(LOG_ERR, "Failed to create WAN netio on fd %d",
				  ctx->cfg.net.wan_fd);
			goto err_lan_netio;
		}
	} else
#endif
	{
		ctx->lan_netio = ipacc_netio_create(ctx->cfg.net.lan_ifname,
						    ctx->cfg.net.io_mode);
		if (!ctx->lan_netio) {
			ipacc_log(LOG_ERR, "Failed to create LAN netio on %s",
				  ctx->cfg.net.lan_ifname);
			goto err_none;
		}

		ctx->wan_netio = ipacc_netio_create(ctx->cfg.net.wan_ifname,
						    ctx->cfg.net.io_mode);
		if (!ctx->wan_netio) {
			ipacc_log(LOG_ERR, "Failed to create WAN netio on %s",
				  ctx->cfg.net.wan_ifname);
			goto err_lan_netio;
		}
		/*
		 * Size the AF_PACKET send buffer: one_way_BDP / 2.
		 *   one_way_BDP = BDP / 2 = per_socket_buf / 4
		 *   kernel doubles SO_SNDBUF → effective = one_way_BDP
		 *   → SO_SNDBUF = one_way_BDP / 2 = per_socket_buf / 8
		 * Lower bound 256 KB ensures a pacing_burst batch + headroom.
		 */
		if (ctx->cfg.net.io_mode == IO_MODE_RAWSOCK &&
		    ctx->wan_netio->fd >= 0) {
			int sndbuf = (int)(ctx->per_socket_buf / 8);
			if (sndbuf < MIN_WAN_SNDBUF)
				sndbuf = MIN_WAN_SNDBUF;
			setsockopt(ctx->wan_netio->fd, SOL_SOCKET,
				   SO_SNDBUF, &sndbuf, sizeof(sndbuf));
		}
	}

	/* Wrap WAN netio with UDP tunnel if enabled */
	if (ctx->cfg.tunnel.enabled) {
		struct ipacc_netio *tun;

		tun = ipacc_udp_tunnel_wrap(ctx->wan_netio, &ctx->cfg.tunnel,
					     &ctx->stats);
		if (!tun) {
			ipacc_log(LOG_ERR, "Failed to create UDP tunnel");
			goto err_wan_netio;
		}
		ctx->wan_netio = tun;
		if (ctx->cfg.net.wan_mtu > UDP_TUNNEL_HDR_LEN)
			ctx->cfg.net.wan_mtu -= UDP_TUNNEL_HDR_LEN;
		ipacc_log(LOG_INFO, "UDP tunnel enabled, inner MTU=%d",
			  ctx->cfg.net.wan_mtu);
	}

	/*
	 * 2. Compute BDP-derived parameters before LKL boot.
	 *    rmem/wmem_max    = per_buf (LKL kernel sysctl, not host)
	 *    tcp_wmem default = max(64K, per_buf/16)
	 *    initcwnd         = BDP_mss / 16 (4 RTT convergence to pipe-full)
	 *    limit_output_bytes = BDP (not 2*BDP — BBR pacing is primary TSQ)
	 *    tcp_mem          = N * 3 * per_socket_buf pages (system-wide)
	 *    kernel memory    = auto-calculated when lkl_memory_mb == 0
	 */
	{
		uint64_t bdp, per_buf, tcp_pages, auto_mem_mb;
		int n, initcwnd, ret;
		char buf[256];

		bdp = BDP_BYTES(ctx->cfg.qdisc.wan_bandwidth_bps,
				ctx->cfg.qdisc.wan_rtt_ms);

		per_buf = ctx->per_socket_buf;  /* pre-computed above */
		ctx->per_socket_buf = per_buf;

		if (2 * bdp > SESS_BUF_MAX)
			ipacc_log(LOG_INFO,
				  "per-socket buffer capped at %lluMB: "
				  "buffer %.1fMB exceeds limit, "
				  "single-flow throughput may be limited",
				  (unsigned long long)(SESS_BUF_MAX >> 20),
				  (double)(2 * bdp) / (1024.0 * 1024.0));

		n = ctx->cfg.tcp.max_sessions;
		tcp_pages = (uint64_t)n * 3 * per_buf / 4096;

		/* Auto-calc kernel memory: tcp_mem_hi + 64MB base, min 64MB */
		auto_mem_mb = (tcp_pages * 3 / 2 * 4096) / (1024 * 1024) + 64;
		if (auto_mem_mb < 64)
			auto_mem_mb = 64;
		if (ctx->cfg.lkl_memory_mb == 0)
			ctx->cfg.lkl_memory_mb = auto_mem_mb;

		initcwnd = (int)(bdp / (MSS * INITCWND_DIVISOR));
		if (initcwnd < MIN_INITCWND)
			initcwnd = MIN_INITCWND;
		if (initcwnd > MAX_INITCWND)
			initcwnd = MAX_INITCWND;

		ipacc_log(LOG_INFO,
			  "Config: %.2fMB path, %.2fMB/socket, %d sessions, "
			  "cwnd=%d, %lluMB memory",
			  (double)bdp / (1024.0 * 1024.0),
			  (double)per_buf / (1024.0 * 1024.0),
			  n, initcwnd,
			  (unsigned long long)ctx->cfg.lkl_memory_mb);

		if (auto_mem_mb > 2048)
			ipacc_log(LOG_INFO,
				  "auto-calc kernel memory %lluMB is large; "
				  "consider reducing --max-tcp-connections or "
				  "setting --memory explicitly",
				  (unsigned long long)auto_mem_mb);

		/* 3. Initialize and start LKL kernel */
		if (lkl_init(&lkl_host_ops) < 0) {
			ipacc_log(LOG_ERR, "init failed");
			goto err_wan_netio;
		}

		snprintf(cmdline, sizeof(cmdline), "mem=%lluM",
			 (unsigned long long)ctx->cfg.lkl_memory_mb);
		if (lkl_start_kernel(cmdline) < 0) {
			ipacc_log(LOG_ERR, "start_kernel failed: %s",
				  cmdline);
			goto err_wan_netio;
		}

		/*
		 * Sync host system clock and timezone into LKL so that
		 * TCP timestamps and other kernel time sources reflect
		 * real-world time rather than the kernel's epoch (Jan 1970).
		 */
		{
			struct timespec host_ts;
			struct timeval tv;
			struct timezone host_tz;
			struct lkl_timezone lkl_tz;

			/* Set system clock from host CLOCK_REALTIME */
			if (clock_gettime(CLOCK_REALTIME, &host_ts) == 0) {
				struct __lkl__kernel_timespec lkl_ts;

				lkl_ts.tv_sec = host_ts.tv_sec;
				lkl_ts.tv_nsec = host_ts.tv_nsec;
				if (lkl_sys_clock_settime(LKL_CLOCK_REALTIME,
							  &lkl_ts) < 0)
					ipacc_log(LOG_INFO,
						  "failed to set system clock");
			}

			/* Sync timezone so kernel timestamps use local offset */
			if (gettimeofday(&tv, &host_tz) == 0) {
				lkl_tz.tz_minuteswest = host_tz.tz_minuteswest;
				lkl_tz.tz_dsttime = host_tz.tz_dsttime;
				lkl_sys_settimeofday(NULL, &lkl_tz);
			}
		}

		/* Apply BDP-derived sysctl tunables.  Each setting below is
		 * necessary for stable high-BDP operation with BBR.
		 */
		{
			uint64_t max_buf = per_buf;

			/* Raise SO_RCVBUF/SO_SNDBUF ceiling beyond the
			 * kernel default (208 KB) so that per-socket
			 * setsockopt(SO_{RCV,SND}BUF) can allocate
			 * full BDP-sized buffers for window scaling.
			 */
			snprintf(buf, sizeof(buf), "%llu",
				 (unsigned long long)max_buf);
			ret = lkl_sysctl("net.core.rmem_max", buf);
			if (ret < 0) {
				ipacc_log(LOG_ERR,
					  "TCP recv buffer max failed (%d)", ret);
				goto err_lkl;
			}
			ret = lkl_sysctl("net.core.wmem_max", buf);
			if (ret < 0) {
				ipacc_log(LOG_ERR,
					  "TCP send buffer max failed (%d)", ret);
				goto err_lkl;
			}
		}

		/* Let TCP auto-tuning grow the receive window up
		 * to per_buf so that the sender can fill the pipe
		 * without being window-limited at high RTT.
		 */
		snprintf(buf, sizeof(buf), "%u %u %llu",
			 TCP_RMEM_MIN, TCP_RMEM_DEFAULT,
			 (unsigned long long)per_buf);
		ret = lkl_sysctl("net.ipv4.tcp_rmem", buf);
		if (ret < 0) {
			ipacc_log(LOG_ERR,
				  "TCP recv buffer failed (%d)", ret);
			goto err_lkl;
		}

		{
			int wmem_def = (int)(per_buf / 16);

			if (wmem_def < TCP_WMEM_DEF_MIN)
				wmem_def = TCP_WMEM_DEF_MIN;
			snprintf(buf, sizeof(buf), "%u %d %llu",
				 TCP_WMEM_MIN, wmem_def,
				 (unsigned long long)per_buf);
		}
		/* Set the default send buffer large enough so that
		 * sockets that do not explicitly set SO_SNDBUF
		 * (e.g. LAN-side accepted fds) are not send-
		 * window-limited at the start.
		 */
		ret = lkl_sysctl("net.ipv4.tcp_wmem", buf);
		if (ret < 0) {
			ipacc_log(LOG_ERR,
				  "TCP send buffer failed (%d)", ret);
			goto err_lkl;
		}

		/* Prevent cwnd from being reset after an idle period,
		 * which would cause throughput collapse on request-
		 * response workloads with intermittent silence.
		 */
		ret = lkl_sysctl("net.ipv4.tcp_slow_start_after_idle", "0");
		if (ret < 0) {
			ipacc_log(LOG_ERR,
				  "TCP idle restart failed (%d)", ret);
			goto err_lkl;
		}

		/* BBR requires per-packet timestamps for sub-ms RTT
		 * measurement (RTTM).  Without timestamps BBR falls
		 * back to coarse-grained RTT estimates and pacing
		 * accuracy degrades significantly.  Also required
		 * by RACK for loss detection.
		 */
		ret = lkl_sysctl("net.ipv4.tcp_timestamps", "1");
		if (ret < 0) {
			ipacc_log(LOG_ERR,
				  "TCP timestamps failed (%d)", ret);
			goto err_lkl;
		}

		/* On high-RTT links a single lost segment forces a
		 * full-window retransmit (potentially tens of MB
		 * at large BDP) without SACK.  SACK lets the
		 * receiver report which segments arrived, so only
		 * the missing ones are resent.
		 */
		ret = lkl_sysctl("net.ipv4.tcp_sack", "1");
		if (ret < 0) {
			ipacc_log(LOG_ERR,
				  "TCP SACK failed (%d)", ret);
			goto err_lkl;
		}

		/* Allow TIME_WAIT socket reuse for rapid client
		 * reconnects with the same source port.
		 */
		{
			int ret = lkl_sysctl("net.ipv4.tcp_tw_reuse", "1");
			if (ret < 0) {
				ipacc_log(LOG_ERR,
					  "TCP tw_reuse failed (%d)", ret);
				goto err_lkl;
			}
		}

		/* The kernel default RTO minimum (200 ms) can be
		 * shorter than the base RTT on high-latency paths.
		 * Normal RTT jitter then triggers spurious timeouts,
		 * forcing unnecessary retransmissions and cwnd
		 * collapse.  2000 ms provides headroom for RTTs
		 * commonly seen on long-haul and satellite links.
		 */
		snprintf(buf, sizeof(buf), "%u", TCP_RTO_MIN_US);
		ret = lkl_sysctl("net.ipv4.tcp_rto_min_us", buf);
		if (ret < 0) {
			ipacc_log(LOG_ERR,
				  "TCP RTO minimum failed (%d)", ret);
			goto err_lkl;
		}

		/* Start with a conservative initcwnd (BDP / 16) to
		 * avoid overwhelming the WAN relay / delay buffer
		 * with a large initial burst.  BBR exponentially
		 * probes bandwidth during startup and converges to
		 * pipe-full within ~4 RTT anyway.
		 */
		snprintf(buf, sizeof(buf), "%d", initcwnd);
		ret = lkl_sysctl("net.ipv4.tcp_init_cwnd", buf);
		if (ret < 0) {
			ipacc_log(LOG_ERR,
				  "TCP init cwnd failed (%d)", ret);
			goto err_lkl;
		}

		/* TSQ (TCP Small Queues) caps per-socket bytes
		 * queued to the device.  BDP-sized limit lets BBR
		 * build a full window without TSQ artificially
		 * clamping the output rate.  BBR pacing is the
		 * primary pacer; TSQ is a safety net.
		 *
		 * Floor at MIN_TSQ_LIMIT (one full-size Ethernet
		 * frame) so the queue always allows at least one
		 * packet through when BDP is tiny (very low
		 * bandwidth or ultra-low RTT).
		 */
		snprintf(buf, sizeof(buf), "%llu",
			 (unsigned long long)(bdp > MIN_TSQ_LIMIT
					     ? bdp : MIN_TSQ_LIMIT));
		ret = lkl_sysctl("net.ipv4.tcp_limit_output_bytes", buf);
		if (ret < 0) {
			ipacc_log(LOG_ERR,
				  "TCP output limit failed (%d)", ret);
			goto err_lkl;
		}

		/* System-wide TCP memory limit.  Each session has
		 * 2 * per_buf (send + receive); with max_sessions
		 * concurrent flows the total must accommodate
		 * all of them simultaneously.
		 * pressure/limit/high: pages at 4 KB granularity.
		 */
		snprintf(buf, sizeof(buf), "%llu %llu %llu",
			 (unsigned long long)(tcp_pages * 3 / 4),
			 (unsigned long long)tcp_pages,
			 (unsigned long long)(tcp_pages * 3 / 2));
		ret = lkl_sysctl("net.ipv4.tcp_mem", buf);
		if (ret < 0) {
			ipacc_log(LOG_ERR,
				  "TCP memory limit failed (%d)", ret);
			goto err_lkl;
		}

	}
	/* 5. Initialize IP→MAC table BEFORE creating netdevs so that
	 *    adapter_tx → ipmac_lookup has a valid table from the start.
	 *    Without this, stale packets from previous process runs that
	 *    trigger LKL RST would hit an uninitialized table and produce
	 *    spurious WARN ipmac miss messages.
	 */
	ipmac_table_init(&ctx->ipmac);

	/* 6. Create LKL netdevs (creates poll threads, stores nd_id in ctx).
	 *    Set wan_raw_sock=-1 BEFORE creating netdevs so any non-TCP
	 *    packets arriving during startup are safely dropped (the guard
	 *    in adapter_rx checks wan_raw_sock < 0). */
	ctx->wan_raw_sock = -1;
	if (!ipacc_netdev_create(ctx, ctx->lan_netio, NETIO_ROLE_LAN)) {
		ipacc_log(LOG_ERR, "Failed to create LAN netdev");
		goto err_proxy;
	}

	if (!ipacc_netdev_create(ctx, ctx->wan_netio, NETIO_ROLE_WAN)) {
		ipacc_log(LOG_ERR, "Failed to create WAN netdev");
		goto err_proxy;
	}

	/* 7. Register TCP hooks on both netdevs (skip in forward-only mode) */
	if (!ctx->cfg.forward_only) {
	if (tcp_hook_register(ctx->lan_nd_id, TCP_HOOK_LAN) < 0) {
		ipacc_log(LOG_ERR, "Failed to register LAN TCP hook");
		goto err_lkl;
	}

	if (tcp_hook_register(ctx->wan_nd_id, TCP_HOOK_WAN) < 0) {
		ipacc_log(LOG_ERR, "Failed to register WAN TCP hook");
		goto err_lkl;
	}

	/* 8. Initialize proxy (epoll, listen sockets, session registry) */
	if (lkl_proxy_init(ctx) < 0) {
		ipacc_log(LOG_ERR, "proxy_init failed");
		goto err_lkl;
	}
	} /* !ctx->cfg.forward_only */

	/* 9. Bring interfaces UP */
	if (lkl_if_up(lkl_netdev_get_ifindex(ctx->lan_nd_id)) < 0) {
		ipacc_log(LOG_ERR, "Failed to bring LAN interface UP (nd_id=%d)",
			  ctx->lan_nd_id);
		goto err_proxy;
	}

	if (lkl_if_up(lkl_netdev_get_ifindex(ctx->wan_nd_id)) < 0) {
		ipacc_log(LOG_ERR, "Failed to bring WAN interface UP (nd_id=%d)",
			  ctx->wan_nd_id);
		goto err_proxy;
	}

	/* Create AF_PACKET raw socket for non-TCP forwarding through qdisc.
	 * The protocol must be in network byte order (kernel expects __be16). */
	{
		int raw_fd, bind_ret;
		struct lkl_sockaddr_ll sll;

		raw_fd = lkl_sys_socket(LKL_AF_PACKET, LKL_SOCK_RAW,
					htons(LKL_ETH_P_ALL));
		if (raw_fd < 0) {
			ipacc_log(LOG_ERR, "raw socket create failed: %s",
				  lkl_strerror(raw_fd));
			goto err_proxy;
		}

		memset(&sll, 0, sizeof(sll));
		sll.sll_family = LKL_AF_PACKET;
		sll.sll_protocol = htons(LKL_ETH_P_ALL);
		sll.sll_ifindex = lkl_netdev_get_ifindex(ctx->wan_nd_id);
		sll.sll_halen = LKL_ETH_ALEN;

		bind_ret = lkl_sys_bind(raw_fd, (struct lkl_sockaddr *)&sll,
					sizeof(sll));
		if (bind_ret < 0) {
			ipacc_log(LOG_ERR, "raw socket bind failed: %s",
				  lkl_strerror(bind_ret));
			lkl_sys_close(raw_fd);
			ctx->wan_raw_sock = -1;
			goto err_proxy;
		}

		ctx->wan_raw_sock = raw_fd;
	}

	/* 10. Configure HTB+FQ qdisc */
	if (qdisc_setup(ctx) < 0) {
		ipacc_log(LOG_ERR, "pacing setup failed");
		goto err_proxy;
	}

	/* 11. Mark running */
	ctx->sig.running = 1;
	ctx->lkl_ready = 1;

	ipacc_log(LOG_INFO, "ipacc-ng initialized successfully");
	return 0;

err_proxy:
	lkl_proxy_shutdown(ctx);
err_lkl:
	lkl_sys_halt();
err_wan_netio:
	ipacc_netio_destroy(ctx->wan_netio);
	ctx->wan_netio = NULL;
err_lan_netio:
	ipacc_netio_destroy(ctx->lan_netio);
	ctx->lan_netio = NULL;
err_none:
	return ERR_GENERIC;
}

void ipacc_run(struct ipacc_ctx *ctx)
{
	/*
	 * Main event loop: only proxy I/O.  WAN pacing is handled
	 * by the kernel HTB+FQ qdisc, so the main loop is never
	 * blocked by downstream qdisc EAGAIN.
	 */
	while (ctx->sig.running) {
		/* Handle proxy events (accept, relay, timeout) */
		if (!ctx->cfg.forward_only)
			lkl_proxy_poll(ctx);

		/* Check signal flags */
		if (ctx->sig.terminate)
			ipacc_shutdown(ctx);
		if (ctx->sig.stats) {
			ipacc_stats_dump(ctx);
			ctx->sig.stats = 0;
		}
	}
}

void ipacc_shutdown(struct ipacc_ctx *ctx)
{
	int lan_nd_id = ctx->lan_nd_id;
	int wan_nd_id = ctx->wan_nd_id;

	ipacc_log(LOG_INFO, "shutting down...");

	/*
	 * Block adapter callbacks from injecting packets into LKL
	 * while we tear down sessions, hooks, and the kernel itself.
	 */
	ctx->sig.shutting_down = 1;

	/* 1. Output final statistics BEFORE tearing anything down */
	ipacc_stats_dump(ctx);

	/* 2. Stop accept, clean up all sessions, close epoll */
	if (!ctx->cfg.forward_only) {
		lkl_proxy_shutdown(ctx);

		/* 3. Unregister TCP hooks */
		tcp_hook_unregister(lan_nd_id, TCP_HOOK_LAN);
		tcp_hook_unregister(wan_nd_id, TCP_HOOK_WAN);
	}

	/* 4. Close raw socket used for non-TCP qdisc */
	if (ctx->wan_raw_sock >= 0) {
		lkl_sys_close(ctx->wan_raw_sock);
		ctx->wan_raw_sock = -1;
	}

	/*
	 * 5. Halt LKL kernel (triggers poll thread exit + netdev cleanup).
	 *    adapter callbacks check sig.shutting_down and return
	 *    immediately, preventing packet injection during halt.
	 */
	lkl_sys_halt();

	/*
	 * 6. Destroy tables that adapter callbacks may access.
	 *    Must happen AFTER lkl_sys_halt() — while LKL is alive,
	 *    adapter_tx / adapter_rx can fire and access ipmac,
	 *    syn_pending, and session_registry.  Destroying them
	 *    before halting causes use-after-free and SIGSEGV.
	 */
	ipmac_table_destroy(&ctx->ipmac);
	session_registry_destroy(&ctx->sessions);
	syn_pending_destroy(&ctx->syn_pending);


	/* 8. Destroy netio backends (poll threads already exited) */
	ipacc_netio_destroy(ctx->wan_netio);
	ctx->wan_netio = NULL;
	ipacc_netio_destroy(ctx->lan_netio);
	ipacc_log(LOG_INFO, "shutdown complete");
}

int main(int argc, char **argv)
{
	int ret = 0;

	/* 1. Allocate global context */
	g_ctx = calloc(1, sizeof(*g_ctx));
	if (!g_ctx) {
		fprintf(stderr, "ipacc-ng: failed to allocate context\n");
		return ERR_MEMORY;
	}

	/* 2. Anti-reverse-engineering early init (before any I/O) */
	anti_re_early_init();

	/* 3. Parse command line and config file */
	if (ipacc_cfg_parse(&g_ctx->cfg, argc, argv) < 0) {
		fprintf(stderr, "ipacc-ng: configuration parse failed\n");
		ret = ERR_CFG_PARSE;
		goto err_exit;
	}

	/* 4. Initialize logging */
	ipacc_log_init(g_ctx->cfg.log.level, g_ctx->cfg.log.dedup_level,
		       g_ctx->cfg.log.path);

	/* 5. Register signal handlers */
	if (ipacc_sig_init() < 0) {
		ipacc_log(LOG_ERR, "Failed to register signal handlers");
		ret = ERR_GENERIC;
		goto err_exit;
	}

	/* 6. Verify code integrity (release builds only) */
#ifndef LKL_HOST_CONFIG_IPACC_TEST_MODE
	if (anti_integrity_check() < 0) {
		ipacc_log(LOG_ERR, "Code integrity check failed");
		ret = ERR_GENERIC;
		goto err_exit;
	}
	anti_bp_scan();
#endif

	/* 7. License verification (release builds only) */
#ifndef LKL_HOST_CONFIG_IPACC_TEST_MODE
	anti_timing_start();
	check_license();
	anti_timing_end(500000); /* 500 ms — single-step would take far longer */
#endif

	/* 8. Validate configuration */
	if (ipacc_cfg_validate(&g_ctx->cfg) < 0) {
		fprintf(stderr, "ipacc-ng: configuration validation failed\n");
		ret = ERR_CFG_VALIDATE;
		goto err_exit;
	}

	/* 9. Initialize all subsystems */
	if (ipacc_init(g_ctx) < 0) {
		ipacc_log(LOG_ERR, "Initialization failed, exiting");
		ret = ERR_GENERIC;
		goto err_exit;
	}

	/* 10. Post-init integrity re-verify (release only) */
#ifndef LKL_HOST_CONFIG_IPACC_TEST_MODE
	if (anti_integrity_check() < 0) {
		ipacc_log(LOG_ERR, "Post-init integrity check failed");
		ret = ERR_GENERIC;
		goto err_exit;
	}
	anti_bp_scan();
#endif

	/* 11. Run main event loop (blocks until shutdown) */
	ipacc_run(g_ctx);

	/* 12. Clean up and exit */
	free(g_ctx);
	g_ctx = NULL;

	return 0;

err_exit:
	free(g_ctx);
	g_ctx = NULL;
	return ret;
}
