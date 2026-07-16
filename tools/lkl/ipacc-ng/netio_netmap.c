#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <errno.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/poll.h>
#include <net/if.h>
#include <linux/ethtool.h>
#include <linux/sockios.h>

#define NETMAP_WITH_LIBS
#include <net/netmap_user.h>

#include <lkl.h>
#include <lkl_host.h>
#include "netio.h"
#include "log.h"

struct netio_netmap {
	struct nm_desc		*nmd;
	struct netmap_ring	*rx_ring;
	struct netmap_ring	*tx_ring;
	uint32_t		 rx_cur;
	uint32_t		 tx_cur;
	int			 rx_pending;	/* previous slot not freed */
	int			 tx_dirty;	/* unsynced TX data in ring */
};

static int netio_netmap_open(struct ipacc_netio *nio, const char *ifname,
			     int promisc)
{
	struct netio_netmap *nm;
	struct nm_desc *nmd;

	(void)promisc; /* netmap does not need explicit promisc setting */

	nm = calloc(1, sizeof(*nm));
	if (!nm)
		return -1;

	nmd = nm_open(ifname, NULL, 0, NULL);
	if (!nmd) {
		ipacc_log(LOG_ERR, "nm_open(%s) failed", ifname);
		free(nm);
		return -1;
	}

	nm->nmd = nmd;
	nm->rx_ring = NETMAP_RXRING(nmd->nifp, 0);
	nm->tx_ring = NETMAP_TXRING(nmd->nifp, 0);
	nm->rx_cur = nm->rx_ring->cur;
	nm->tx_cur = nm->tx_ring->cur;

	nio->priv = nm;
	nio->fd = nmd->fd;
	nio->ifindex = if_nametoindex(ifname);

	/* Retrieve MAC address for LKL netdev (eth_validate_addr requires it) */
	{
		int s = socket(AF_INET, SOCK_DGRAM, 0);
		if (s < 0) {
			ipacc_log(LOG_ERR,
				  "socket() failed for MAC lookup on %s: %s",
				  ifname, strerror(errno));
			nm_close(nmd);
			free(nm);
			return -1;
		}
		{
			struct ifreq mac_ifr;
			memset(&mac_ifr, 0, sizeof(mac_ifr));
			strncpy(mac_ifr.ifr_name, ifname, IFNAMSIZ - 1);
			if (ioctl(s, SIOCGIFHWADDR, &mac_ifr) < 0) {
				ipacc_log(LOG_ERR,
					  "SIOCGIFHWADDR(%s) failed: %s",
					  ifname, strerror(errno));
				close(s);
				nm_close(nmd);
				free(nm);
				return -1;
			}
			memcpy(nio->mac, mac_ifr.ifr_hwaddr.sa_data, 6);

			{
				int tso_fail = 0, gso_fail = 0;
				struct ethtool_value ev;

				memset(&ev, 0, sizeof(ev));

				ev.cmd = ETHTOOL_STSO;
				ev.data = 0;
				mac_ifr.ifr_data = (char *)&ev;
				if (ioctl(s, SIOCETHTOOL, &mac_ifr) < 0)
					tso_fail = 1;

				ev.cmd = ETHTOOL_SGSO;
				ev.data = 0;
				mac_ifr.ifr_data = (char *)&ev;
				if (ioctl(s, SIOCETHTOOL, &mac_ifr) < 0)
					gso_fail = 1;

				ev.cmd = ETHTOOL_SGRO;
				ev.data = 0;
				mac_ifr.ifr_data = (char *)&ev;
				if (ioctl(s, SIOCETHTOOL, &mac_ifr) < 0)
					ipacc_log(LOG_WARN,
						  "netmap: failed to disable GRO on %s",
						  ifname);

				if (tso_fail && gso_fail)
					ipacc_log(LOG_WARN,
						  "netmap: failed to disable TSO/GSO on %s",
						  ifname);
			}

			close(s);
		}
	}

	ipacc_log(LOG_INFO, "netmap: opened %s fd=%d", ifname, nmd->fd);
	return 0;
}

