#ifndef IPACC_CLASSIFY_H
#define IPACC_CLASSIFY_H

#include <stdint.h>

#define PKT_TCP		0
#define PKT_NON_TCP	1
#define PKT_ARP		2

struct five_tuple {
	uint32_t  src_ip;
	uint32_t  dst_ip;
	uint16_t  src_port;
	uint16_t  dst_port;
	uint8_t   protocol;
	uint8_t   reserved;
};

struct pkt_info {
	int		 pkt_type;
	int		 l3_offset;
	int		 l4_offset;
	struct five_tuple tuple;
	uint8_t		 smac[6];
	uint8_t		 dmac[6];
	uint16_t	 ethertype;
	int		 has_vlan;
	uint16_t	 vlan_tpid;
	uint16_t	 vlan_tci;
	int		 is_syn;
};

int classify_packet(const void *frame, int len, struct pkt_info *info);

#endif /* IPACC_CLASSIFY_H */
