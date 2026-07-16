#include <string.h>
#include <stdlib.h>
#include <arpa/inet.h>
#include <lkl.h>
#include <lkl_host.h>
#include <lkl/linux/in.h>
#include <lkl/linux/eventpoll.h>
#include <lkl/linux/if.h>
#include <lkl/linux/tcp.h>
#include "main.h"
#include "log.h"
#include "session.h"
#include "ipmac.h"
#include "proxy.h"

#ifndef IFNAMSIZ
#define IFNAMSIZ	16
#endif

#ifndef SOMAXCONN
#define SOMAXCONN	128
#endif

/*
 * TCP socket option constants from include/uapi/linux/tcp.h.
 * Not exported in LKL's userspace headers.
 */
#define TCP_NODELAY	1

#define TCP_SACK	23
#define TCP_TIMESTAMP	24
#define TCP_KEEPIDLE	4
#define TCP_KEEPINTVL	5
#define TCP_KEEPCNT	6
#define TCP_RETRANS	7
#define TCP_RETRANS_RETRIES	TCP_RETRANS

/* SHUT_ constants come from <sys/socket.h> via <arpa/inet.h> */

#define MAX_EPOLL_EVENTS 256
#define POLL_TIMEOUT_MS	 100
#define RELAY_BUF_SIZE	 262144

/* Forward declarations */
static int proxy_accept(struct ipacc_ctx *ctx, int listen_fd);
static int proxy_connect(struct ipacc_ctx *ctx, struct ipacc_session *sess);
static int proxy_handle_session_event(struct ipacc_ctx *ctx,
				      struct ipacc_session *sess,
				      uint32_t events, int fd);
static int proxy_relay(struct ipacc_ctx *ctx, struct ipacc_session *sess,
		       int from_fd, int to_fd, int dir);
static int proxy_drain_buffer(struct ipacc_ctx *ctx,
			      struct ipacc_session *sess,
			      int to_fd, int buf_dir);
static void proxy_close_session(struct ipacc_ctx *ctx,
				struct ipacc_session *sess);
static int proxy_make_nonblocking(int fd);
static int syn_pending_lookup(struct syn_pending_table *tbl,
				     uint32_t src_ip, uint16_t src_port,
				     uint32_t *dst_ip, uint16_t *dst_port);

/* Set fd to non-blocking mode */
static int proxy_make_nonblocking(int fd)
{
	int flags;

	flags = lkl_sys_fcntl(fd, LKL_F_GETFL, 0);
	if (flags < 0)
		return flags;
	return lkl_sys_fcntl(fd, LKL_F_SETFL, flags | LKL_O_NONBLOCK);
}

/*
 * Look up SYN pending table by source IP and source port only.
 * Called at accept time after dst has been rewritten to LKL_INADDR_ANY:0;
 * retrieves the original destination address.
 */
static int syn_pending_lookup(struct syn_pending_table *tbl,
				     uint32_t src_ip, uint16_t src_port,
				     uint32_t *dst_ip, uint16_t *dst_port)
{
	int i;

	lkl_mutex_lock(tbl->lock);

	for (i = 0; i < SYN_PENDING_MAX; i++) {
		struct syn_pending_entry *e = &tbl->entries[i];

		if (!e->used)
			continue;
		if (e->src_ip == src_ip && e->src_port == src_port) {
			*dst_ip = e->dst_ip;
			*dst_port = e->dst_port;
			lkl_mutex_unlock(tbl->lock);
			return 0;
		}
	}

	lkl_mutex_unlock(tbl->lock);
	return -1;
}

/* Configure WAN socket optimizations: BBR, BDP buffers, SACK, SCPS-TP etc. */
int wan_socket_setup(int fd, struct ipacc_ctx *ctx)
{
	int on = 1;
	uint64_t bdp;
	int buf_size;

	/* 1. Congestion control */
	{
		int ret = lkl_sys_setsockopt(fd, LKL_IPPROTO_TCP, LKL_TCP_CONGESTION,
					     ctx->cfg.tcp.channel_condition ? "cubic" : "bbr",
					     ctx->cfg.tcp.channel_condition ? 6 : 4);
		if (ret < 0) {
			ipacc_log(LOG_ERR, "wan: setsockopt(TCP_CONGESTION) failed: %s",
				  lkl_strerror(ret));
			return -1;
		}
	}

	/* 2. Calculate BDP */
	bdp = BDP_BYTES(ctx->cfg.qdisc.wan_bandwidth_bps,
			ctx->cfg.qdisc.wan_rtt_ms);

	/* 3. Socket buffer = 2 * BDP, clamped via session.h bounds */
	{
		uint64_t tmp = bdp * 2;

		if (tmp < SESS_BUF_MIN)
			tmp = SESS_BUF_MIN;
		if (tmp > SESS_BUF_MAX)
			tmp = SESS_BUF_MAX;
		buf_size = (int)tmp;
	}

	{
		int ret = lkl_sys_setsockopt(fd, LKL_SOL_SOCKET, LKL_SO_SNDBUF,
					     (char *)&buf_size, sizeof(buf_size));
		if (ret < 0) {
			ipacc_log(LOG_ERR, "wan: setsockopt(SO_SNDBUF) failed: %s",
				  lkl_strerror(ret));
			return -1;
		}
	}
	{
		int ret = lkl_sys_setsockopt(fd, LKL_SOL_SOCKET, LKL_SO_RCVBUF,
					     (char *)&buf_size, sizeof(buf_size));
		if (ret < 0) {
			ipacc_log(LOG_ERR, "wan: setsockopt(SO_RCVBUF) failed: %s",
				  lkl_strerror(ret));
			return -1;
		}
	}

	/* 4. SACK — enabled globally via sysctl
	 * (net.ipv4.tcp_sack), not settable per-socket
	 * in modern kernels.
	 */

	/* 5. Timestamps — enabled globally via sysctl
	 * (net.ipv4.tcp_timestamps), not settable per-socket
	 * in modern kernels.
	 */

	/* 6. Disable Nagle */
	{
		int ret = lkl_sys_setsockopt(fd, LKL_IPPROTO_TCP, TCP_NODELAY,
					     (char *)&on, sizeof(on));
		if (ret < 0) {
			ipacc_log(LOG_ERR, "wan: setsockopt(TCP_NODELAY) failed: %s",
				  lkl_strerror(ret));
			return -1;
		}
	}

	/* 7. Keepalive */
	{
		int keepalive_idle = ctx->cfg.tcp.keepalive_idle;
		int keepalive_intvl = ctx->cfg.tcp.keepalive_intvl;
		int keepalive_probes = ctx->cfg.tcp.keepalive_probes;
		int ret;

		ret = lkl_sys_setsockopt(fd, LKL_SOL_SOCKET, LKL_SO_KEEPALIVE,
					 (char *)&on, sizeof(on));
		if (ret < 0) {
			ipacc_log(LOG_ERR, "wan: setsockopt(SO_KEEPALIVE) failed: %s",
				  lkl_strerror(ret));
			return -1;
		}
		ret = lkl_sys_setsockopt(fd, LKL_IPPROTO_TCP, TCP_KEEPIDLE,
					 (char *)&keepalive_idle, sizeof(keepalive_idle));
		if (ret < 0) {
			ipacc_log(LOG_ERR, "wan: setsockopt(TCP_KEEPIDLE) failed: %s",
				  lkl_strerror(ret));
			return -1;
		}
		ret = lkl_sys_setsockopt(fd, LKL_IPPROTO_TCP, TCP_KEEPINTVL,
					 (char *)&keepalive_intvl, sizeof(keepalive_intvl));
		if (ret < 0) {
			ipacc_log(LOG_ERR, "wan: setsockopt(TCP_KEEPINTVL) failed: %s",
				  lkl_strerror(ret));
			return -1;
		}
		ret = lkl_sys_setsockopt(fd, LKL_IPPROTO_TCP, TCP_KEEPCNT,
					 (char *)&keepalive_probes, sizeof(keepalive_probes));
		if (ret < 0) {
			ipacc_log(LOG_ERR, "wan: setsockopt(TCP_KEEPCNT) failed: %s",
				  lkl_strerror(ret));
			return -1;
		}
	}

	/* 8. Long loss recovery - increase retransmit retries */
	{
		int retries = 15;
		int ret = lkl_sys_setsockopt(fd, LKL_IPPROTO_TCP, TCP_RETRANS_RETRIES,
					     (char *)&retries, sizeof(retries));
		if (ret < 0) {
			ipacc_log(LOG_ERR, "wan: setsockopt(TCP_RETRANS) failed: %s",
				  lkl_strerror(ret));
			return -1;
		}
	}

	/* 9. SCPS-TP Option 20 */
	if (ctx->cfg.tcp.scps_tp) {
		int ret = lkl_sys_setsockopt(fd, LKL_IPPROTO_TCP, LKL_TCP_SCPS_TP_OPT,
					     (char *)&on, sizeof(on));
		if (ret < 0) {
			ipacc_log(LOG_ERR, "wan: setsockopt(TCP_ACCELERATION) failed: %s",
				  lkl_strerror(ret));
			return -1;
		}
	}

	/* 10. PMTU discovery */
	{
		int mtu_probe = 2;  /* IP_PMTUDISC_PROBE */
		int ret = lkl_sys_setsockopt(fd, LKL_IPPROTO_IP, LKL_IP_MTU_DISCOVER,
					     (char *)&mtu_probe, sizeof(mtu_probe));
		if (ret < 0) {
			ipacc_log(LOG_ERR, "wan: setsockopt(IP_MTU_DISCOVER) failed: %s",
				  lkl_strerror(ret));
			return -1;
		}
	}

	return 0;
}