static void netio_netmap_close(struct ipacc_netio *nio)
{
	struct netio_netmap *nm = nio->priv;

	if (nm) {
		/* Release pending RX slot and flush TX before close */
		if (nm->rx_pending && nm->rx_ring) {
			nm->rx_ring->cur = nm->rx_cur;
			nm->rx_ring->head = nm->rx_cur;
		}
		if (nm->tx_dirty && nm->nmd) {
			ioctl(nm->nmd->fd, NIOCTXSYNC, NULL);
			nm->tx_dirty = 0;
		}
		if (nm->nmd)
			nm_close(nm->nmd);
		free(nm);
		nio->priv = NULL;
	}
}

/*
 * Return one packet at a time.  The adapter layer calls rx with max=1, so
 * we ignore the max argument for simplicity.
 *
 * The ring slot from the previous call is NOT freed until the next call
 * (or close).  This guarantees the caller can safely use *pkt between
 * consecutive rx calls without the kernel overwriting the buffer.
 */
static int netio_netmap_rx(struct ipacc_netio *nio, void **pkt, int *len,
			   int max)
{
	struct netio_netmap *nm = nio->priv;
	struct netmap_ring *rx = nm->rx_ring;
	uint32_t i;
	char *buf;

	(void)max;

	/* Defensive: poll_hup may have already torn down the rings */
	if (!rx)
		return 0;

	/*
	 * Free the slot from the previous call before checking for
	 * new packets.  If we advanced cur/head immediately last time,
	 * the kernel might have already overwritten the buffer by now.
	 */
	if (nm->rx_pending) {
		rx->cur = nm->rx_cur;
		rx->head = rx->cur;
		nm->rx_pending = 0;
	}

	if (nm_ring_empty(rx))
		return 0;

	i = nm->rx_cur;
	buf = NETMAP_BUF(rx, rx->slot[i].buf_idx);

	*pkt = buf;
	*len = rx->slot[i].len;

	/*
	 * Advance the local cursor but do NOT write it back to the
	 * ring yet.  The slot stays "owned" by us so the kernel won't
	 * overwrite it.  On the next rx call we free it before
	 * reading the next slot.
	 */
	nm->rx_cur = nm_ring_next(rx, i);
	nm->rx_pending = 1;

	return 1;
}

static int netio_netmap_tx(struct ipacc_netio *nio, const void *pkt, int len)
{
	struct netio_netmap *nm = nio->priv;
	struct netmap_ring *tx = nm->tx_ring;
	uint32_t i;
	char *buf;

	/* Defensive: poll_hup may have already torn down the rings */
	if (!tx || !nm->nmd)
		return -1;

	if (nm_ring_empty(tx)) {
		/*
		 * TX ring full — kick any pending transmissions so
		 * the host-side netmap can free slots.  Clear tx_dirty
		 * since NIOCTXSYNC flushes the whole ring; no need to
		 * do it again in the batch/poll path.
		 */
		ioctl(nm->nmd->fd, NIOCTXSYNC, NULL);
		nm->tx_dirty = 0;
		return 0;
	}

	i = nm->tx_cur;

	if (len > (int)tx->nr_buf_size)
		return -1;

	buf = NETMAP_BUF(tx, tx->slot[i].buf_idx);
	memcpy(buf, pkt, len);
	tx->slot[i].len = len;
	nm->tx_cur = nm_ring_next(tx, i);

	/*
	 * Full memory barrier: the slot data and length must be
	 * visible to the kernel before we advance cur/head.
	 * Required for ARM weak-memory ordering (x86 has implicit
	 * store-store ordering so this is a no-op there).
	 */
	__sync_synchronize();

	tx->cur = nm->tx_cur;
	tx->head = tx->cur;
	nm->tx_dirty = 1;

	/*
	 * Sync is deferred: the host knows the slot is ready (head
	 * advanced) but won't process it until NIOCTXSYNC or poll().
	 * The poll function and close path both check tx_dirty and
	 * call NIOCTXSYNC as needed, so packets are never stuck.
	 */
	return len;
}

