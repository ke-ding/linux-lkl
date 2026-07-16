#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <errno.h>
#include <fcntl.h>
#include <sys/poll.h>

#include <lkl.h>
#include <lkl_host.h>
#include "netio.h"
#include "log.h"

#ifdef LKL_HOST_CONFIG_IPACC_TEST_MODE

struct netio_fd {
	int	fd;
	uint8_t	rx_buf[65536];
	uint64_t tx_bytes;  /* diagnostic: total bytes sent */
	uint64_t tx_calls;  /* diagnostic: total write calls */
	uint64_t tx_eagain; /* diagnostic: EAGAIN count */
};

static int netio_fd_open(struct ipacc_netio *nio, const char *ifname,
			  int promisc)
{
	struct netio_fd *fd;
	int raw_fd;
	int flags;

	(void)promisc;

	raw_fd = atoi(ifname);
	if (raw_fd < 0) {
		ipacc_log(LOG_ERR, "fd_ops: invalid fd '%s'", ifname);
		return -1;
	}

	flags = fcntl(raw_fd, F_GETFL, 0);
	if (flags < 0) {
		ipacc_log(LOG_ERR, "fd_ops: fd=%d fcntl(F_GETFL) failed errno=%d",
			  raw_fd, errno);
		return -1;
	}
	if (fcntl(raw_fd, F_SETFL, flags | O_NONBLOCK) < 0)
		ipacc_log(LOG_WARN, "fd_ops: fcntl(F_SETFL) failed: %s",
			  strerror(errno));

	fd = calloc(1, sizeof(*fd));
	if (!fd)
		return -1;

	fd->fd = raw_fd;
	nio->priv = fd;
	nio->fd = raw_fd;

	/* Use a synthetic MAC since we have no physical interface */
	memset(nio->mac, 0, 6);
	nio->mac[0] = 0x02;

	ipacc_log(LOG_INFO, "fd_ops: opened fd=%d", raw_fd);
	return 0;
}

static void netio_fd_close(struct ipacc_netio *nio)
{
	struct netio_fd *fd = nio->priv;

	if (fd) {
		ipacc_log(LOG_INFO,
			  "fd_ops: closing fd=%d tx_bytes=%llu tx_calls=%llu tx_eagain=%llu",
			  fd->fd,
			  (unsigned long long)fd->tx_bytes,
			  (unsigned long long)fd->tx_calls,
			  (unsigned long long)fd->tx_eagain);
		close(fd->fd);
		free(fd);
		nio->priv = NULL;
	}
}

static int netio_fd_rx(struct ipacc_netio *nio, void **pkt, int *len, int max)
{
	struct netio_fd *fd = nio->priv;
	ssize_t n;

	(void)max;

	n = read(fd->fd, fd->rx_buf, sizeof(fd->rx_buf));
	if (n < 0) {
		if (errno == EAGAIN || errno == EWOULDBLOCK)
			return 0;
		return -1;
	}
	if (n == 0)
		return 0;

	*pkt = fd->rx_buf;
	*len = n;
	return 1;
}

static int netio_fd_tx(struct ipacc_netio *nio, const void *pkt, int len)
{
	struct netio_fd *fd = nio->priv;
	ssize_t n;

	n = write(fd->fd, pkt, len);
	if (n < 0) {
		if (errno == EAGAIN || errno == EWOULDBLOCK) {
			fd->tx_eagain++;
			return 0;
		}
		return -1;
	}
	fd->tx_bytes += n;
	fd->tx_calls++;
	return n;
}

static int netio_fd_tx_batch(struct ipacc_netio *nio, struct iovec *iov, int cnt)
{
	int total = 0;
	int i;

	for (i = 0; i < cnt; i++) {
		int ret = netio_fd_tx(nio, iov[i].iov_base, iov[i].iov_len);

		if (ret < 0)
			break;
		total += ret;
	}
	return total;
}

static int netio_fd_poll(struct ipacc_netio *nio, int timeout_ms, int want_tx)
{
	struct netio_fd *fd = nio->priv;
	struct pollfd pfds[2];
	int nfds = 1;
	int ret;

	pfds[0].fd = fd->fd;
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

static void netio_fd_poll_hup(struct ipacc_netio *nio)
{
	struct netio_fd *fd = nio->priv;

	if (fd)
		shutdown(fd->fd, SHUT_RDWR);
}

static void netio_fd_free(struct ipacc_netio *nio)
{
	netio_fd_close(nio);
}

struct ipacc_netio_ops fd_ops = {
	.open		= netio_fd_open,
	.close		= netio_fd_close,
	.rx		= netio_fd_rx,
	.tx		= netio_fd_tx,
	.tx_batch	= netio_fd_tx_batch,
	.poll		= netio_fd_poll,
	.poll_hup	= netio_fd_poll_hup,
	.free		= netio_fd_free,
};

#endif /* LKL_HOST_CONFIG_IPACC_TEST_MODE */
