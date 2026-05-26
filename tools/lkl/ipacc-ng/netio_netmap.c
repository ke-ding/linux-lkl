#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <errno.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/poll.h>
#include <net/if.h>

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
	nm->rx_cur = 0;
	nm->tx_cur = 0;

	nio->priv = nm;
	nio->fd = nmd->fd;
	nio->ifindex = if_nametoindex(ifname);

	/* Retrieve MAC address for LKL netdev (eth_validate_addr requires it) */
	{
		int s = socket(AF_INET, SOCK_DGRAM, 0);
		if (s >= 0) {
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
		if (nm->nmd)
			nm_close(nm->nmd);
		free(nm);
		nio->priv = NULL;
	}
}

/*
 * Return one packet at a time.  The adapter layer calls rx with max=1, so
 * we ignore the max argument for simplicity.
 */
static int netio_netmap_rx(struct ipacc_netio *nio, void **pkt, int *len,
			   int max)
{
	struct netio_netmap *nm = nio->priv;
	struct netmap_ring *rx = nm->rx_ring;
	uint32_t i;
	char *buf;

	(void)max;

	if (nm_ring_empty(rx))
		return 0;

	i = nm->rx_cur;
	buf = NETMAP_BUF(rx, rx->slot[i].buf_idx);

	*pkt = buf;
	*len = rx->slot[i].len;
	nm->rx_cur = nm_ring_next(rx, i);

	/* Advance ring */
	rx->cur = nm->rx_cur;
	rx->head = rx->cur;

	return 1;
}

static int netio_netmap_tx(struct ipacc_netio *nio, const void *pkt, int len)
{
	struct netio_netmap *nm = nio->priv;
	struct netmap_ring *tx = nm->tx_ring;
	uint32_t i;
	char *buf;

	if (nm_ring_empty(tx)) {
		ioctl(nm->nmd->fd, NIOCRXSYNC, NULL);
		usleep(0);
	}

	i = nm->tx_cur;

	if (len > (int)tx->nr_buf_size)
		return -1;

	buf = NETMAP_BUF(tx, tx->slot[i].buf_idx);
	memcpy(buf, pkt, len);
	tx->slot[i].len = len;
	nm->tx_cur = nm_ring_next(tx, i);
	tx->cur = nm->tx_cur;
	tx->head = tx->cur;

	ioctl(nm->nmd->fd, NIOCTXSYNC, NULL);

	return len;
}

static int netio_netmap_tx_batch(struct ipacc_netio *nio, struct iovec *iov,
				 int cnt)
{
	int total = 0;
	int i;

	for (i = 0; i < cnt; i++) {
		int ret = netio_netmap_tx(nio, iov[i].iov_base, iov[i].iov_len);

		if (ret < 0)
			break;
		total += ret;
	}
	return total;
}

static int netio_netmap_poll(struct ipacc_netio *nio, int timeout_ms)
{
	struct netio_netmap *nm = nio->priv;
	struct pollfd pfd;
	int ret;
	int mask;

	pfd.fd = nm->nmd->fd;
	pfd.events = 0;
	pfd.revents = 0;
	mask = 0;

	if (!nm_ring_empty(nm->rx_ring))
		mask |= LKL_DEV_NET_POLL_RX;

	if (mask)
		return mask;

	pfd.events = POLLIN;
	do {
		ret = poll(&pfd, 1, timeout_ms >= 0 ? timeout_ms : -1);
	} while (ret == -1 && errno == EINTR);

	if (ret < 0)
		return ret;
	if (ret == 0)
		return 0;

	mask = 0;
	if (pfd.revents & (POLLIN | POLLPRI))
		mask |= LKL_DEV_NET_POLL_RX;
	if (pfd.revents & (POLLERR | POLLHUP | POLLNVAL))
		mask |= LKL_DEV_NET_POLL_HUP;

	return mask;
}

static void netio_netmap_poll_hup(struct ipacc_netio *nio)
{
	struct netio_netmap *nm = nio->priv;

	if (nm && nm->nmd)
		close(nm->nmd->fd);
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