static int netio_netmap_tx_batch(struct ipacc_netio *nio, struct iovec *iov,
				 int cnt)
{
	int total = 0;
	int i;

	for (i = 0; i < cnt; i++) {
		int ret = netio_netmap_tx(nio, iov[i].iov_base, iov[i].iov_len);

		if (ret <= 0)
			break;
		total += ret;
	}

	/* Sync the batch: flush any deferred TX */
	{
		struct netio_netmap *nm = nio->priv;

		if (nm->tx_dirty && nm->nmd) {
			ioctl(nm->nmd->fd, NIOCTXSYNC, NULL);
			nm->tx_dirty = 0;
		}
	}
	return total;
}

static int netio_netmap_poll(struct ipacc_netio *nio, int timeout_ms,
			     int want_tx)
{
	struct netio_netmap *nm = nio->priv;
	struct pollfd pfds[2];
	int nfds = 1;
	int ret;
	int mask;

	pfds[0].fd = nm->nmd->fd;
	pfds[0].events = 0;
	pfds[0].revents = 0;
	mask = 0;

	/*
	 * Flush any deferred TX before checking RX.  Otherwise a
	 * steady RX stream starves TX because the ring-full check
	 * succeeds and we never drop into the poll() path where
	 * tx_dirty is normally synced.
	 */
	if (nm->tx_dirty) {
		ioctl(nm->nmd->fd, NIOCTXSYNC, NULL);
		nm->tx_dirty = 0;
	}

	if (!nm_ring_empty(nm->rx_ring))
		mask |= LKL_DEV_NET_POLL_RX;

	/* A stalled TX (ring was full) can retry as soon as slots freed */
	if (want_tx && !nm_ring_empty(nm->tx_ring))
		mask |= LKL_DEV_NET_POLL_TX;

	if (mask)
		return mask;

	pfds[0].events = POLLIN;
	if (want_tx)
		pfds[0].events |= POLLOUT;

	/* Wake pipe: lets TX context interrupt this poll so a newly
	 * raised want_tx takes effect (see ipacc_netio_tx_wake).
	 */
	if (nio->wake_pipe[0] >= 0) {
		pfds[1].fd = nio->wake_pipe[0];
		pfds[1].events = POLLIN;
		pfds[1].revents = 0;
		nfds = 2;
	}

	do {
		ret = poll(pfds, nfds, timeout_ms >= 0 ? timeout_ms : -1);
	} while (ret == -1 && errno == EINTR);

	if (ret < 0)
		return ret;
	if (ret == 0)
		return 0;

	if (nfds == 2 && (pfds[1].revents & POLLIN)) {
		char tmp[64];

		while (read(nio->wake_pipe[0], tmp, sizeof(tmp)) > 0)
			;
	}

	mask = 0;
	if (pfds[0].revents & (POLLIN | POLLPRI))
		mask |= LKL_DEV_NET_POLL_RX;
	if (pfds[0].revents & POLLOUT)
		mask |= LKL_DEV_NET_POLL_TX;
	if (pfds[0].revents & (POLLERR | POLLHUP | POLLNVAL))
		mask |= LKL_DEV_NET_POLL_HUP;

	return mask;
}

static void netio_netmap_poll_hup(struct ipacc_netio *nio)
{
	struct netio_netmap *nm = nio->priv;

	if (nm && nm->nmd) {
		ioctl(nm->nmd->fd, NIOCTXSYNC, NULL);
		nm_close(nm->nmd);
		nm->nmd = NULL;
		/*
		 * Ring pointers point into the mmap'd region that
		 * nm_close just unmapped.  Clear them so the close
		 * path does not access freed memory.
		 */
		nm->rx_ring = NULL;
		nm->tx_ring = NULL;
	}
}

static void netio_netmap_free(struct ipacc_netio *nio)
{
	netio_netmap_close(nio);
}

/* Exported via extern declaration in netio.c */
struct ipacc_netio_ops netmap_ops = {
	.open		= netio_netmap_open,
	.close		= netio_netmap_close,
	.rx		= netio_netmap_rx,
	.tx		= netio_netmap_tx,
	.tx_batch	= netio_netmap_tx_batch,
	.poll		= netio_netmap_poll,
	.poll_hup	= netio_netmap_poll_hup,
	.free		= netio_netmap_free,
};
