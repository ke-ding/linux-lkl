// SPDX-License-Identifier: GPL-2.0+
/*
 * UDP tunnel encapsulation for ipacc-ng WAN link
 *
 * Wraps an existing ipacc_netio to add/remove an outer ETH/IP/UDP
 * header around every packet.  All WAN traffic is tunneled between
 * two gateway endpoints.
 *
 * Copyright (C) 2025
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <arpa/inet.h>
#include <netinet/ip.h>
#include <netinet/udp.h>

#include "netio.h"
#include "netio_udp_tunnel.h"
#include "log.h"
#include "stats.h"

#define ETH_ALEN	6
#define ETH_HLEN	14
#define ETH_P_IP	0x0800

/*
 * __packed__ on the pointer tells the compiler the target may be
 * unaligned.  On ARM this generates byte-by-byte loads (ldrb)
 * instead of word loads, avoiding alignment faults.
 */

struct ethhdr {
	unsigned char	h_dest[ETH_ALEN];
	unsigned char	h_source[ETH_ALEN];
	uint16_t	h_proto;	/* network byte order */
} __attribute__((packed));

struct udp_tunnel_state {
	struct ipacc_netio	*inner;

	uint8_t		dst_mac[6];
	uint8_t		src_mac[6];
	uint32_t	src_ip;		/* network byte order */
	uint32_t	dst_ip;		/* network byte order */
	uint16_t	src_port;	/* network byte order */
	uint16_t	dst_port;	/* network byte order */

	struct iphdr	ip_tmpl;

	uint8_t		tx_buf[UDP_TUNNEL_HDR_LEN + 1522];
	uint16_t	ip_id;		/* host byte order */
};

static uint16_t ip_csum(const void *hdr, int len)
{
	const uint16_t *p = hdr;
	uint32_t sum = 0;

	while (len > 1) {
		sum += *p++;
		len -= 2;
	}
	if (len == 1)
		sum += *(const uint8_t *)p;

	sum = (sum >> 16) + (sum & 0xffff);
	sum += (sum >> 16);
	return (uint16_t)~sum;
}

static int tunnel_rx(struct ipacc_netio *nio, void **pkt, int *len, int max)
{
	struct udp_tunnel_state *ts = nio->priv;
	struct ethhdr *eth;
	const struct iphdr __attribute__((__packed__)) *iph;
	uint8_t *frame;
	int ret;

	ret = ts->inner->ops->rx(ts->inner, pkt, len, max);
	if (ret <= 0)
		return ret;

	frame = (uint8_t *)*pkt;

	if (*len < UDP_TUNNEL_HDR_LEN + ETH_HLEN) {
		ipacc_log(LOG_WARN, "tunnel rx: short frame (%d bytes)", *len);
		if (nio->stats)
			nio->stats->tunnel_rx_drop_short++;
		return 0;
	}

	eth = (struct ethhdr *)frame;
	if (eth->h_proto != htons(ETH_P_IP)) {
		ipacc_log(LOG_WARN, "tunnel rx: bad ethertype %04x",
			  ntohs(eth->h_proto));
		if (nio->stats)
			nio->stats->tunnel_rx_drop_bad++;
		return 0;
	}

	iph = (const void *)(frame + ETH_HLEN);
	if (iph->protocol != IPPROTO_UDP) {
		ipacc_log(LOG_WARN, "tunnel rx: bad ip protocol %d",
			  iph->protocol);
		if (nio->stats)
			nio->stats->tunnel_rx_drop_bad++;
		return 0;
	}

	if (nio->stats)
		nio->stats->tunnel_rx_decap++;
	*pkt = frame + UDP_TUNNEL_HDR_LEN;
	*len -= UDP_TUNNEL_HDR_LEN;
	return 1;
}

static int tunnel_tx(struct ipacc_netio *nio, const void *pkt, int len)
{
	struct udp_tunnel_state *ts = nio->priv;
	struct ethhdr *eth;
	struct iphdr *iph;
	struct udphdr *uh;
	uint8_t *outer;

	if (len < ETH_HLEN)
		return -1;

	outer = ts->tx_buf;
	memcpy(outer + UDP_TUNNEL_HDR_LEN, pkt, len);

	eth = (struct ethhdr *)outer;
	memcpy(eth->h_dest, ts->dst_mac, ETH_ALEN);
	memcpy(eth->h_source, ts->src_mac, ETH_ALEN);
	eth->h_proto = htons(ETH_P_IP);

	iph = (struct iphdr *)(outer + ETH_HLEN);
	memcpy(iph, &ts->ip_tmpl, sizeof(*iph));
	iph->tot_len = htons(sizeof(*iph) + sizeof(*uh) + len);
	iph->id = ts->ip_id++;
	iph->check = 0;
	iph->check = ip_csum(iph, sizeof(*iph));

	uh = (struct udphdr *)(outer + ETH_HLEN + sizeof(*iph));
	uh->source = ts->src_port;
	uh->dest = ts->dst_port;
	uh->len = htons(sizeof(*uh) + len);
	uh->check = 0;

	if (nio->stats)
		nio->stats->tunnel_tx_encap++;
	return ts->inner->ops->tx(ts->inner, outer,
				  UDP_TUNNEL_HDR_LEN + len);
}