void wan_tcp_info_dump(int fd, struct ipacc_ctx *ctx)
{
	struct lkl_tcp_info info;
	int info_len = sizeof(info);

	memset(&info, 0, sizeof(info));
	if (lkl_sys_getsockopt(fd, LKL_IPPROTO_TCP, LKL_TCP_INFO,
			       (void *)&info, &info_len) < 0) {
		ipacc_log(LOG_WARN, "wan_tcp_info: getsockopt(TCP_INFO) failed");
		return;
	}

	ipacc_log(LOG_INFO,
		  "WAN-TCP: fd=%d state=%d ca_state=%d "
		  "cwnd=%u ssthresh=%u rtt=%uus min_rtt=%uus "
		  "mss=%u pacing_rate=%llu delivery_rate=%llu "
		  "retrans=%u(%u) unacked=%u lost=%u "
		  "bytes_sent=%llu bytes_retrans=%llu "
		  "segs_out=%u segs_in=%u "
		  "notsent=%u sndbuf_lim=%lluus rwnd_lim=%lluus "
		  "busy=%lluus",
		  fd, info.tcpi_state, info.tcpi_ca_state,
		  info.tcpi_snd_cwnd, info.tcpi_snd_ssthresh,
		  info.tcpi_rtt, info.tcpi_min_rtt,
		  info.tcpi_snd_mss,
		  (unsigned long long)info.tcpi_pacing_rate,
		  (unsigned long long)info.tcpi_delivery_rate,
		  info.tcpi_retrans, info.tcpi_total_retrans,
		  info.tcpi_unacked, info.tcpi_lost,
		  (unsigned long long)info.tcpi_bytes_sent,
		  (unsigned long long)info.tcpi_bytes_retrans,
		  info.tcpi_segs_out, info.tcpi_segs_in,
		  info.tcpi_notsent_bytes,
		  (unsigned long long)info.tcpi_sndbuf_limited,
		  (unsigned long long)info.tcpi_rwnd_limited,
		  (unsigned long long)info.tcpi_busy_time);
}

/*
 * lkl_proxy_init - Initialize the TCP proxy engine.
 *
 * Creates the epoll fd, LAN and WAN transparent listen sockets,
 * and initializes the session and SYN pending registries.
 */
