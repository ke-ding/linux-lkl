#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <errno.h>
#include <fcntl.h>
#include <sys/socket.h>
#include <sys/ioctl.h>
#include <sys/poll.h>
#include <net/if.h>
#include <netpacket/packet.h>
#include <net/ethernet.h>
#include <arpa/inet.h>
#include <linux/if_ether.h>
#include <linux/filter.h>

#include <linux/ethtool.h>
#include <linux/sockios.h>

#include <lkl.h>
#include <lkl_host.h>
#include "netio.h"
#include "log.h"

/*
 * 2-byte headroom (NET_IP_ALIGN) added so that the IP header at
 * Ethernet offset 14 lands on a 4-byte boundary when the buffer is
 * 4-byte aligned.  This lets classify_packet and the LKL kernel
 * access header fields with native aligned loads on ARM.
 */
#define RAWSOCK_RX_HEADROOM 2

struct netio_rawsock {
	int	fd;
	int	ifindex;
	uint8_t	rx_buf[65536 + RAWSOCK_RX_HEADROOM]
		__attribute__((aligned(4)));
};

static int netio_rawsock_open(struct ipacc_netio *nio, const char *ifname,
			      int promisc)
{
	struct netio_rawsock *rs;
	struct sockaddr_ll sll;
	struct ifreq ifr;
	int fd, ifindex, flags;

	fd = socket(AF_PACKET, SOCK_RAW, htons(ETH_P_ALL));
	if (fd < 0) {
		ipacc_log(LOG_ERR, "socket(AF_PACKET) failed: %s",
			  strerror(errno));
		return -1;
	}

	memset(&ifr, 0, sizeof(ifr));
	strncpy(ifr.ifr_name, ifname, IFNAMSIZ - 1);
	if (ioctl(fd, SIOCGIFINDEX, &ifr) < 0) {
		ipacc_log(LOG_ERR, "SIOCGIFINDEX(%s) failed: %s", ifname,
			  strerror(errno));
		close(fd);
		return -1;
	}
	ifindex = ifr.ifr_ifindex;

	/* Retrieve MAC address for LKL netdev (eth_validate_addr requires it) */
	if (ioctl(fd, SIOCGIFHWADDR, &ifr) < 0) {
		ipacc_log(LOG_ERR, "SIOCGIFHWADDR(%s) failed: %s", ifname,
			  strerror(errno));
		close(fd);
		return -1;
	}
	memcpy(nio->mac, ifr.ifr_hwaddr.sa_data, 6);

	/* Disable segmentation and receive offloads on the LAN interface.
	 * TSO/GSO produce super-packets that confuse the transparent proxy;
	 * GRO reassembles on the receive path, also breaking transparency.
	 */
	{
		int tso_fail = 0, gso_fail = 0;
		struct ethtool_value val;

		memset(&val, 0, sizeof(val));

		val.cmd = ETHTOOL_STSO;
		val.data = 0;
		ifr.ifr_data = (char *)&val;
		if (ioctl(fd, SIOCETHTOOL, &ifr) < 0)
			tso_fail = 1;

		val.cmd = ETHTOOL_SGSO;
		val.data = 0;
		ifr.ifr_data = (char *)&val;
		if (ioctl(fd, SIOCETHTOOL, &ifr) < 0)
			gso_fail = 1;

		val.cmd = ETHTOOL_SGRO;
		val.data = 0;
		ifr.ifr_data = (char *)&val;
		if (ioctl(fd, SIOCETHTOOL, &ifr) < 0)
			ipacc_log(LOG_WARN,
				  "rawsock: failed to disable GRO on %s",
				  ifname);

		if (tso_fail && gso_fail)
			ipacc_log(LOG_WARN,
				  "rawsock: failed to disable TSO/GSO on %s",
				  ifname);
	}

	if (promisc) {
		struct packet_mreq mr;

		memset(&mr, 0, sizeof(mr));
		mr.mr_ifindex = ifindex;
		mr.mr_type = PACKET_MR_PROMISC;
		if (setsockopt(fd, SOL_PACKET, PACKET_ADD_MEMBERSHIP,
			       &mr, sizeof(mr)) < 0) {
			ipacc_log(LOG_WARN,
				  "setsockopt(PACKET_MR_PROMISC) failed: %s",
				  strerror(errno));
		}
	}

	memset(&sll, 0, sizeof(sll));
	sll.sll_family = AF_PACKET;
	sll.sll_ifindex = ifindex;
	sll.sll_protocol = htons(ETH_P_ALL);
	if (bind(fd, (struct sockaddr *)&sll, sizeof(sll)) < 0) {
		ipacc_log(LOG_ERR, "bind(AF_PACKET) failed: %s",
			  strerror(errno));
		close(fd);
		return -1;
	}

	/* Set non-blocking */
	flags = fcntl(fd, F_GETFL, 0);
	if (flags >= 0) {
		if (fcntl(fd, F_SETFL, flags | O_NONBLOCK) < 0)
			ipacc_log(LOG_WARN, "rawsock: fcntl(F_SETFL) failed: %s",
				  strerror(errno));
	} else {
		ipacc_log(LOG_WARN, "rawsock: fcntl(F_GETFL) failed: %s",
			  strerror(errno));
	}

	rs = calloc(1, sizeof(*rs));
	if (!rs) {
		close(fd);
		return -1;
	}

	rs->fd = fd;
	rs->ifindex = ifindex;
	nio->priv = rs;
	nio->fd = fd;
	nio->ifindex = ifindex;

	ipacc_log(LOG_INFO, "rawsock: opened %s fd=%d ifindex=%d",
		  ifname, fd, ifindex);
	return 0;
}