static int tunnel_tx_batch(struct ipacc_netio *nio, struct iovec *iov,
			   int cnt)
{
	int total = 0;
	int i;

	for (i = 0; i < cnt; i++) {
		int ret = tunnel_tx(nio, iov[i].iov_base, iov[i].iov_len);

		if (ret < 0)
			break;
		total += ret;
	}
	return total;
}

static int tunnel_poll(struct ipacc_netio *nio, int timeout_ms, int want_tx)
{
	struct udp_tunnel_state *ts = nio->priv;

	return ts->inner->ops->poll(ts->inner, timeout_ms, want_tx);
}

static void tunnel_poll_hup(struct ipacc_netio *nio)
{
	struct udp_tunnel_state *ts = nio->priv;

	ts->inner->ops->poll_hup(ts->inner);
}

static void tunnel_free(struct ipacc_netio *nio)
{
	struct udp_tunnel_state *ts = nio->priv;

	if (ts) {
		ipacc_netio_destroy(ts->inner);
		free(ts);
		nio->priv = NULL;
	}
}

static struct ipacc_netio_ops udp_tunnel_ops = {
	.open		= NULL,
	.close		= NULL,
	.rx		= tunnel_rx,
	.tx		= tunnel_tx,
	.tx_batch	= tunnel_tx_batch,
	.poll		= tunnel_poll,
	.poll_hup	= tunnel_poll_hup,
	.free		= tunnel_free,
};

struct ipacc_netio *ipacc_udp_tunnel_wrap(struct ipacc_netio *inner,
					   const struct ipacc_cfg_udp_tunnel *cfg,
					   struct ipacc_stats *stats)
{
	struct udp_tunnel_state *ts;
	struct ipacc_netio *nio;

	ts = calloc(1, sizeof(*ts));
	if (!ts)
		return NULL;

	nio = calloc(1, sizeof(*nio));
	if (!nio) {
		free(ts);
		return NULL;
	}

	ts->inner = inner;
	memcpy(ts->dst_mac, cfg->dst_mac, ETH_ALEN);
	memcpy(ts->src_mac, cfg->src_mac, ETH_ALEN);
	ts->src_ip = cfg->src_ip;
	ts->dst_ip = cfg->dst_ip;
	ts->src_port = htons(cfg->src_port);
	ts->dst_port = htons(cfg->dst_port);
	ts->ip_id = 0;

	memset(&ts->ip_tmpl, 0, sizeof(ts->ip_tmpl));
	ts->ip_tmpl.version = 4;
	ts->ip_tmpl.ihl = 5;
	ts->ip_tmpl.tos = 0;
	ts->ip_tmpl.ttl = 64;
	ts->ip_tmpl.protocol = IPPROTO_UDP;
	ts->ip_tmpl.saddr = cfg->src_ip;
	ts->ip_tmpl.daddr = cfg->dst_ip;

	nio->ops = &udp_tunnel_ops;
	nio->priv = ts;
	nio->stats = stats;
	nio->fd = inner->fd;
	nio->ifindex = inner->ifindex;
	memcpy(nio->mac, inner->mac, ETH_ALEN);
	nio->ifname = inner->ifname;
	nio->tx_lock = inner->tx_lock;
	/* Share the inner wake pipe (tunnel_poll delegates to the inner
	 * backend, which polls its own wake_pipe[0]).  Not the owner:
	 * the inner netio closes the fds on destroy.
	 */
	nio->wake_pipe[0] = inner->wake_pipe[0];
	nio->wake_pipe[1] = inner->wake_pipe[1];
	nio->wake_pipe_owner = 0;

	ipacc_log(LOG_INFO,
		  "UDP tunnel: src=%02x:%02x:%02x:%02x:%02x:%02x "
		  "dst=%02x:%02x:%02x:%02x:%02x:%02x",
		  ts->src_mac[0], ts->src_mac[1], ts->src_mac[2],
		  ts->src_mac[3], ts->src_mac[4], ts->src_mac[5],
		  ts->dst_mac[0], ts->dst_mac[1], ts->dst_mac[2],
		  ts->dst_mac[3], ts->dst_mac[4], ts->dst_mac[5]);

	return nio;
}