int lkl_proxy_init(struct ipacc_ctx *ctx)
{
	int on = 1;
	struct lkl_sockaddr_in addr;
	struct lkl_epoll_event ev;

	/* Create epoll */
	ctx->epoll_fd = lkl_sys_epoll_create(0);
	if (ctx->epoll_fd < 0) {
		ipacc_log(LOG_ERR, "epoll_create failed: %s",
			  lkl_strerror(ctx->epoll_fd));
		return ctx->epoll_fd;
	}

	/* LAN listen socket (accepts TCP1 from host1) */
	ctx->lan_listen_fd = lkl_sys_socket(LKL_AF_INET, LKL_SOCK_STREAM, 0);
	if (ctx->lan_listen_fd < 0) {
		ipacc_log(LOG_ERR, "LAN listen socket failed: %s",
			  lkl_strerror(ctx->lan_listen_fd));
		lkl_sys_close(ctx->epoll_fd);
		ctx->epoll_fd = -1;
		return ctx->lan_listen_fd;
	}

	{
		int ret = lkl_sys_setsockopt(ctx->lan_listen_fd, LKL_IPPROTO_IP,
					     LKL_IP_TRANSPARENT,
					     (char *)&on, sizeof(on));
		if (ret < 0) {
			ipacc_log(LOG_ERR, "lan: setsockopt(IP_TRANSPARENT) failed: %s",
				  lkl_strerror(ret));
			lkl_sys_close(ctx->lan_listen_fd);
			lkl_sys_close(ctx->epoll_fd);
			ctx->lan_listen_fd = -1;
			ctx->epoll_fd = -1;
			return -1;
		}
	}
	{
		int ret = lkl_sys_setsockopt(ctx->lan_listen_fd, LKL_SOL_SOCKET,
					     LKL_SO_REUSEADDR,
					     (char *)&on, sizeof(on));
		if (ret < 0) {
			ipacc_log(LOG_ERR, "lan: setsockopt(SO_REUSEADDR) failed: %s",
				  lkl_strerror(ret));
			lkl_sys_close(ctx->lan_listen_fd);
			lkl_sys_close(ctx->epoll_fd);
			ctx->lan_listen_fd = -1;
			ctx->epoll_fd = -1;
			return -1;
		}
	}
	{
		int ret = lkl_sys_setsockopt(ctx->lan_listen_fd, LKL_IPPROTO_IP,
					     LKL_IP_BIND_ADDRESS_NO_PORT,
					     (char *)&on, sizeof(on));
		if (ret < 0) {
			ipacc_log(LOG_ERR, "lan: setsockopt(IP_BIND_ADDRESS_NO_PORT) failed: %s",
				  lkl_strerror(ret));
			lkl_sys_close(ctx->lan_listen_fd);
			lkl_sys_close(ctx->epoll_fd);
			ctx->lan_listen_fd = -1;
			ctx->epoll_fd = -1;
			return -1;
		}
	}
	{
		int lan_ifindex = lkl_netdev_get_ifindex(ctx->lan_nd_id);
		int ret = lkl_sys_setsockopt(ctx->lan_listen_fd, LKL_SOL_SOCKET,
					     LKL_SO_BINDTOIFINDEX,
					     (char *)&lan_ifindex, sizeof(lan_ifindex));
		if (ret < 0) {
			ipacc_log(LOG_ERR, "lan: setsockopt(SO_BINDTOIFINDEX) failed: %s",
				  lkl_strerror(ret));
			lkl_sys_close(ctx->lan_listen_fd);
			lkl_sys_close(ctx->epoll_fd);
			ctx->lan_listen_fd = -1;
			ctx->epoll_fd = -1;
			return -1;
		}
	}

	memset(&addr, 0, sizeof(addr));
	addr.sin_family = LKL_AF_INET;
	addr.sin_addr.lkl_s_addr = LKL_INADDR_ANY;
	addr.sin_port = 0;  /* wildcard port */

	if (lkl_sys_bind(ctx->lan_listen_fd, (struct lkl_sockaddr *)&addr,
			 sizeof(addr)) < 0) {
		ipacc_log(LOG_ERR, "LAN bind failed");
		lkl_sys_close(ctx->lan_listen_fd);
		lkl_sys_close(ctx->epoll_fd);
		return -1;
	}

	if (lkl_sys_listen(ctx->lan_listen_fd, SOMAXCONN) < 0) {
		ipacc_log(LOG_ERR, "LAN listen failed");
		lkl_sys_close(ctx->lan_listen_fd);
		lkl_sys_close(ctx->epoll_fd);
		return -1;
	}

	/* WAN listen socket (accepts TCP2 from peer gateway) */
	ctx->wan_listen_fd = lkl_sys_socket(LKL_AF_INET, LKL_SOCK_STREAM, 0);
	if (ctx->wan_listen_fd < 0) {
		ipacc_log(LOG_ERR, "WAN listen socket failed: %s",
			  lkl_strerror(ctx->wan_listen_fd));
		lkl_sys_close(ctx->lan_listen_fd);
		lkl_sys_close(ctx->epoll_fd);
		return ctx->wan_listen_fd;
	}

	{
		int ret = lkl_sys_setsockopt(ctx->wan_listen_fd, LKL_IPPROTO_IP,
					     LKL_IP_TRANSPARENT,
					     (char *)&on, sizeof(on));
		if (ret < 0) {
			ipacc_log(LOG_ERR, "wan: setsockopt(IP_TRANSPARENT) failed: %s",
				  lkl_strerror(ret));
			lkl_sys_close(ctx->wan_listen_fd);
			lkl_sys_close(ctx->lan_listen_fd);
			lkl_sys_close(ctx->epoll_fd);
			ctx->wan_listen_fd = -1;
			ctx->lan_listen_fd = -1;
			ctx->epoll_fd = -1;
			return -1;
		}
	}
	{
		int ret = lkl_sys_setsockopt(ctx->wan_listen_fd, LKL_SOL_SOCKET,
					     LKL_SO_REUSEADDR,
					     (char *)&on, sizeof(on));
		if (ret < 0) {
			ipacc_log(LOG_ERR, "wan: setsockopt(SO_REUSEADDR) failed: %s",
				  lkl_strerror(ret));
			lkl_sys_close(ctx->wan_listen_fd);
			lkl_sys_close(ctx->lan_listen_fd);
			lkl_sys_close(ctx->epoll_fd);
			ctx->wan_listen_fd = -1;
			ctx->lan_listen_fd = -1;
			ctx->epoll_fd = -1;
			return -1;
		}
	}
	{
		int ret = lkl_sys_setsockopt(ctx->wan_listen_fd, LKL_IPPROTO_IP,
					     LKL_IP_BIND_ADDRESS_NO_PORT,
					     (char *)&on, sizeof(on));
		if (ret < 0) {
			ipacc_log(LOG_ERR, "wan: setsockopt(IP_BIND_ADDRESS_NO_PORT) failed: %s",
				  lkl_strerror(ret));
			lkl_sys_close(ctx->wan_listen_fd);
			lkl_sys_close(ctx->lan_listen_fd);
			lkl_sys_close(ctx->epoll_fd);
			ctx->wan_listen_fd = -1;
			ctx->lan_listen_fd = -1;
			ctx->epoll_fd = -1;
			return -1;
		}
	}
	{
		int wan_ifindex = lkl_netdev_get_ifindex(ctx->wan_nd_id);
		int ret = lkl_sys_setsockopt(ctx->wan_listen_fd, LKL_SOL_SOCKET,
					     LKL_SO_BINDTOIFINDEX,
					     (char *)&wan_ifindex, sizeof(wan_ifindex));
		if (ret < 0) {
			ipacc_log(LOG_ERR, "wan: setsockopt(SO_BINDTOIFINDEX) failed: %s",
				  lkl_strerror(ret));
			lkl_sys_close(ctx->wan_listen_fd);
			lkl_sys_close(ctx->lan_listen_fd);
			lkl_sys_close(ctx->epoll_fd);
			ctx->wan_listen_fd = -1;
			ctx->lan_listen_fd = -1;
			ctx->epoll_fd = -1;
			return -1;
		}
	}

	/* Pre-configure WAN listen socket options (inherited by accepted fds).
	 * SO_RCVBUF MUST be set before listen() so TCP window scale factor
	 * is negotiated correctly during the 3-way handshake.
	 */
	{
		uint64_t bdp = BDP_BYTES(ctx->cfg.qdisc.wan_bandwidth_bps,
					 ctx->cfg.qdisc.wan_rtt_ms);
		uint64_t tmp = bdp * 2;
		int rcvbuf;

		if (tmp < SESS_BUF_MIN)
			tmp = SESS_BUF_MIN;
		if (tmp > SESS_BUF_MAX)
			tmp = SESS_BUF_MAX;
		rcvbuf = (int)tmp;

		{
			int ret = lkl_sys_setsockopt(ctx->wan_listen_fd, LKL_SOL_SOCKET,
						     LKL_SO_RCVBUF,
						     (char *)&rcvbuf, sizeof(rcvbuf));
			if (ret < 0) {
				ipacc_log(LOG_ERR, "wan: setsockopt(SO_RCVBUF) failed: %s",
					  lkl_strerror(ret));
				lkl_sys_close(ctx->wan_listen_fd);
				lkl_sys_close(ctx->lan_listen_fd);
				lkl_sys_close(ctx->epoll_fd);
				ctx->wan_listen_fd = -1;
				ctx->lan_listen_fd = -1;
				ctx->epoll_fd = -1;
				return -1;
			}
		}
	}
	{
		int ret = lkl_sys_setsockopt(ctx->wan_listen_fd, LKL_IPPROTO_TCP,
					     LKL_TCP_CONGESTION, ctx->cfg.tcp.channel_condition ? "cubic" : "bbr",
					     ctx->cfg.tcp.channel_condition ? 6 : 4);
		if (ret < 0) {
			ipacc_log(LOG_ERR, "wan: setsockopt(TCP_CONGESTION) failed: %s",
				  lkl_strerror(ret));
			lkl_sys_close(ctx->wan_listen_fd);
			lkl_sys_close(ctx->lan_listen_fd);
			lkl_sys_close(ctx->epoll_fd);
			ctx->wan_listen_fd = -1;
			ctx->lan_listen_fd = -1;
			ctx->epoll_fd = -1;
			return -1;
		}
	}
	{
		int ret = lkl_sys_setsockopt(ctx->wan_listen_fd, LKL_IPPROTO_TCP,
					     TCP_NODELAY, (char *)&on, sizeof(on));
		if (ret < 0) {
			ipacc_log(LOG_ERR, "wan: setsockopt(TCP_NODELAY) failed: %s",
				  lkl_strerror(ret));
			lkl_sys_close(ctx->wan_listen_fd);
			lkl_sys_close(ctx->lan_listen_fd);
			lkl_sys_close(ctx->epoll_fd);
			ctx->wan_listen_fd = -1;
			ctx->lan_listen_fd = -1;
			ctx->epoll_fd = -1;
			return -1;
		}
	}
	if (ctx->cfg.tcp.scps_tp) {
		int ret = lkl_sys_setsockopt(ctx->wan_listen_fd, LKL_IPPROTO_TCP,
					     LKL_TCP_SCPS_TP_OPT, (char *)&on, sizeof(on));
		if (ret < 0) {
			ipacc_log(LOG_ERR, "wan: setsockopt(TCP_ACCELERATION) failed: %s",
				  lkl_strerror(ret));
			lkl_sys_close(ctx->wan_listen_fd);
			lkl_sys_close(ctx->lan_listen_fd);
			lkl_sys_close(ctx->epoll_fd);
			ctx->wan_listen_fd = -1;
			ctx->lan_listen_fd = -1;
			ctx->epoll_fd = -1;
			return -1;
		}
	}

	memset(&addr, 0, sizeof(addr));
	addr.sin_family = LKL_AF_INET;
	addr.sin_addr.lkl_s_addr = LKL_INADDR_ANY;
	addr.sin_port = 0;

	if (lkl_sys_bind(ctx->wan_listen_fd, (struct lkl_sockaddr *)&addr,
			 sizeof(addr)) < 0) {
		ipacc_log(LOG_ERR, "WAN bind failed");
		lkl_sys_close(ctx->lan_listen_fd);
		lkl_sys_close(ctx->wan_listen_fd);
		lkl_sys_close(ctx->epoll_fd);
		return -1;
	}

	if (lkl_sys_listen(ctx->wan_listen_fd, SOMAXCONN) < 0) {
		ipacc_log(LOG_ERR, "WAN listen failed");
		lkl_sys_close(ctx->lan_listen_fd);
		lkl_sys_close(ctx->wan_listen_fd);
		lkl_sys_close(ctx->epoll_fd);
		return -1;
	}

	/* Add listen sockets to epoll */
	memset(&ev, 0, sizeof(ev));
	ev.events = LKL_EPOLLIN;
	ev.data = (__lkl__u64)ctx->lan_listen_fd;
	if (lkl_sys_epoll_ctl(ctx->epoll_fd, LKL_EPOLL_CTL_ADD,
			      ctx->lan_listen_fd, &ev) < 0) {
		ipacc_log(LOG_ERR, "epoll add LAN listen failed");
		lkl_sys_close(ctx->lan_listen_fd);
		lkl_sys_close(ctx->wan_listen_fd);
		lkl_sys_close(ctx->epoll_fd);
		return -1;
	}

	ev.data = (__lkl__u64)ctx->wan_listen_fd;
	if (lkl_sys_epoll_ctl(ctx->epoll_fd, LKL_EPOLL_CTL_ADD,
			      ctx->wan_listen_fd, &ev) < 0) {
		ipacc_log(LOG_ERR, "epoll add WAN listen failed");
		lkl_sys_close(ctx->lan_listen_fd);
		lkl_sys_close(ctx->wan_listen_fd);
		lkl_sys_close(ctx->epoll_fd);
		return -1;
	}

	/* Initialize session registry */
	session_registry_init(&ctx->sessions, ctx->cfg.tcp.max_sessions);

	/* Initialize SYN pending table */
	syn_pending_init(&ctx->syn_pending,
			 SYN_PENDING_EXPIRE_MS(ctx->cfg.qdisc.wan_rtt_ms));

	/* Initialize IP->MAC mapping table */
	ipmac_table_init(&ctx->ipmac);

	ipacc_log(LOG_INFO,
		  "proxy initialized: lan_fd=%d wan_fd=%d epoll_fd=%d",
		  ctx->lan_listen_fd, ctx->wan_listen_fd, ctx->epoll_fd);

	return 0;
}

