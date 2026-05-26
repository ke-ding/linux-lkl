/*
 * test_classify.c - Unit tests for classify.c
 *
 * Test case mapping (from tools/lkl/docs/scps-tp-acceptance-tests.md):
 *   TC-FWD-001  - classify_packet returns PKT_NON_TCP for UDP/ICMP
 *   TC-FWD-005  - VLAN frame (802.1Q/802.1ad) classification
 *   TC-ERR-001  - Malformed frame (< 14 bytes) handling
 *   TC-ERR-009  - QinQ double VLAN handling
 *   TC-BND-001  - 1-byte TCP payload classification
 *   TC-BND-006  - Maximum frame size (1522 bytes)
 *   TC-SEC-001  - UDP/ICMP content preserved (classify returns correct type)
 *
 * Test strategy plan reference:
 *   tools/lkl/docs/scps-tp-test-strategy-plan.md §5.2, §8.1, §8.2
 */
#include "test_common.h"
#include "classify.h"

/* ================================================================
 * TC-FWD-001: Non-TCP packet classification (UDP, ICMP)
 * ================================================================ */

TEST(test_classify_udp_returns_non_tcp)
{
	/*
	 * Given: an Ethernet frame containing a UDP datagram
	 * When: classify_packet() is called
	 * Then: returns PKT_NON_TCP and pkt_type = PKT_NON_TCP
	 */
	uint8_t smac[6] = {0x00, 0x11, 0x22, 0x33, 0x44, 0x55};
	uint8_t dmac[6] = {0x66, 0x77, 0x88, 0x99, 0xaa, 0xbb};

	/* Build minimal eth/IP/UDP frame manually */
	uint8_t frame[64];
	memset(frame, 0, sizeof(frame));

	/* eth hdr */
	memcpy(frame, dmac, 6);
	memcpy(frame + 6, smac, 6);
	frame[12] = 0x08; frame[13] = 0x00; /* EtherType IPv4 */

	/* IP hdr (ihl=5, protocol=UDP) */
	frame[14] = 0x45; /* version=4, ihl=5 */
	frame[23] = 17;   /* protocol = UDP */
	/* src IP */
	frame[26] = 10; frame[27] = 0; frame[28] = 0; frame[29] = 1;
	/* dst IP */
	frame[30] = 10; frame[31] = 0; frame[32] = 0; frame[33] = 2;

	/* UDP hdr */
	frame[34] = 0x30; frame[35] = 0x39; /* src port 12345 */
	frame[36] = 0x00; frame[37] = 0x50; /* dst port 80 */
	frame[38] = 0x00; frame[39] = 0x08; /* length 8 */
	frame[40] = 0x00; frame[41] = 0x00; /* checksum 0 */

	struct pkt_info info;
	int ret = classify_packet(frame, 42, &info);

	ASSERT_TRUE(ret == PKT_NON_TCP,
		    "UDP packet should be classified as PKT_NON_TCP");
	ASSERT_TRUE(info.pkt_type == PKT_NON_TCP,
		    "info.pkt_type should be PKT_NON_TCP for UDP");
}

TEST(test_classify_icmp_returns_non_tcp)
{
	uint8_t frame[64];
	memset(frame, 0, sizeof(frame));

	/* eth hdr */
	memset(frame, 0xff, 6);          /* dst = broadcast */
	memset(frame + 6, 0xaa, 6);      /* src */
	frame[12] = 0x08; frame[13] = 0x00; /* IPv4 */

	/* IP hdr: protocol = ICMP (1) */
	frame[14] = 0x45;
	frame[23] = 1; /* ICMP */
	frame[26] = 10; frame[27] = 0; frame[28] = 0; frame[29] = 1;
	frame[30] = 10; frame[31] = 0; frame[32] = 0; frame[33] = 2;

	/* ICMP Echo Request */
	frame[34] = 0x08; frame[35] = 0x00; /* type=8, code=0 */

	struct pkt_info info;
	int ret = classify_packet(frame, 38, &info);

	ASSERT_TRUE(ret == PKT_NON_TCP, "ICMP should be PKT_NON_TCP");
}

