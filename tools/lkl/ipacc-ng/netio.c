#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <arpa/inet.h>
#include <net/if.h>

#include <lkl.h>
#include <lkl_host.h>
#include "netio.h"
#include "main.h"
#include "classify.h"
#include "session.h"
#include "ipmac.h"
/* pacing.h removed -- qdisc handles rate control in-kernel */
#include "log.h"

/* Backend ops - defined in netio_netmap.c and netio_rawsock.c */
#ifdef LKL_HOST_CONFIG_NETMAP
extern struct ipacc_netio_ops netmap_ops;
#endif
extern struct ipacc_netio_ops rawsock_ops;
#ifdef LKL_HOST_CONFIG_IPACC_TEST_MODE
extern struct ipacc_netio_ops fd_ops;
#endif

struct ipacc_netio_adapter {
	struct ipacc_netio	*nio;
	struct ipacc_ctx	*ctx;
	int			 role;
	/*
	 * Set by adapter_tx when the backend reports would-block; tells
	 * adapter_poll to ask the backend for TX writability.  Cleared by
	 * adapter_poll when LKL_DEV_NET_POLL_TX is reported.  No locking
	 * needed: if poll clears it, virtio retries the TX which re-sets
	 * the flag on a renewed would-block (same protocol as the stock
	 * LKL virtio_net_fd backend).
	 */
	int			 poll_tx;
	struct lkl_netdev	 nd;
	uint8_t			 flat_buf[IPACC_MAX_FRAME]
				 __attribute__((aligned(4)));
	uint8_t			 vlan_frame[IPACC_MAX_FRAME + 4]
				 __attribute__((aligned(4)));
};

/*
 * iov_to_flat: combine scattered iov entries into caller-supplied buffer.
 * Returns pointer to buf and sets *frame_len.
 */
static uint8_t *iov_to_flat(struct iovec *iov, int cnt, int *frame_len,
			    uint8_t *buf, int buf_cap)
{
	int total = 0;
	int i;

	for (i = 0; i < cnt && total < buf_cap; i++) {
		int copy;

		if (iov[i].iov_len == 0)
			continue;

		copy = iov[i].iov_len;
		if (total + copy > buf_cap)
			copy = buf_cap - total;
		memcpy(buf + total, iov[i].iov_base, copy);
		total += copy;
	}

	*frame_len = total;
	return buf;
}

/*
 * adapter_tx_done - translate a netio TX result into virtio semantics.
 *
 * rc > 0:  frame sent, report the request as completed.
 * rc == 0: backend would block (socket sndbuf or TX ring full).
 *          Return -1 so virtio keeps the request queued, arm poll_tx
 *          and wake the poll thread so it starts watching writability
 *          and reports LKL_DEV_NET_POLL_TX for the retry.  Without
 *          this the TX queue freezes forever (arm32 iperf3 stall).
 * rc < 0:  hard TX error.  Drop the frame but report success to
 *          virtio: retrying a hard error would wedge the whole TX
 *          queue, while a drop is recovered by TCP retransmission.
 */
static int adapter_tx_done(struct ipacc_netio_adapter *adp, int rc)
{
	if (rc > 0)
		return 0;

	if (rc == 0) {
		adp->poll_tx = 1;
		ipacc_netio_tx_wake(adp->nio);
		adp->ctx->stats.tx_wouldblock++;
		return -1;
	}

	adp->ctx->stats.tx_hard_drops++;
	return 0;
}

/*
 * adapter_tx: LKL -> physical NIC
 *
 * Classify the frame, copy session MAC/VLAN data while the registry lock
 * is held (avoiding TOCTOU with session_timeout_scan), rewrite the Ethernet
 * header, then send via pacing (WAN) or direct TX (LAN).
 */