/*
 * proxy_accept - Handle new connection on a transparent listen socket.
 *
 * Accepts TCP1 (on LAN for gw1 or on WAN for gw2), recovers the original
 * destination from the SYN pending table, allocates a session, and initiates
 * the peer connection via proxy_connect().
 *
 * State transition: none -> SESS_ACCEPTING -> (proxy_connect) SESS_CONNECTING
 */
static int proxy_accept(struct ipacc_ctx *ctx, int listen_fd)
{
	struct ipacc_session *sess;
	struct lkl_sockaddr_in peer_addr;
	struct lkl_sockaddr_in local_addr;
	int peer_addrlen = sizeof(peer_addr);
	int local_addrlen = sizeof(local_addr);
	int new_fd;
	int role;
	uint32_t orig_src_ip, orig_dst_ip = 0;
	uint16_t orig_src_port, orig_dst_port = 0;
	int ret;

	ipacc_log(LOG_DEBUG, "accept: trying listen_fd=%d", listen_fd);
	new_fd = lkl_sys_accept(listen_fd, (struct lkl_sockaddr *)&peer_addr,
				&peer_addrlen);
	if (new_fd < 0) {
		if (new_fd == -LKL_EAGAIN || new_fd == -LKL_EWOULDBLOCK) {
			ipacc_log(LOG_DEBUG, "accept: EAGAIN on fd=%d", listen_fd);
			return 0;  /* No more pending connections */
		}
		ipacc_log(LOG_WARN, "accept failed: %s (ret=%d) on fd=%d",
			  lkl_strerror(new_fd), new_fd, listen_fd);
		return new_fd;
	}
	/* Extract peer address (source of the original connection) */
	orig_src_ip = peer_addr.sin_addr.lkl_s_addr;
	orig_src_port = peer_addr.sin_port;

	ipacc_log(LOG_DEBUG, "accept: new_fd=%d src=%08x:%d", new_fd,
		  orig_src_ip, ntohs(orig_src_port));

	/* Get local address (dummy LKL_INADDR_ANY:0 after TCP hook rewrite).
	 * The actual destination is recovered from the SYN pending table.
	 */
	(void)lkl_sys_getsockname(new_fd, (struct lkl_sockaddr *)&local_addr,
			    &local_addrlen);

	/* Determine role: gw1 accepts on LAN, gw2 accepts on WAN */
	if (listen_fd == ctx->lan_listen_fd)
		role = ACCEPT_ON_LAN;
	else
		role = ACCEPT_ON_WAN;

	/* Recover original destination from SYN pending table */
	ret = syn_pending_lookup(&ctx->syn_pending, orig_src_ip,
					orig_src_port, &orig_dst_ip,
					&orig_dst_port);
	if (ret < 0) {
		ipacc_log(LOG_WARN,
			  "SYN pending lookup failed: src=%08x:%d role=%d",
			  orig_src_ip, ntohs(orig_src_port), role);
		lkl_sys_close(new_fd);
		return -1;
	}

	/* Allocate session */
	sess = session_alloc(&ctx->sessions, &ctx->cfg.qdisc);
	if (!sess) {
		ipacc_log(LOG_WARN, "session_alloc failed (max=%d count=%d)",
			  ctx->sessions.max_sessions, ctx->sessions.count);
		ctx->stats.sessions_failed++;
		lkl_sys_close(new_fd);
		return -1;
	}

	/* Initialize session fields */
	sess->role = role;
	sess->orig_src_ip = orig_src_ip;
	sess->orig_dst_ip = orig_dst_ip;
	sess->orig_src_port = orig_src_port;
	sess->orig_dst_port = orig_dst_port;



	sess->create_time = ipacc_time_ms();
	sess->last_activity = sess->create_time;

	/* Session created: remove the SYN pending entry immediately.
	 * The ipmac table (populated on SYN RX) provides MAC addresses
	 * for data packets independently of this table. */
	syn_pending_remove(&ctx->syn_pending, orig_src_ip, orig_src_port);

	if (role == ACCEPT_ON_LAN) {
		/* gw1: accepted fd is LAN side */
		sess->lan_fd = new_fd;
		sess->wan_fd = -1;
	} else {
		/* gw2: accepted fd is WAN side */
		sess->lan_fd = -1;
		sess->wan_fd = new_fd;
	}

	/* Set non-blocking on the accepted fd */
	if (proxy_make_nonblocking(new_fd) < 0)
		ipacc_log(LOG_WARN, "accept: nonblocking failed fd=%d", new_fd);

	/* Apply WAN optimizations for gw2's accepted WAN fd */
	if (role == ACCEPT_ON_WAN) {
		int _ret_wan = wan_socket_setup(new_fd, ctx);
		if (_ret_wan < 0) {
			ipacc_log(LOG_WARN, "accept: wan_socket_setup failed fd=%d", new_fd);
			session_free(&ctx->sessions, sess);
			lkl_sys_close(new_fd);
			return -1;
		}
	}

	/* Apply LAN socket buffer tuning for gw1's accepted LAN fd */
	if (role == ACCEPT_ON_LAN) {
		int buf_size = (int)ctx->per_socket_buf;
		int on = 1;

		lkl_sys_setsockopt(new_fd, LKL_SOL_SOCKET, LKL_SO_SNDBUF,
				   (char *)&buf_size, sizeof(buf_size));
		lkl_sys_setsockopt(new_fd, LKL_SOL_SOCKET, LKL_SO_RCVBUF,
				   (char *)&buf_size, sizeof(buf_size));
		lkl_sys_setsockopt(new_fd, LKL_IPPROTO_TCP, LKL_TCP_NODELAY,
				   (char *)&on, sizeof(on));
	}

	/* Insert into session hash table for fast tuple-based lookups */
	session_hash_insert(&ctx->sessions, sess);

	/* Add accepted fd to epoll (wait for data) */
	{
		struct lkl_epoll_event ev;

		memset(&ev, 0, sizeof(ev));
		ev.events = LKL_EPOLLIN;
		ev.data = (__lkl__u64)new_fd;
		if (lkl_sys_epoll_ctl(ctx->epoll_fd, LKL_EPOLL_CTL_ADD, new_fd,
				  &ev) < 0)
			ipacc_log(LOG_WARN, "accept: epoll add failed fd=%d", new_fd);
	}

	sess->state = SESS_ACCEPTING;

	ipacc_log(LOG_DEBUG,
		  "accepted: fd=%d role=%s src=%08x:%d dst=%08x:%d",
		  new_fd,
		  role == ACCEPT_ON_LAN ? "lan" : "wan",
		  orig_src_ip, ntohs(orig_src_port),
		  orig_dst_ip, ntohs(orig_dst_port));

	/* Initiate the peer connection */
	ret = proxy_connect(ctx, sess);
	if (ret < 0) {
		ipacc_log(LOG_WARN,
			  "proxy_connect failed for session src=%08x:%d",
			  orig_src_ip, ntohs(orig_src_port));
		proxy_close_session(ctx, sess);
		return ret;
	}

	return 0;
}