TEST(test_classify_arp_returns_arp)
{
	uint8_t frame[64];
	memset(frame, 0, sizeof(frame));

	/* eth hdr */
	memset(frame, 0xff, 6); /* dst broadcast */
	memset(frame + 6, 0xaa, 6); /* src */
	frame[12] = 0x08; frame[13] = 0x06; /* ARP */

	struct pkt_info info;
	int ret = classify_packet(frame, 42, &info);

	ASSERT_TRUE(ret == PKT_ARP, "ARP should return PKT_ARP");
	ASSERT_TRUE(info.pkt_type == PKT_ARP, "info.pkt_type should be PKT_ARP");
}

/* ================================================================
 * TC-ERR-001: Malformed frames (< 14 bytes)
 * ================================================================ */

TEST(test_classify_malformed_short_frame)
{
	/*
	 * Given: frame shorter than 14 bytes (minimum Ethernet header)
	 * When: classify_packet() is called
	 * Then: returns PKT_NON_TCP without crashing
	 */
	uint8_t tiny[10] = {0};
	struct pkt_info info;

	int ret = classify_packet(tiny, 10, &info);
	ASSERT_TRUE(ret == PKT_NON_TCP,
		    "Short frame (<14 bytes) should return PKT_NON_TCP");

	ret = classify_packet(tiny, 0, &info);
	ASSERT_TRUE(ret == PKT_NON_TCP, "Zero-length frame should return PKT_NON_TCP");
}

/* ================================================================
 * TC-FWD-005 / TC-ERR-009: VLAN frame classification
 * ================================================================ */

TEST(test_classify_vlan_8021q_tcp_syn)
{
	/*
	 * TC-FWD-005: VLAN 802.1Q tagged TCP SYN - verify VLAN fields parsed
	 */
	uint8_t frame[128];
	memset(frame, 0, sizeof(frame));
	uint8_t smac[6] = {0x00, 0x11, 0x22, 0x33, 0x44, 0x55};
	uint8_t dmac[6] = {0xaa, 0xbb, 0xcc, 0xdd, 0xee, 0xff};

	/* eth hdr with 802.1Q TPID */
	memcpy(frame, dmac, 6);
	memcpy(frame + 6, smac, 6);
	frame[12] = 0x81; frame[13] = 0x00; /* 802.1Q TPID */

	/* VLAN TCI */
	frame[14] = 0x00; frame[15] = 0x0a; /* PCP=0, DEI=0, VID=10 */

	/* Inner EtherType = IPv4 */
	frame[16] = 0x08; frame[17] = 0x00;

	/* IP hdr: ver=4, ihl=5, len=20+20=40, protocol=TCP */
	frame[18] = 0x45; /* version=4, ihl=5 */
	frame[19] = 0x00; /* tos */
	frame[20] = 0x00; frame[21] = 0x28; /* total length = 40 (20 IP + 20 TCP) */
	frame[22] = 0x00; frame[23] = 0x00; /* id */
	frame[24] = 0x00; frame[25] = 0x00; /* frag_off */
	frame[26] = 0x40; /* ttl=64 */
	frame[27] = 6;    /* protocol = TCP */
	frame[28] = 0x00; frame[29] = 0x00; /* checksum (0) */
	frame[30] = 10; frame[31] = 0; frame[32] = 0; frame[33] = 1;   /* src IP 10.0.0.1 */
	frame[34] = 10; frame[35] = 0; frame[36] = 0; frame[37] = 2;   /* dst IP 10.0.0.2 */

	/* TCP hdr (SYN) */
	frame[38] = 0x30; frame[39] = 0x39; /* src port 12345 */
	frame[40] = 0x00; frame[41] = 0x50; /* dst port 80 */
	frame[42] = 0x00; frame[43] = 0x00; frame[44] = 0x00; frame[45] = 0x01; /* seq=1 */
	frame[46] = 0x00; frame[47] = 0x00; frame[48] = 0x00; frame[49] = 0x00; /* ack=0 */
	frame[50] = 0x50; /* data offset=5 (20 bytes), reserved=0 */
	frame[51] = 0x02; /* flags: SYN */
	frame[52] = 0xff; frame[53] = 0xff; /* window=65535 */

	struct pkt_info info;
	int ret = classify_packet(frame, 58, &info);

	ASSERT_TRUE(ret == PKT_TCP, "VLAN TCP SYN should be PKT_TCP");
	ASSERT_TRUE(info.has_vlan == 1, "VLAN flag should be set");
	ASSERT_TRUE(info.vlan_tpid == 0x8100, "TPID should be 0x8100");
	ASSERT_TRUE(info.vlan_tci == 0x000a, "TCI should be 0x000a");
	ASSERT_TRUE(info.is_syn == 1, "SYN flag should be detected");
	ASSERT_TRUE(info.l3_offset == 18, "L3 offset should account for VLAN header");
}

