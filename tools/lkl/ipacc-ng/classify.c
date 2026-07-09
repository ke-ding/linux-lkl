#include <string.h>
#include <arpa/inet.h>
#include <netinet/if_ether.h>
#include <netinet/ip.h>
#include <netinet/tcp.h>
#include "classify.h"

int classify_packet(const void *frame, int len, struct pkt_info *info)
{
	const struct ethhdr *eth;
	/*
	 * __packed__ on the pointer tells the compiler the target may be
	 * unaligned.  On ARM this forces byte-byte-byte loads (ldrb)
	 * instead of word loads (ldr/ldm), avoiding alignment faults
	 * without the overhead of a full-struct memcpy.
	 */
	const struct iphdr __attribute__((__packed__)) *iph;
	const struct tcphdr __attribute__((__packed__)) *tcph;
	int eth_hdr_len = 14;
	uint16_t ethertype;

	memset(info, 0, sizeof(*info));

	if (len < 14)
		return PKT_NON_TCP;

	eth = frame;

	memcpy(info->smac, eth->h_source, 6);
	memcpy(info->dmac, eth->h_dest, 6);
	info->has_vlan = 0;
	ethertype = ntohs(eth->h_proto);

	if (ethertype == 0x8100 || ethertype == 0x88a8) {
		if (len < 18)
			return PKT_NON_TCP;
		info->has_vlan = 1;
		info->vlan_tpid = ethertype;
		info->vlan_tci = ntohs(*(uint16_t *)((char *)frame + 14));
		ethertype = ntohs(*(uint16_t *)((char *)frame + 16));
		eth_hdr_len = 18;
	}

	info->ethertype = ethertype;
	info->is_syn = 0;

	if (ethertype == ETH_P_ARP) {
		info->pkt_type = PKT_ARP;
		return PKT_ARP;
	}

	if (ethertype != ETH_P_IP) {
		info->pkt_type = PKT_NON_TCP;
		return PKT_NON_TCP;
	}

	if (len < eth_hdr_len + (int)sizeof(*iph)) {
		info->pkt_type = PKT_NON_TCP;
		return PKT_NON_TCP;
	}

	iph = (const void *)((const char *)frame + eth_hdr_len);

	if (iph->version != 4 || iph->ihl < 5) {
		info->pkt_type = PKT_NON_TCP;
		return PKT_NON_TCP;
	}

	info->tuple.src_ip = iph->saddr;
	info->tuple.dst_ip = iph->daddr;
	info->tuple.protocol = iph->protocol;
	info->l3_offset = eth_hdr_len;

	if (iph->protocol != IPPROTO_TCP) {
		info->pkt_type = PKT_NON_TCP;
		return PKT_NON_TCP;
	}

	if (len < eth_hdr_len + iph->ihl * 4 + (int)sizeof(*tcph)) {
		info->pkt_type = PKT_NON_TCP;
		return PKT_NON_TCP;
	}

	tcph = (const void *)((const char *)frame + eth_hdr_len +
			      iph->ihl * 4);

	info->tuple.src_port = tcph->source;
	info->tuple.dst_port = tcph->dest;
	info->l4_offset = eth_hdr_len + iph->ihl * 4;
	info->pkt_type = PKT_TCP;
	info->is_syn = (tcph->syn && !tcph->ack);

	return PKT_TCP;
}