/*
 * proxy_connect - Create the peer socket and connect to the original
 * destination through the opposite netdev.
 *
 * For gw1: creates wan_fd, binds to WAN device, connects to orig_dst.
 * For gw2: creates lan_fd, binds to LAN device, connects to orig_dst.
 *
 * Both use LKL_IP_TRANSPARENT to preserve the original source address.
 *
 * State transition: SESS_ACCEPTING -> SESS_CONNECTING (async)
 *                            or -> SESS_ESTABLISHED (immediate success)
 */
static int proxy_connect(struct ipacc_ctx *ctx, struct ipacc_session *sess)
{
	int new_fd;
	struct lkl_sockaddr_in bind_addr;
	struct lkl_sockaddr_in dst_addr;
	struct lkl_epoll_event ev;
	long ret;

	/* Create socket */
	new_fd = lkl_sys_socket(LKL_AF_INET, LKL_SOCK_STREAM, 0);
	if (new_fd < 0) {
		ipacc_log(LOG_ERR, "proxy_connect: socket failed: %s",
			  lkl_strerror(new_fd));
		return new_fd;
	}

	/* Set LKL_IP_TRANSPARENT for source address spoofing */
	{
		int on = 1;
		int ret = lkl_sys_setsockopt(new_fd, LKL_IPPROTO_IP, LKL_IP_TRANSPARENT,
					     (char *)&on, sizeof(on));
		if (ret < 0) {
			ipacc_log(LOG_ERR, "proxy_connect: setsockopt(IP_TRANSPARENT) failed: %s",
				  lkl_strerror(ret));
			lkl_sys_close(new_fd);
			return -1;
		}
	}

	/* Bind to original source address */
	memset(&bind_addr, 0, sizeof(bind_addr));
	bind_addr.sin_family = LKL_AF_INET;
	bind_addr.sin_addr.lkl_s_addr = sess->orig_src_ip;
	bind_addr.sin_port = sess->orig_src_port;

	/*
	 * Allow reuse of local port so that:
	 * 1) Rapid reconnects don't fail on TIME_WAIT (e.g. FTP port 20).
	 * 2) Concurrent connections from the same source port to different
	 *    destinations can coexist (different 4-tuples, same local addr).
	 * Without this, the second bind to e.g. server:20 fails EADDRINUSE.
	 */
	{
		int on = 1;

		lkl_sys_setsockopt(new_fd, LKL_SOL_SOCKET, LKL_SO_REUSEADDR,
				   (char *)&on, sizeof(on));
	}

	ret = lkl_sys_bind(new_fd, (struct lkl_sockaddr *)&bind_addr,
			 sizeof(bind_addr));
	if (ret < 0) {
		ipacc_log(LOG_WARN,
			  "proxy_connect: bind to %08x:%d failed: %s",
			  sess->orig_src_ip,
			  ntohs(sess->orig_src_port),
			  lkl_strerror(ret));
		lkl_sys_close(new_fd);
		return -1;
	}

	/* Bind to device by ifindex (avoids namespacing mismatch
	 * between host interface names and LKL kernel names).
	 */
	{
		int ifindex;

		if (sess->role == ACCEPT_ON_LAN) {
			sess->wan_fd = new_fd;
			ifindex = lkl_netdev_get_ifindex(ctx->wan_nd_id);
		} else {
			sess->lan_fd = new_fd;
			ifindex = lkl_netdev_get_ifindex(ctx->lan_nd_id);
		}

		if (lkl_sys_setsockopt(new_fd, LKL_SOL_SOCKET,
				       LKL_SO_BINDTOIFINDEX,
				       (char *)&ifindex,
				       sizeof(ifindex)) < 0) {
			ipacc_log(LOG_WARN,
				  "proxy_connect: bind to ifindex %d failed",
				  ifindex);
			lkl_sys_close(new_fd);
			if (sess->role == ACCEPT_ON_LAN)
				sess->wan_fd = -1;
			else
				sess->lan_fd = -1;
			return -1;
		}
	}

	/* Apply socket optimizations before connect for window scale negotiation */
	if (sess->role == ACCEPT_ON_LAN) {
		int _ret_ws = wan_socket_setup(new_fd, ctx);
		if (_ret_ws < 0) {
			ipacc_log(LOG_WARN, "proxy_connect: wan_socket_setup failed fd=%d", new_fd);
			lkl_sys_close(new_fd);
			if (sess->role == ACCEPT_ON_LAN)
				sess->wan_fd = -1;
			else
				sess->lan_fd = -1;
			return -1;
		}
	} else {
		int buf_size = (int)ctx->per_socket_buf;
		int on = 1;

		lkl_sys_setsockopt(new_fd, LKL_SOL_SOCKET, LKL_SO_SNDBUF,
				   (char *)&buf_size, sizeof(buf_size));
		lkl_sys_setsockopt(new_fd, LKL_SOL_SOCKET, LKL_SO_RCVBUF,
				   (char *)&buf_size, sizeof(buf_size));
		lkl_sys_setsockopt(new_fd, LKL_IPPROTO_TCP, LKL_TCP_NODELAY,
				   (char *)&on, sizeof(on));
	}

	/* Set non-blocking for async connect */
	if (proxy_make_nonblocking(new_fd) < 0)
		ipacc_log(LOG_WARN, "proxy_connect: nonblocking failed fd=%d", new_fd);

	/* Connect to original destination */
	memset(&dst_addr, 0, sizeof(dst_addr));
	dst_addr.sin_family = LKL_AF_INET;
	dst_addr.sin_addr.lkl_s_addr = sess->orig_dst_ip;
	dst_addr.sin_port = sess->orig_dst_port;

	sess->connect_start = ipacc_time_ms();
	ret = lkl_sys_connect(new_fd, (struct lkl_sockaddr *)&dst_addr,
			      sizeof(dst_addr));

	if (ret == 0) {
		/* Immediate connect success */
		sess->state = SESS_ESTABLISHED;

		memset(&ev, 0, sizeof(ev));
		ev.events = LKL_EPOLLIN;
		ev.data = (__lkl__u64)new_fd;
		if (lkl_sys_epoll_ctl(ctx->epoll_fd, LKL_EPOLL_CTL_ADD, new_fd,
				  &ev) < 0)
			ipacc_log(LOG_WARN, "accept: epoll add failed fd=%d", new_fd);

		ipacc_log(LOG_DEBUG,
			  "proxy_connect: immediate success fd=%d dst=%08x:%d",
			  new_fd, sess->orig_dst_ip,
			  ntohs(sess->orig_dst_port));
		return 0;
	}

	if (ret == -LKL_EINPROGRESS) {
		/* Async connect in progress */
		sess->state = SESS_CONNECTING;

		memset(&ev, 0, sizeof(ev));
		ev.events = LKL_EPOLLOUT;
		ev.data = (__lkl__u64)new_fd;
		if (lkl_sys_epoll_ctl(ctx->epoll_fd, LKL_EPOLL_CTL_ADD, new_fd,
				  &ev) < 0)
			ipacc_log(LOG_WARN, "accept: epoll add failed fd=%d", new_fd);

		ipacc_log(LOG_DEBUG,
			  "proxy_connect: in-progress fd=%d dst=%08x:%d",
			  new_fd, sess->orig_dst_ip,
			  ntohs(sess->orig_dst_port));
		return 0;
	}

	/* Connect failed */
	ipacc_log(LOG_WARN,
		  "proxy_connect: connect to %08x:%d failed: %s",
		  sess->orig_dst_ip, ntohs(sess->orig_dst_port),
		  lkl_strerror(ret));
	lkl_sys_close(new_fd);
	if (sess->role == ACCEPT_ON_LAN)
		sess->wan_fd = -1;
	else
		sess->lan_fd = -1;
	return (int)ret;
}