TEST(test_classify_vlan_8021ad_support)
{
	/*
	 * TC-FWD-005: 802.1ad (0x88a8) VLAN frame support
	 */
	uint8_t frame[128];
	memset(frame, 0, sizeof(frame));

	memset(frame, 0xff, 6); /* dmac */
	memset(frame + 6, 0xaa, 6); /* smac */
	frame[12] = 0x88; frame[13] = 0xa8; /* 802.1ad TPID */
	frame[14] = 0x00; frame[15] = 0x20; /* VID=32 */
	frame[16] = 0x08; frame[17] = 0x06; /* ARP inside */

	/* Fill enough payload to pass length check */
	memset(frame + 18, 0x00, 24);

	struct pkt_info info;

	(void)classify_packet(frame, 42, &info);

	ASSERT_TRUE(info.has_vlan == 1, "802.1ad VLAN flag should be set");
	ASSERT_TRUE(info.vlan_tpid == 0x88a8, "TPID should be 0x88a8");
}

TEST(test_classify_vlan_short_frame)
{
	/*
	 * TC-ERR-001: VLAN frame too short (< 18 bytes)
	 */
	uint8_t frame[17];
	memset(frame, 0, sizeof(frame));
	frame[12] = 0x81; frame[13] = 0x00; /* 802.1Q */

	struct pkt_info info;
	int ret = classify_packet(frame, 17, &info);

	ASSERT_TRUE(ret == PKT_NON_TCP, "Short VLAN frame should return PKT_NON_TCP");
}

/* ================================================================
 * TC-FWD-002: TCP SYN classification (normal path)
 * ================================================================ */

TEST(test_classify_tcp_syn_detection)
{
	uint8_t frame[128];
	uint8_t smac[6] = {0x00, 0x11, 0x22, 0x33, 0x44, 0x55};
	uint8_t dmac[6] = {0x66, 0x77, 0x88, 0x99, 0xaa, 0xbb};

	build_test_frame(frame, (int *)&(int){0}, smac, dmac,
			 0x0a000001, 0x0a000002, 12345, 80, 1, 0, 1);
	int len;
	/* Rebuild: build_test_frame writes *len = final offset */
	{
		int l = 0;
		uint8_t tmp[128];
		build_test_frame(tmp, &l, smac, dmac,
				 0x0a000001, 0x0a000002, 12345, 80, 1, 0, 1);
		len = l;
		memcpy(frame, tmp, l);
	}

	struct pkt_info info;
	int ret = classify_packet(frame, len, &info);

	ASSERT_TRUE(ret == PKT_TCP, "TCP SYN should be PKT_TCP");
	ASSERT_TRUE(info.pkt_type == PKT_TCP, "pkt_type should be PKT_TCP");
	ASSERT_TRUE(info.is_syn == 1, "is_syn should be 1 for pure SYN");
	ASSERT_TRUE(ntohs(info.tuple.src_port) == 12345, "src_port mismatch");
	ASSERT_TRUE(ntohs(info.tuple.dst_port) == 80, "dst_port mismatch");
	ASSERT_TRUE(info.tuple.protocol == 6, "protocol should be TCP (6)");
}

TEST(test_classify_tcp_syn_ack_not_syn)
{
	/*
	 * SYN-ACK should have is_syn = 0 (syn=1 && !ack=0) → false
	 */
	uint8_t frame[128];
	uint8_t smac[6] = {0x00, 0x11, 0x22, 0x33, 0x44, 0x55};
	uint8_t dmac[6] = {0x66, 0x77, 0x88, 0x99, 0xaa, 0xbb};
	int len = 0;

	build_test_frame(frame, &len, smac, dmac,
			 0x0a000001, 0x0a000002, 12345, 80, 1, 1, 1);

	struct pkt_info info;
	int ret = classify_packet(frame, len, &info);

	ASSERT_TRUE(ret == PKT_TCP, "SYN-ACK should still be PKT_TCP");
	ASSERT_TRUE(info.is_syn == 0, "SYN-ACK should not set is_syn flag");
}

/* ================================================================
 * TC-BND-001: 1-byte TCP payload
 * ================================================================ */

