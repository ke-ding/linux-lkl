#ifndef IPACC_NETIO_H
#define IPACC_NETIO_H

#include <stdint.h>
#include <lkl_host.h>

#define IPACC_NETIO_BURST_MAX	256
#define NETIO_ROLE_LAN	0
#define NETIO_ROLE_WAN	1

struct ipacc_stats;  /* forward declaration from stats.h */
/* I/O mode constants */
#define IO_MODE_NETMAP	0
#define IO_MODE_RAWSOCK	1
#ifdef LKL_HOST_CONFIG_IPACC_TEST_MODE
#define IO_MODE_FD	2
#endif

struct ipacc_netio;
struct ipacc_ctx;

/* netio ops - unified interface for both access methods */
struct ipacc_netio_ops {
	int  (*open)(struct ipacc_netio *nio, const char *ifname, int promisc);
	void (*close)(struct ipacc_netio *nio);
	int  (*rx)(struct ipacc_netio *nio, void **pkt, int *len, int max);
	int  (*tx)(struct ipacc_netio *nio, const void *pkt, int len);
	int  (*tx_batch)(struct ipacc_netio *nio, struct iovec *iov, int cnt);
	int  (*poll)(struct ipacc_netio *nio, int timeout_ms);
	void (*poll_hup)(struct ipacc_netio *nio);
	void (*free)(struct ipacc_netio *nio);
};

struct ipacc_netio {
	const char		*ifname;
	struct ipacc_netio_ops	*ops;
	void			*priv;
	uint8_t			mac[6];
	int			ifindex;
	int			fd;
	struct lkl_mutex	*tx_lock;
	struct ipacc_stats	*stats;
};

/* Factory functions */
struct ipacc_netio *ipacc_netio_create(const char *ifname, int mode);
void ipacc_netio_destroy(struct ipacc_netio *nio);

/* Convenience inline wrappers */
static inline int ipacc_netio_rx(struct ipacc_netio *nio, void **pkt,
				 int *len, int max)
{
	return nio->ops->rx(nio, pkt, len, max);
}

static inline int ipacc_netio_tx(struct ipacc_netio *nio, const void *pkt,
				 int len)
{
	lkl_host_ops.mutex_lock(nio->tx_lock);
	int ret = nio->ops->tx(nio, pkt, len);
	lkl_host_ops.mutex_unlock(nio->tx_lock);
	return ret;
}

/* Adapter layer: creates LKL netdev wrapping ipacc_netio with classify/pacing */
struct lkl_netdev *ipacc_netdev_create(struct ipacc_ctx *ctx,
				       struct ipacc_netio *nio, int role);

#endif /* IPACC_NETIO_H */