/*
 * proxy_relay - Relay data from from_fd to to_fd.
 *
 * Reads available data from from_fd and writes to to_fd.
 * Uses the session buffer as a large FIFO to smooth the rate mismatch
 * between fast LAN reads and WAN BBR-paced writes: on write EAGAIN,
 * data is appended to the session buffer and reading continues as long
 * as the buffer has spare capacity.  Backpressure (pause EPOLLIN) is
 * applied only when the buffer reaches the high-water mark (~87.5%),
 * so the buffer acts as a BDP-adaptive smoothing layer.
 *
 * dir: DIR_LAN2WAN or DIR_WAN2LAN (buffer index)
 */
static int proxy_relay(struct ipacc_ctx *ctx, struct ipacc_session *sess,
		       int from_fd, int to_fd, int dir)
{
	uint8_t buf[RELAY_BUF_SIZE];
	long nread, nwritten;
	int buf_dir = dir;  /* buffer index matches direction */
	int high_water;

	/* High-water threshold: once the session buffer reaches this
	 * level, stop reading from the source to apply backpressure.
	 */
	high_water = sess->buf[buf_dir].cap * 7 / 8;

	/* Try to drain any buffered data first */
	if (sess->buf[buf_dir].len > 0)
		proxy_drain_buffer(ctx, sess, to_fd, buf_dir);

	/* If buffer is near full, apply backpressure: pause EPOLLIN on
	 * the source fd to prevent an EPOLLIN hot loop, and wait for
	 * EPOLLOUT to drain the buffer below high-water.
	 */
	if (sess->buf[buf_dir].offset + sess->buf[buf_dir].len >= high_water) {
		if (sess->buf[buf_dir].len > 0) {
			int other = (buf_dir == DIR_LAN2WAN) ?
				DIR_WAN2LAN : DIR_LAN2WAN;

			session_epoll_mod(ctx, sess, from_fd, 0);
			session_epoll_mod(ctx, sess, to_fd,
					  LKL_EPOLLIN | LKL_EPOLLOUT);

			ipacc_log(LOG_INFO,
				  "bp: dir=%d buf=(%d+%d/%d) other=(%d+%d/%d) fd%d->0 fd%d->IO",
				  buf_dir,
				  sess->buf[buf_dir].offset,
				  sess->buf[buf_dir].len,
				  sess->buf[buf_dir].cap,
				  sess->buf[other].offset,
				  sess->buf[other].len,
				  sess->buf[other].cap,
				  from_fd, to_fd);
		}
		return 0;
	}

	/* Limit read to available session-buffer space so that a full
	 * EAGAIN on the write side never overflows the buffer.
	 */
	{
		int read_max = (int)sizeof(buf);
		int buf_avail = sess->buf[buf_dir].cap - sess->buf[buf_dir].offset - sess->buf[buf_dir].len;

		if (read_max > buf_avail)
			read_max = buf_avail;
		if (read_max <= 0)
			return 0;
		nread = lkl_sys_read(from_fd, (char *)buf, read_max);
	}

	if (nread > 0) {
		nwritten = lkl_sys_write(to_fd, (const char *)buf, nread);

		if (nwritten == nread) {
			/* Fully written: update statistics */
			if (dir == DIR_LAN2WAN) {
				sess->bytes_lan2wan += nread;
				sess->pkts_lan2wan++;
			} else {
				sess->bytes_wan2lan += nread;
				sess->pkts_wan2lan++;
			}
			ipacc_log(LOG_DEBUG,
				  "relay: fd%d->fd%d n=%ld dir=%d",
				  from_fd, to_fd, nread, dir);
			sess->last_activity = ipacc_time_ms();
			return 0;
		}

		if (nwritten > 0) {
			/* Partial write: count written bytes, buffer remainder */
			int rem_len = (int)(nread - nwritten);

			if (dir == DIR_LAN2WAN) {
				sess->bytes_lan2wan += nwritten;
				sess->pkts_lan2wan++;
			} else {
				sess->bytes_wan2lan += nwritten;
				sess->pkts_wan2lan++;
			}

			if (rem_len > 0) {
				if (session_buffer_append(sess, buf_dir,
							  buf + nwritten,
							  rem_len) < 0) {
						ipacc_log(LOG_ERR,
							  "BUG: proxy_relay buffer overflow dir=%d rem_len=%d cap=%d avail=%d -- dropping data",
							  dir, rem_len,
							  sess->buf[buf_dir].cap,
							  sess->buf[buf_dir].cap - sess->buf[buf_dir].offset - sess->buf[buf_dir].len);
						/* Non-fatal: read_max is clamped to
						 * buf_avail, so this should never happen.
						 * If it does, TCP retransmission recovers.
						 */
				}
				session_epoll_mod(ctx, sess, to_fd,
						  LKL_EPOLLIN | LKL_EPOLLOUT);
			}
			sess->last_activity = ipacc_time_ms();
			return 0;
		}

		/* nwritten <= 0 */
		if (nwritten == -LKL_EAGAIN || nwritten == -LKL_EWOULDBLOCK) {
			/* Write blocked: buffer all data and enable EPOLLOUT */
			if (session_buffer_append(sess, buf_dir, buf,
						  (int)nread) < 0) {
					ipacc_log(LOG_ERR,
						  "BUG: proxy_relay buffer overflow dir=%d nread=%ld cap=%d avail=%d -- dropping data",
						  dir, nread,
						  sess->buf[buf_dir].cap,
						  sess->buf[buf_dir].cap - sess->buf[buf_dir].offset - sess->buf[buf_dir].len);
					/* Non-fatal: read_max is clamped to
					 * buf_avail, so this should never happen.
					 * If it does, TCP retransmission recovers.
					 */
			}
			session_epoll_mod(ctx, sess, to_fd,
					  LKL_EPOLLIN | LKL_EPOLLOUT);
			sess->last_activity = ipacc_time_ms();
			return 0;
		}

		/* Write error */
		ipacc_log(LOG_WARN, "proxy_relay: write error fd=%d: %s",
			  to_fd, lkl_strerror(nwritten));
		return -1;
	}

	if (nread == 0) {
		int other_dir = (dir == DIR_LAN2WAN) ? DIR_WAN2LAN : DIR_LAN2WAN;
		uint32_t from_events = 0;

		ipacc_log(LOG_DEBUG,
			  "proxy_relay: EOF from fd=%d, shutting down to_fd=%d",
			  from_fd, to_fd);

		(void)lkl_sys_shutdown(to_fd, SHUT_WR);

		/* If the other direction's buffer still has data,
		 * from_fd may be the write target for its drain.
		 * Keep EPOLLOUT so the drain can complete; otherwise
		 * the peer fd stays stuck with EPOLLIN disabled
		 * (by backpressure) and never detects the reverse FIN.
		 */
		if (sess->buf[other_dir].len > 0)
			from_events |= LKL_EPOLLOUT;

		session_epoll_mod(ctx, sess, from_fd, from_events);

		/* Re-enable EPOLLIN on to_fd — backpressure in the
		 * other direction may have disabled it, and we need
		 * to detect the peer's FIN to complete the close.
		 */
		session_epoll_mod(ctx, sess, to_fd, LKL_EPOLLIN);

		/* Transition state */
		if (sess->state == SESS_ESTABLISHED)
			sess->state = SESS_HALF_CLOSE;
		else if (sess->state == SESS_HALF_CLOSE)
			sess->state = SESS_CLOSED;

		sess->last_activity = ipacc_time_ms();

		/* If both sides closed, clean up and signal caller
		 * that the session was freed so it does not access
		 * the dangling pointer.
		 */
		if (sess->state == SESS_CLOSED) {
			proxy_close_session(ctx, sess);
			return 1; /* session freed */
		}

		return 0;
	}

	if (nread == -LKL_EAGAIN || nread == -LKL_EWOULDBLOCK)
		return 0;  /* Spurious wakeup */

	/* Read error */
	ipacc_log(LOG_WARN, "proxy_relay: read error fd=%d: %s",
		  from_fd, lkl_strerror(nread));
	return -1;
}