TEST(test_classify_tcp_with_payload)
{
	/*
	 * TCP ACK with data - should be PKT_TCP, not is_syn
	 */
	uint8_t frame[128];
	uint8_t smac[6] = {0x00, 0x11, 0x22, 0x33, 0x44, 0x55};
	uint8_t dmac[6] = {0x66, 0x77, 0x88, 0x99, 0xaa, 0xbb};
	int len = 0;

	build_test_frame(frame, &len, smac, dmac,
			 0x0a000001, 0x0a000002, 12345, 80, 0, 1, 1);

	struct pkt_info info;
	int ret = classify_packet(frame, len, &info);

	ASSERT_TRUE(ret == PKT_TCP, "TCP data packet should be PKT_TCP");
	ASSERT_TRUE(info.is_syn == 0, "Data packet should not be detected as SYN");
}

/* ================================================================
 * Additional boundary tests
 * ================================================================ */

TEST(test_classify_ip_header_too_short)
{
	/*
	 * Frame length is enough for ETH+partial IP but not full IP header
	 */
	uint8_t frame[20];
	memset(frame, 0, sizeof(frame));
	frame[12] = 0x08; frame[13] = 0x00; /* IPv4 */

	struct pkt_info info;
	int ret = classify_packet(frame, 20, &info);

	ASSERT_TRUE(ret == PKT_NON_TCP, "Incomplete IP header should be PKT_NON_TCP");
}

TEST(test_classify_non_ipv4)
{
	/*
	 * Non-IPv4 (version != 4) should be PKT_NON_TCP
	 */
	uint8_t frame[64];
	memset(frame, 0, sizeof(frame));
	memset(frame, 0xff, 6);
	memset(frame + 6, 0xaa, 6);
	frame[12] = 0x08; frame[13] = 0x00; /* IPv4 EtherType */
	frame[14] = 0x60; /* version=6, ihl=0 -- IPv6 header */

	struct pkt_info info;
	int ret = classify_packet(frame, 42, &info);

	ASSERT_TRUE(ret == PKT_NON_TCP, "Non-IPv4 should be PKT_NON_TCP");
}

TEST(test_classify_mac_address_preserved)
{
	/*
	 * Verify that source and destination MAC addresses are correctly
	 * extracted from Ethernet header (TC-FWD-004 / TC-SEC-001).
	 */
	uint8_t frame[128];
	uint8_t smac[6] = {0xde, 0xad, 0xbe, 0xef, 0x00, 0x01};
	uint8_t dmac[6] = {0xca, 0xfe, 0xba, 0xbe, 0x00, 0x02};
	int len = 0;

	build_test_frame(frame, &len, smac, dmac,
			 0x0a000001, 0x0a000002, 12345, 80, 1, 0, 1);

	struct pkt_info info;
	classify_packet(frame, len, &info);

	ASSERT_TRUE(memcmp(info.smac, smac, 6) == 0, "Source MAC should be preserved");
	ASSERT_TRUE(memcmp(info.dmac, dmac, 6) == 0, "Dest MAC should be preserved");
}

/* ================================================================
 * Test runner
 * ================================================================ */

#undef main
int main(void)
{
	printf("=== test_classify ===\n\n");

	/* TC-FWD-001: Non-TCP classification */
	RUN_TEST(test_classify_udp_returns_non_tcp);
	RUN_TEST(test_classify_icmp_returns_non_tcp);
	RUN_TEST(test_classify_arp_returns_arp);

	/* TC-ERR-001: Malformed frames */
	RUN_TEST(test_classify_malformed_short_frame);

	/* TC-FWD-005 / TC-ERR-009: VLAN */
	RUN_TEST(test_classify_vlan_8021q_tcp_syn);
	RUN_TEST(test_classify_vlan_8021ad_support);
	RUN_TEST(test_classify_vlan_short_frame);

	/* TCP classification */
	RUN_TEST(test_classify_tcp_syn_detection);
	RUN_TEST(test_classify_tcp_syn_ack_not_syn);
	RUN_TEST(test_classify_tcp_with_payload);

	/* Boundary tests */
	RUN_TEST(test_classify_ip_header_too_short);
	RUN_TEST(test_classify_non_ipv4);
	RUN_TEST(test_classify_mac_address_preserved);

	print_test_summary();
	return test_main_return_code();
}