static int adapter_tx(struct lkl_netdev *nd, struct iovec *iov, int cnt)
{
	struct ipacc_netio_adapter *adp;
	struct pkt_info info;
	uint8_t smac[6], dmac[6];
	int has_vlan;
	uint16_t vlan_tpid, vlan_tci;
	uint8_t *frame;
	int frame_len;

	adp = container_of(nd, struct ipacc_netio_adapter, nd);

	/*
	 * Drop packets when shutting down — LKL is being halted and
	 * ipmac / pacing / netio may already be torn down.
	 */
	if (adp->ctx->sig.shutting_down)
		return 0;

	frame = iov_to_flat(iov, cnt, &frame_len,
			    adp->flat_buf, sizeof(adp->flat_buf));
	if (frame_len < 14)
		return 0;

	/* Classify for five-tuple lookup */
	classify_packet(frame, frame_len, &info);

	if (info.pkt_type != PKT_TCP || adp->ctx->cfg.forward_only) {
		if (adp->role == NETIO_ROLE_WAN) {
			int rc = ipacc_netio_tx(adp->ctx->wan_netio,
				 frame, frame_len);
			return adapter_tx_done(adp, rc);
		} else {
			int rc = ipacc_netio_tx(adp->ctx->lan_netio,
					 frame, frame_len);
			return adapter_tx_done(adp, rc);
		}
	}

	{
		uint32_t _sip = ntohl(info.tuple.src_ip);
		uint32_t _dip = ntohl(info.tuple.dst_ip);

		if (!ipmac_lookup(&adp->ctx->ipmac, info.tuple.src_ip,
				  smac, &has_vlan, &vlan_tpid, &vlan_tci)) {
			ipacc_log(LOG_WARN,
				  "tx ipmac miss src role=%s syn=%d "
				  "%u.%u.%u.%u:%u -> %u.%u.%u.%u:%u",
				  adp->role == NETIO_ROLE_LAN ? "LAN" : "WAN",
				  info.is_syn,
				  (_sip >> 24) & 0xff, (_sip >> 16) & 0xff,
				  (_sip >> 8) & 0xff, _sip & 0xff,
				  ntohs(info.tuple.src_port),
				  (_dip >> 24) & 0xff, (_dip >> 16) & 0xff,
				  (_dip >> 8) & 0xff, _dip & 0xff,
				  ntohs(info.tuple.dst_port));
			return 0;
		}
		if (!ipmac_lookup(&adp->ctx->ipmac, info.tuple.dst_ip,
				  dmac, &has_vlan, &vlan_tpid, &vlan_tci)) {
			ipacc_log(LOG_WARN,
				  "tx ipmac miss dst role=%s syn=%d "
				  "%u.%u.%u.%u:%u -> %u.%u.%u.%u:%u",
				  adp->role == NETIO_ROLE_LAN ? "LAN" : "WAN",
				  info.is_syn,
				  (_sip >> 24) & 0xff, (_sip >> 16) & 0xff,
				  (_sip >> 8) & 0xff, _sip & 0xff,
				  ntohs(info.tuple.src_port),
				  (_dip >> 24) & 0xff, (_dip >> 16) & 0xff,
				  (_dip >> 8) & 0xff, _dip & 0xff,
				  ntohs(info.tuple.dst_port));
			return 0;
		}
	}
	if (has_vlan) {
		/* Reconstruct 18-byte VLAN-tagged Ethernet header */
		memcpy(adp->vlan_frame, dmac, 6);
		memcpy(adp->vlan_frame + 6, smac, 6);
		*(uint16_t *)(adp->vlan_frame + 12) = htons(vlan_tpid);
		*(uint16_t *)(adp->vlan_frame + 14) = htons(vlan_tci);
		/* Copy payload (skip original 14-byte header) */
		memcpy(adp->vlan_frame + 18, frame + 14, frame_len - 14);

		frame = adp->vlan_frame;
		frame_len += 4;
	} else {
		/* Overwrite 14-byte Ethernet header in place */
		memcpy(frame, dmac, 6);
		memcpy(frame + 6, smac, 6);
	}

	/* Send: WAN side goes through kernel qdisc; LAN side direct TX */
	if (adp->role == NETIO_ROLE_WAN) {
		int rc = ipacc_netio_tx(adp->ctx->wan_netio,
					 frame, frame_len);
		return adapter_tx_done(adp, rc);
	} else {
		int rc = ipacc_netio_tx(adp->ctx->lan_netio, frame, frame_len);
		return adapter_tx_done(adp, rc);
	}
}

/*
 * adapter_rx: physical NIC -> LKL
 *
 * Receive a frame from the physical interface, classify it, and decide its
 * fate:
 *   - TCP frames: inject into LKL (and store MAC on SYN)
 *   - Non-TCP frames: forward directly without entering LKL
 */