static void netio_rawsock_close(struct ipacc_netio *nio)
{
	struct netio_rawsock *rs = nio->priv;

	if (rs) {
		close(rs->fd);
		free(rs);
		nio->priv = NULL;
	}
}

/*
 * Return one packet per call using a static receive buffer.  The adapter
 * layer calls rx with max=1, so max is ignored.
 */
static int netio_rawsock_rx(struct ipacc_netio *nio, void **pkt, int *len,
			    int max)
{
	struct netio_rawsock *rs = nio->priv;
	ssize_t n;

	(void)max;

	n = recvfrom(rs->fd, rs->rx_buf + RAWSOCK_RX_HEADROOM,
		     sizeof(rs->rx_buf) - RAWSOCK_RX_HEADROOM,
		     MSG_DONTWAIT, NULL, NULL);
	if (n < 0) {
		if (errno == EAGAIN || errno == EWOULDBLOCK)
			return 0;
		return -1;
	}

	*pkt = rs->rx_buf + RAWSOCK_RX_HEADROOM;
	*len = n;
	return 1;
}

static int netio_rawsock_tx(struct ipacc_netio *nio, const void *pkt, int len)
{
	struct netio_rawsock *rs = nio->priv;
	ssize_t n;

	n = sendto(rs->fd, pkt, len, 0, NULL, 0);
	if (n < 0) {
		if (errno == EAGAIN || errno == EWOULDBLOCK)
			return 0;
		return -1;
	}
	return n;
}

static int netio_rawsock_tx_batch(struct ipacc_netio *nio, struct iovec *iov,
				  int cnt)
{
	int total = 0;
	int i;

	for (i = 0; i < cnt; i++) {
		int ret = netio_rawsock_tx(nio, iov[i].iov_base,
					   iov[i].iov_len);

		if (ret < 0)
			break;
		total += ret;
	}
	return total;
}

static int netio_rawsock_poll(struct ipacc_netio *nio, int timeout_ms,
			      int want_tx)
{
	struct netio_rawsock *rs = nio->priv;
	struct pollfd pfds[2];
	int nfds = 1;
	int ret;

	pfds[0].fd = rs->fd;
	pfds[0].events = POLLIN;
	pfds[0].revents = 0;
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

	ret = 0;
	if (pfds[0].revents & (POLLIN | POLLPRI))
		ret |= LKL_DEV_NET_POLL_RX;
	if (pfds[0].revents & POLLOUT)
		ret |= LKL_DEV_NET_POLL_TX;
	if (pfds[0].revents & (POLLERR | POLLHUP | POLLNVAL))
		ret |= LKL_DEV_NET_POLL_HUP;

	return ret;
}

static void netio_rawsock_poll_hup(struct ipacc_netio *nio)
{
	struct netio_rawsock *rs = nio->priv;

	if (rs)
		shutdown(rs->fd, SHUT_RDWR);
}

static void netio_rawsock_free(struct ipacc_netio *nio)
{
	netio_rawsock_close(nio);
}

/* Exported via extern declaration in netio.c */
struct ipacc_netio_ops rawsock_ops = {
	.open		= netio_rawsock_open,
	.close		= netio_rawsock_close,
	.rx		= netio_rawsock_rx,
	.tx		= netio_rawsock_tx,
	.tx_batch	= netio_rawsock_tx_batch,
	.poll		= netio_rawsock_poll,
	.poll_hup	= netio_rawsock_poll_hup,
	.free		= netio_rawsock_free,
};