/*
 * proxy_drain_buffer - Drain buffered data to to_fd.
 *
 * Writes pending data from the session buffer to the given fd.
 * If fully drained, removes EPOLLOUT from the fd's epoll mask.
 * Returns 0 on success, negative on error.
 *
 * buf_dir: index into sess->buf[] (DIR_LAN2WAN or DIR_WAN2LAN)
 */
static int proxy_drain_buffer(struct ipacc_ctx *ctx,
			      struct ipacc_session *sess,
			      int to_fd, int buf_dir)
{
	int ret;

	ret = session_buffer_drain(sess, buf_dir, to_fd);

	if (ret > 0) {
		/* Some data was written. Check if buffer is now empty. */
		if (sess->buf[buf_dir].len == 0) {
			/* Fully drained: remove EPOLLOUT */
			session_epoll_mod(ctx, sess, to_fd, LKL_EPOLLIN);
		}
		/* else: partial drain, keep EPOLLOUT */
		sess->last_activity = ipacc_time_ms();
		return 0;
	}

	if (ret == 0) {
		/* Buffer was already empty, remove EPOLLOUT */
		session_epoll_mod(ctx, sess, to_fd, LKL_EPOLLIN);
		sess->last_activity = ipacc_time_ms();
		return 0;
	}

	/* ret < 0: error */
	if (ret == -LKL_EAGAIN || ret == -LKL_EWOULDBLOCK) {
		/* Write blocked: leave epoll unchanged so that
		 * EPOLLOUT fires again when the fd becomes writable.
		 * Level-triggered EPOLLOUT does not fire on a
		 * non-writable fd, so there is no hot-loop risk.
		 * Removing EPOLLOUT here deadlocks when the source
		 * fd's EPOLLIN was also removed by backpressure.
		 */
		return 0;
	}

	/* Hard write error */
	ipacc_log(LOG_WARN, "proxy_drain_buffer: write error fd=%d: %s",
		  to_fd, lkl_strerror(ret));
	return -1;
}

/*
 * proxy_handle_session_event - Process epoll events on session file descriptors.
 *
 * Handles the event per the session state:
 *   CONNECTING + EPOLLOUT:  check LKL_SO_ERROR, promote to ESTABLISHED
 *   ESTABLISHED/HALF_CLOSE + EPOLLIN:  relay data to peer fd
 *   ESTABLISHED/HALF_CLOSE + EPOLLOUT: drain buffered data
 *   EPOLLERR/EPOLLHUP: close session
 */
static int proxy_handle_session_event(struct ipacc_ctx *ctx,
				      struct ipacc_session *sess,
				      uint32_t events, int fd)
{
	/* Determine which fd triggered and find peer fd + direction.
	 * dir:   buffer index for session_buffer_append / stats accounting
	 * buf_dir: buffer index to drain when this fd becomes writable
	 *   (i.e. data destined *for* this fd, which arrived from peer)
	 */
	int from_fd, to_fd, dir, buf_dir;
	int ret;

	if (fd == sess->lan_fd) {
		from_fd = sess->lan_fd;
		to_fd = sess->wan_fd;
		dir = DIR_LAN2WAN;     /* relay reading from LAN, writing to WAN */
		buf_dir = DIR_WAN2LAN; /* EPOLLOUT on LAN: drain data from WAN */
	} else if (fd == sess->wan_fd) {
		from_fd = sess->wan_fd;
		to_fd = sess->lan_fd;
		dir = DIR_WAN2LAN;     /* relay reading from WAN, writing to LAN */
		buf_dir = DIR_LAN2WAN; /* EPOLLOUT on WAN: drain data from LAN */
	} else {
		/* Stale fd - shouldn't happen if lookup was correct */
		ipacc_log(LOG_WARN, "unknown fd=%d in session event", fd);
		proxy_close_session(ctx, sess);
		return -1;
	}

	/* Error / hangup: close session regardless of state */
	if (events & (LKL_EPOLLERR | LKL_EPOLLHUP)) {
		ipacc_log(LOG_DEBUG,
			  "session event ERR/HUP fd=%d state=%d", fd,
			  sess->state);
		proxy_close_session(ctx, sess);
		return 0;
	}

	/* CONNECTING: wait for EPOLLOUT to confirm connection */
	if (sess->state == SESS_CONNECTING && (events & LKL_EPOLLOUT)) {
		int so_err = 0;
		int optlen = sizeof(so_err);

		ret = lkl_sys_getsockopt(fd, LKL_SOL_SOCKET, LKL_SO_ERROR,
					 (char *)&so_err, &optlen);
		if (ret < 0 || so_err != 0) {
			ipacc_log(LOG_WARN,
				  "connect failed fd=%d: err=%d ret=%d",
				  fd, so_err, ret);
			ctx->stats.sessions_failed++;
			proxy_close_session(ctx, sess);
			return 0;
		}

		/* Connect succeeded: transition to ESTABLISHED */
		sess->state = SESS_ESTABLISHED;

		/* Switch epoll to wait for read events */
		session_epoll_mod(ctx, sess, fd, LKL_EPOLLIN);

		/* Re-enable EPOLLIN on the accepted fd (may have been
		 * disabled above when data arrived during CONNECTING). */
		if (to_fd >= 0)
			session_epoll_mod(ctx, sess, to_fd, LKL_EPOLLIN);

		ipacc_log(LOG_DEBUG,
			  "connect complete fd=%d, session established", fd);

		/* If the peer fd is also connected (both sides up), we're
		 * fully established. Otherwise return and wait for peer events.
		 */
		if (to_fd < 0) {
			/* Peer not connected yet (e.g., gw2 where LAN connect
			 * may still be in progress). Just return.
			 */
			return 0;
		}
		return 0;
	}

	/* CONNECTING + EPOLLIN: data arrived on the accepted fd before
	 * the peer connect completed.  Disable EPOLLIN temporarily to
	 * break the level-triggered hot loop; data stays in the socket
	 * buffer.  EPOLLIN is re-enabled when connect completes below.
	 */
	if (sess->state == SESS_CONNECTING && (events & LKL_EPOLLIN)) {
		session_epoll_mod(ctx, sess, fd, 0);
		return 0;
	}

	/* ESTABLISHED / HALF_CLOSE: relay data */
	if (sess->state == SESS_ESTABLISHED ||
	    sess->state == SESS_HALF_CLOSE) {

		/* EPOLLIN: read from from_fd, write to to_fd */
		if (events & LKL_EPOLLIN) {
			if (to_fd < 0) {
				/* Peer fd not connected yet, ignore */
				return 0;
			}
			ret = proxy_relay(ctx, sess, from_fd, to_fd, dir);
			if (ret > 0) {
				/* proxy_relay freed the session
				 * (state → CLOSED).  Do not
				 * access sess below.
				 */
				return 0;
			}
			if (ret < 0) {
				proxy_close_session(ctx, sess);
				return ret;
			}
		}

		/* EPOLLOUT: drain buffered data going to this fd */
		if (events & LKL_EPOLLOUT) {
			/* buf_dir was set above based on which fd:
			 *   lan_fd: DIR_WAN2LAN (data from WAN destined for LAN)
			 *   wan_fd: DIR_LAN2WAN (data from LAN destined for WAN)
			 */
			ret = proxy_drain_buffer(ctx, sess, fd, buf_dir);
			if (ret < 0) {
				proxy_close_session(ctx, sess);
				return ret;
			}
			/* If buffer fully drained, re-enable EPOLLIN on
			 * peer fd (may have been removed by proxy_relay
			 * to break an EPOLLIN hot loop). */
			if (sess->buf[buf_dir].len == 0 && to_fd >= 0) {
				int other_dir = (buf_dir == DIR_LAN2WAN) ? DIR_WAN2LAN : DIR_LAN2WAN;
				session_epoll_mod(ctx, sess, to_fd, LKL_EPOLLIN);
				if (sess->buf[other_dir].len > 0)
					ipacc_log(LOG_WARN,
						  "drain: dir=%d done, other dir=%d has %d bytes (DEADLOCK?)",
						  buf_dir, other_dir, sess->buf[other_dir].len);
			}
		}

		/* After draining, if state transitioned to CLOSED,
		 * the session has been freed. Nothing more to do.
		 */
	}

	return 0;
}