static int adapter_rx(struct lkl_netdev *nd, struct iovec *iov, int cnt)
{
	struct ipacc_netio_adapter *adp;
	void *pkt;
	int pkt_len;
	int n;
	struct pkt_info info;
	int ptype;

	adp = container_of(nd, struct ipacc_netio_adapter, nd);

	/*
	 * Drop packets when shutting down — LKL is being halted and
	 * injecting frames into its iov would access freed memory.
	 */
	if (adp->ctx->sig.shutting_down)
		return -1;

	n = adp->nio->ops->rx(adp->nio, &pkt, &pkt_len, 1);
	if (n <= 0)
		return -1;

	ptype = classify_packet(pkt, pkt_len, &info);

	ipacc_log(LOG_TRACE, "rx pkt: ptype=%d len=%d role=%s",
		  ptype, pkt_len,
		  adp->role == NETIO_ROLE_LAN ? "LAN" : "WAN");

#ifdef LKL_HOST_CONFIG_IPACC_TEST_MODE
	if (!adp->ctx->cfg.forward_only && ptype == PKT_TCP) {
#else
	if (ptype == PKT_TCP) {
#endif
		uint32_t _s = ntohl(info.tuple.src_ip);
		uint32_t _d = ntohl(info.tuple.dst_ip);
		ipacc_log(LOG_TRACE, "rx TCP: %u.%u.%u.%u:%u -> %u.%u.%u.%u:%u syn=%d len=%d role=%s",
			  (_s >> 24) & 0xff, (_s >> 16) & 0xff, (_s >> 8) & 0xff, _s & 0xff,
			  ntohs(info.tuple.src_port),
			  (_d >> 24) & 0xff, (_d >> 16) & 0xff, (_d >> 8) & 0xff, _d & 0xff,
			  ntohs(info.tuple.dst_port),
			  info.is_syn, pkt_len,
			  adp->role == NETIO_ROLE_LAN ? "LAN" : "WAN");
		/* Copy TCP frame into LKL's iov */
		if (cnt >= 1 && pkt_len <= (int)iov[0].iov_len) {
			memcpy(iov[0].iov_base, pkt, pkt_len);
			iov[0].iov_len = pkt_len;

			/*
			 * Store original MAC addresses on SYN so the
			 * session can rewrite them in adapter_tx later.
			 */
			if (info.is_syn) {
				int ret;

				/* Update IP->MAC mapping for TX path */
				ipmac_update(&adp->ctx->ipmac,
					     info.tuple.src_ip, info.smac,
					     info.tuple.dst_ip, info.dmac,
					     info.has_vlan, info.vlan_tpid,
					     info.vlan_tci);

				/* Store 5-tuple in pending for proxy_accept dst recovery */
				ret = syn_pending_store(&adp->ctx->syn_pending,
							&info.tuple);
				if (ret < 0) {
					uint32_t _sip = ntohl(info.tuple.src_ip);
					uint32_t _dip = ntohl(info.tuple.dst_ip);
					ipacc_log(LOG_WARN, "rx TCP SYN: "
						  "syn_pending_store failed ret=%d "
						  "%u.%u.%u.%u:%u -> "
						  "%u.%u.%u.%u:%u",
						  ret,
						  (_sip >> 24) & 0xff,
						  (_sip >> 16) & 0xff,
						  (_sip >> 8) & 0xff, _sip & 0xff,
						  ntohs(info.tuple.src_port),
						  (_dip >> 24) & 0xff,
						  (_dip >> 16) & 0xff,
						  (_dip >> 8) & 0xff, _dip & 0xff,
						  ntohs(info.tuple.dst_port));
					adp->ctx->stats.syn_pending_overflow++;
					return 0;  /* Drop SYN - no room */
				}
			}
			return pkt_len;
		}
		return 0;
	}

	/* Non-TCP:
	 *   LAN->WAN: send via AF_PACKET raw socket -> LKL dev_queue_xmit
	 *             -> HTB+FQ qdisc (paced & rate-limited)
	 *   WAN->LAN: direct TX (LAN side not paced) */
	if (adp->role == NETIO_ROLE_LAN) {
		/* Guard: raw socket may not be ready during startup */
		if (adp->ctx->wan_raw_sock < 0)
			return 0;

		/* Forward through LKL kernel qdisc for pacing */
		int ret = lkl_sys_sendto(adp->ctx->wan_raw_sock, pkt,
					 pkt_len, 0, NULL, 0);
		if (ret >= 0)
			adp->ctx->stats.bytes_non_tcp_lan2wan += pkt_len;
		else
			adp->ctx->stats.non_tcp_tx_drops++;
	} else {
		/* WAN -> LAN: direct TX */
		int rc = ipacc_netio_tx(adp->ctx->lan_netio, pkt, pkt_len);
		if (rc >= 0)
			adp->ctx->stats.bytes_non_tcp_wan2lan += pkt_len;
		else
			adp->ctx->stats.non_tcp_tx_drops++;
	}

	return 0;  /* Non-TCP not injected into LKL */
}

static int adapter_poll(struct lkl_netdev *nd)
{
	struct ipacc_netio_adapter *adp;
	int ret;

	adp = container_of(nd, struct ipacc_netio_adapter, nd);

	if (adp->ctx->sig.shutting_down)
		return 0;

	ret = adp->nio->ops->poll(adp->nio, -1, adp->poll_tx);

	/*
	 * Clear poll_tx before virtio retries the stalled TX: a renewed
	 * would-block re-sets it (and wakes us again), so no lost wakeup.
	 */
	if (ret > 0 && (ret & LKL_DEV_NET_POLL_TX))
		adp->poll_tx = 0;

	return ret;
}

static void adapter_poll_hup(struct lkl_netdev *nd)
{
	struct ipacc_netio_adapter *adp;

	adp = container_of(nd, struct ipacc_netio_adapter, nd);

	if (adp->ctx->sig.shutting_down)
		return;

	adp->nio->ops->poll_hup(adp->nio);
}

static void adapter_free(struct lkl_netdev *nd)
{
	struct ipacc_netio_adapter *adp;

	adp = container_of(nd, struct ipacc_netio_adapter, nd);
	adp->nio->ops->free(adp->nio);
	free(adp);
}

static struct lkl_dev_net_ops adapter_ops = {
	.tx		= adapter_tx,
	.rx		= adapter_rx,
	.poll		= adapter_poll,
	.poll_hup	= adapter_poll_hup,
	.free		= adapter_free,
};

/*
 * ipacc_netdev_create: wrap an ipacc_netio in a LKL netdev adapter.
 *
 * Creates the adapter structure, registers it with LKL via lkl_netdev_add,
 * and records the resulting nd_id in ctx so the main loop knows which
 * netdevs to poll.
 */
struct lkl_netdev *ipacc_netdev_create(struct ipacc_ctx *ctx,
				       struct ipacc_netio *nio, int role)
{
	struct ipacc_netio_adapter *adp;
	struct lkl_netdev_args args;
	int nd_id;

	adp = calloc(1, sizeof(*adp));
	if (!adp)
		return NULL;

	adp->nio = nio;
	adp->ctx = ctx;
	adp->role = role;
	adp->nd.ops = &adapter_ops;

	/* Inherit MAC from physical interface */
	memcpy(adp->nd.mac, nio->mac, 6);

	memset(&args, 0, sizeof(args));
	args.mac = adp->nd.mac;
	args.offload = 0;

	nd_id = lkl_netdev_add(&adp->nd, &args);
	if (nd_id < 0) {
		ipacc_log(LOG_ERR, "lkl_netdev_add failed: %s",
			  lkl_strerror(nd_id));
		free(adp);
		return NULL;
	}

	if (role == NETIO_ROLE_LAN)
		ctx->lan_nd_id = nd_id;
	else
		ctx->wan_nd_id = nd_id;

	/* Set IFF_NOARP so the kernel skips neighbour resolution on this
	 * interface.  TX packets will be sent without ARP lookups, and the
	 * adapter_tx path handles MAC rewriting through the session table.
	 */
	{
		int sock = lkl_sys_socket(LKL_AF_INET, LKL_SOCK_DGRAM, 0);

		if (sock >= 0) {
			struct ifreq ifr;

			snprintf(ifr.ifr_name, IFNAMSIZ, "eth%d", nd_id);
			if (lkl_sys_ioctl(sock, LKL_SIOCGIFFLAGS, (long)&ifr) == 0) {
				ifr.ifr_flags |= IFF_NOARP;
				if (lkl_sys_ioctl(sock, LKL_SIOCSIFFLAGS, (long)&ifr) < 0)
					ipacc_log(LOG_WARN,
						  "SIOCSIFFLAGS IFF_NOARP failed for eth%d: %s",
						  nd_id, lkl_strerror(-errno));
			} else {
				ipacc_log(LOG_WARN,
					  "SIOCGIFFLAGS failed for eth%d: %s",
					  nd_id, lkl_strerror(-errno));
			}
			lkl_sys_close(sock);
		}
	}

	ipacc_log(LOG_INFO, "netdev created: %s nd_id=%d role=%s",
		  nio->ifname, nd_id,
		  role == NETIO_ROLE_LAN ? "LAN" : "WAN");

	return &adp->nd;
}

/*
 * ipacc_netio_create: factory for the physical I/O backend.
 *
 * mode 0 = netmap, mode 1 = raw socket (AF_PACKET).
 * If netmap open fails, automatically falls back to rawsock.
 * Always opens in promiscuous mode.
 */
struct ipacc_netio *ipacc_netio_create(const char *ifname, int mode)
{
	struct ipacc_netio *nio;

	nio = calloc(1, sizeof(*nio));
	if (!nio)
		return NULL;

	nio->ifname = strdup(ifname);
	if (!nio->ifname) {
		free(nio);
		return NULL;
	}
	nio->tx_lock = lkl_host_ops.mutex_alloc(1);
	if (!nio->tx_lock) {
		free((void *)nio->ifname);
		free(nio);
		return NULL;
	}
	nio->wake_pipe[0] = -1;
	nio->wake_pipe[1] = -1;

	/* Select backend */
#ifdef LKL_HOST_CONFIG_NETMAP
	if (mode == IO_MODE_NETMAP)
		nio->ops = &netmap_ops;
#ifdef LKL_HOST_CONFIG_IPACC_TEST_MODE
	else if (mode == IO_MODE_FD)
		nio->ops = &fd_ops;
#endif
	else
		nio->ops = &rawsock_ops;
#else
#ifdef LKL_HOST_CONFIG_IPACC_TEST_MODE
	if (mode == IO_MODE_FD)
		nio->ops = &fd_ops;
	else
#endif
		nio->ops = &rawsock_ops;
#endif

	/* Open the interface in promiscuous mode */
	if (nio->ops->open(nio, ifname, 1) < 0) {
#ifdef LKL_HOST_CONFIG_NETMAP
		/* If netmap fails, try rawsock fallback */
		if (mode == 0) {
			ipacc_log(LOG_WARN,
				  "netmap open failed, trying rawsock fallback for %s",
				  ifname);
			nio->ops = &rawsock_ops;
			if (nio->ops->open(nio, ifname, 1) < 0) {
				ipacc_log(LOG_ERR,
					  "rawsock fallback also failed for %s",
					  ifname);
				goto fail;
			}
		} else {
			goto fail;
		}
#else
		goto fail;
#endif
	}

	/* Self-wake pipe so TX context can interrupt a blocked poll
	 * (see ipacc_netio_tx_wake).  Non-blocking on both ends: a full
	 * pipe already holds a pending wake byte.
	 */
	if (pipe(nio->wake_pipe) == 0) {
		fcntl(nio->wake_pipe[0], F_SETFL, O_NONBLOCK);
		fcntl(nio->wake_pipe[1], F_SETFL, O_NONBLOCK);
		nio->wake_pipe_owner = 1;
	} else {
		ipacc_log(LOG_WARN, "netio: wake pipe failed for %s: %s",
			  ifname, strerror(errno));
		nio->wake_pipe[0] = -1;
		nio->wake_pipe[1] = -1;
	}

	ipacc_log(LOG_INFO, "netio_create: %s mode=%s fd=%d",
		  ifname,
#ifdef LKL_HOST_CONFIG_NETMAP
		  (nio->ops == &netmap_ops) ? "netmap" :
#ifdef LKL_HOST_CONFIG_IPACC_TEST_MODE
		  (nio->ops == &fd_ops) ? "fd" :
#endif
		  "rawsock",
#else
#ifdef LKL_HOST_CONFIG_IPACC_TEST_MODE
		  (nio->ops == &fd_ops) ? "fd" : "rawsock"
#else
		  "rawsock"
#endif
#endif
		  ,
		  nio->fd);

	return nio;

fail:
	lkl_host_ops.mutex_free(nio->tx_lock);
	free(nio);
	return NULL;
}

void ipacc_netio_destroy(struct ipacc_netio *nio)
{
	if (!nio)
		return;

	if (nio->ops && nio->ops->close)
		nio->ops->close(nio);

	if (nio->wake_pipe_owner) {
		if (nio->wake_pipe[0] >= 0)
			close(nio->wake_pipe[0]);
		if (nio->wake_pipe[1] >= 0)
			close(nio->wake_pipe[1]);
	}

	if (nio->tx_lock)
		lkl_host_ops.mutex_free(nio->tx_lock);

	free((void *)nio->ifname);
	free(nio);
}
