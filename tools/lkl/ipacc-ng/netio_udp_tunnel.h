#ifndef IPACC_NETIO_UDP_TUNNEL_H
#define IPACC_NETIO_UDP_TUNNEL_H

#include "netio.h"
#include "config.h"

#define UDP_TUNNEL_HDR_LEN	42	/* ETH(14) + IP(20) + UDP(8) */

struct ipacc_netio *ipacc_udp_tunnel_wrap(struct ipacc_netio *inner,
					   const struct ipacc_cfg_udp_tunnel *cfg,
					   struct ipacc_stats *stats);

#endif /* IPACC_NETIO_UDP_TUNNEL_H */