/*
 * proxy_close_session - Clean up and free a session.
 *
 * Removes both fds from epoll, shuts them down, and frees the session.
 * The session is removed from the registry (hash, list) and all buffers
 * are released.
 */
static void proxy_close_session(struct ipacc_ctx *ctx,
				struct ipacc_session *sess)
{
	ipacc_log(LOG_DEBUG,
		  "closing session: src=%08x:%d dst=%08x:%d state=%d",
		  sess->orig_src_ip, ntohs(sess->orig_src_port),
		  sess->orig_dst_ip, ntohs(sess->orig_dst_port),
		  sess->state);

	/* Remove from epoll (ignore errors if already removed) */
	if (sess->lan_fd >= 0) {
		lkl_sys_epoll_ctl(ctx->epoll_fd, LKL_EPOLL_CTL_DEL,
				  sess->lan_fd, NULL);
		lkl_sys_shutdown(sess->lan_fd, SHUT_RDWR);
		lkl_sys_close(sess->lan_fd);
		sess->lan_fd = -1;
	}

	if (sess->wan_fd >= 0) {
		lkl_sys_epoll_ctl(ctx->epoll_fd, LKL_EPOLL_CTL_DEL,
				  sess->wan_fd, NULL);
		lkl_sys_shutdown(sess->wan_fd, SHUT_RDWR);
		lkl_sys_close(sess->wan_fd);
		sess->wan_fd = -1;
	}

	/* Aggregate per-session byte counters to global stats before freeing */
	ctx->stats.bytes_tcp_lan2wan += sess->bytes_lan2wan;
	ctx->stats.bytes_tcp_wan2lan += sess->bytes_wan2lan;

	/* session_free handles: hash removal, list removal, fd close,
	 * buffer free, struct free (all with proper locking).
	 */
	session_free(&ctx->sessions, sess);
}

/*
 * lkl_proxy_poll - Main event loop iteration.
 *
 * 1. epoll_wait with 100ms timeout
 * 2. For each event: listen_fd -> proxy_accept, session fd -> proxy_handle_session_event
 * 3. Run session_timeout_scan for connect and keepalive timeouts
 * 4. Run syn_pending_timeout for expired entries
 *
 * Returns number of events processed, or negative on error.
 */
int lkl_proxy_poll(struct ipacc_ctx *ctx)
{
	struct lkl_epoll_event events[MAX_EPOLL_EVENTS];
	int nfds, i;
	int processed = 0;

	nfds = lkl_sys_epoll_wait(ctx->epoll_fd, events, MAX_EPOLL_EVENTS,
				  POLL_TIMEOUT_MS);
	if (nfds < 0) {
		if (nfds == -LKL_EINTR)
			return 0;  /* Signal interrupt, normal */
		ipacc_log(LOG_ERR, "epoll_wait failed: %s",
			  lkl_strerror(nfds));
		return nfds;
	}

	if (nfds > 0)
		ipacc_log(LOG_DEBUG, "epoll_wait: %d events", nfds);

	for (i = 0; i < nfds; i++) {
		int fd = (int)events[i].data;
		uint32_t revents = events[i].events;

		ipacc_log(LOG_DEBUG, "epoll event: fd=%d events=0x%x lan_listen=%d wan_listen=%d",
			  fd, revents, ctx->lan_listen_fd, ctx->wan_listen_fd);

		/* Listen socket event: accept new connection */
		if (fd == ctx->lan_listen_fd || fd == ctx->wan_listen_fd) {
			ipacc_log(LOG_DEBUG, "proxy_accept: fd=%d (role=%s)",
				  fd, fd == ctx->lan_listen_fd ? "LAN" : "WAN");
			(void)proxy_accept(ctx, fd);
			processed++;
			continue;
		}

		/* Session fd event: handle per state machine */
		struct ipacc_session *sess;

		sess = session_lookup_by_fd(&ctx->sessions, fd);
		if (!sess) {
			/* Stale event: fd already closed / session freed.
			 * Remove from epoll and close fd to be safe.
			 */
			lkl_sys_epoll_ctl(ctx->epoll_fd, LKL_EPOLL_CTL_DEL,
					  fd, NULL);
			lkl_sys_close(fd);
			continue;
		}

		(void)proxy_handle_session_event(ctx, sess, revents, fd);
		processed++;
	}

	/* Timeout scans */
	{
		uint64_t now = ipacc_time_ms();

		session_timeout_scan(ctx, ctx->cfg.tcp.connect_timeout_ms,
				     ctx->cfg.tcp.half_close_timeout_ms);
		syn_pending_timeout(&ctx->syn_pending, now);
	}

	return processed;
}

/*
 * lkl_proxy_shutdown - Graceful shutdown of the proxy engine.
 *
 * 1. Close listen sockets (remove from epoll, close)
 * 2. Collect all sessions under lock, release lock, close each session
 * 3. Close epoll fd
 *
 * NOTE: ipmac_table_destroy, session_registry_destroy, and
 * syn_pending_destroy are called from ipacc_shutdown() AFTER
 * lkl_sys_halt(), because adapter_tx / adapter_rx may access
 * these tables while LKL is still alive.
 */
void lkl_proxy_shutdown(struct ipacc_ctx *ctx)
{
	struct session_registry *reg = &ctx->sessions;
	struct ipacc_session *sess, *tmp;
	struct list_head dead_list;

	ipacc_log(LOG_INFO, "shutting down proxy...");

	/* Close listen sockets */
	if (ctx->lan_listen_fd >= 0) {
		lkl_sys_epoll_ctl(ctx->epoll_fd, LKL_EPOLL_CTL_DEL,
				  ctx->lan_listen_fd, NULL);
		lkl_sys_close(ctx->lan_listen_fd);
		ctx->lan_listen_fd = -1;
	}
	if (ctx->wan_listen_fd >= 0) {
		lkl_sys_epoll_ctl(ctx->epoll_fd, LKL_EPOLL_CTL_DEL,
				  ctx->wan_listen_fd, NULL);
		lkl_sys_close(ctx->wan_listen_fd);
		ctx->wan_listen_fd = -1;
	}

	/* Collect all remaining sessions under lock */
	INIT_LIST_HEAD(&dead_list);

	lkl_mutex_lock(reg->lock);
	list_for_each_entry_safe(sess, tmp, &reg->sessions, list) {
		/* Remove from hash */
		if (!hlist_unhashed(&sess->hnode))
			hlist_del(&sess->hnode);
		list_del(&sess->list);
		list_add_tail(&sess->list, &dead_list);
		reg->count--;
	}
	lkl_mutex_unlock(reg->lock);

	/* Close all sessions outside the lock */
	list_for_each_entry_safe(sess, tmp, &dead_list, list) {
		list_del(&sess->list);

		/* Remove from epoll if still registered */
		if (sess->lan_fd >= 0) {
			lkl_sys_epoll_ctl(ctx->epoll_fd, LKL_EPOLL_CTL_DEL,
					  sess->lan_fd, NULL);
			lkl_sys_shutdown(sess->lan_fd, SHUT_RDWR);
			lkl_sys_close(sess->lan_fd);
		}
		if (sess->wan_fd >= 0) {
			lkl_sys_epoll_ctl(ctx->epoll_fd, LKL_EPOLL_CTL_DEL,
					  sess->wan_fd, NULL);
			lkl_sys_shutdown(sess->wan_fd, SHUT_RDWR);
			lkl_sys_close(sess->wan_fd);
		}

		/* Free buffers */
		free(sess->buf[DIR_LAN2WAN].data);
		free(sess->buf[DIR_WAN2LAN].data);

		free(sess);
	}

	/* Close epoll */
	if (ctx->epoll_fd >= 0) {
		lkl_sys_close(ctx->epoll_fd);
		ctx->epoll_fd = -1;
	}

	/*
	 * NOTE: ipmac_table_destroy, session_registry_destroy, and
	 * syn_pending_destroy are now called from ipacc_shutdown()
	 * AFTER lkl_sys_halt(), because adapter_tx / adapter_rx
	 * may access these tables while LKL is still alive.
	 */

	ipacc_log(LOG_INFO, "proxy shutdown complete");
}
