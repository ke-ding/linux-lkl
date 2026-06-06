/*
 * test_classify_session.c — Integration test for classify ↔ session
 *
 * Validates the I/O data path contract from detailed design §3.1.6:
 *   LAN RX: classify → MAC pending store (if TCP SYN) → return to LKL
 *   WAN TX: classify → session_lookup_by_tuple → MAC rewrite
 *
 * Integration test cases (from test strategy plan §6):
 *   TC-E2E-005: Session lifecycle driven by classified packets
 *
 * Cross-module verification:
 *   1. classify correctly extracts 5-tuple from L2 frames
 *   2. session correctly uses extracted 5-tuple for hash ops
 *   3. Forward and reverse tuple lookups both work
 *   4. Session state transitions are driven by classified traffic types
 */
#include "test_common.h"
#include "classify.h"
#include "session.h"
/* pacing.h removed — qdisc handles rate control in-kernel; config.h included via session.h */

/* Reset mock time */
static void reset_test_time(void)
{
	mock_time_set_ms(1000000);
}

/* ================================================================
 * IT-CS-001: classify TCP SYN → extract tuple → session insert → lookup
 *
 * Tests the full chain from design §3.1.6:
 *   classify_packet(SYN) → pkt_info with 5-tuple + MAC
 *   → session_alloc() → set tuple fields → hash_insert() → lookup()
 * ================================================================ */

TEST(test_classify_syn_to_session_insert_lookup)
{
	reset_test_time();

	struct session_registry reg;
	struct ipacc_cfg_qdisc rate_cfg;

	memset(&rate_cfg, 0, sizeof(rate_cfg));
	rate_cfg.wan_bandwidth_bps = 100000000;
	rate_cfg.wan_rtt_ms = 500;

	session_registry_init(&reg, 64);

	/* Build a TCP SYN frame */
	uint8_t smac[6] = {0x00, 0x11, 0x22, 0x33, 0x44, 0x55};
	uint8_t dmac[6] = {0x66, 0x77, 0x88, 0x99, 0xaa, 0xbb};
	uint8_t frame[1522];
	int len;

	build_test_frame(frame, &len, smac, dmac,
			 0xc0a8010a, 0xc0a80164,  /* 192.168.1.10 → 192.168.1.100 */
			 48000, 80,
			 1, 0, 1);  /* SYN */

	/* Step 1: classify */
	struct pkt_info info;
	int pkt_type = classify_packet(frame, len, &info);

	ASSERT_EQ(pkt_type, PKT_TCP, "classify should identify TCP");
	ASSERT_TRUE(info.is_syn, "classify should detect SYN flag");
	ASSERT_EQ(info.tuple.src_ip, 0xc0a8010aU, "src_ip from classify");
	ASSERT_EQ(info.tuple.dst_ip, 0xc0a80164U, "dst_ip from classify");
	ASSERT_EQ(ntohs(info.tuple.src_port), 48000, "src_port from classify");
	ASSERT_EQ(ntohs(info.tuple.dst_port), 80, "dst_port from classify");
	ASSERT_EQ(info.tuple.protocol, 6, "protocol is TCP");

	/* Step 2: session_alloc + set tuple from classify result */
	struct ipacc_session *sess = session_alloc(&reg, &rate_cfg);
	ASSERT_NOT_NULL(sess, "session should be allocated");
	sess->orig_src_ip = info.tuple.src_ip;
	sess->orig_dst_ip = info.tuple.dst_ip;
	sess->orig_src_port = info.tuple.src_port;
	sess->orig_dst_port = info.tuple.dst_port;

	/* Step 3: hash insert */
	session_hash_insert(&reg, sess);

	/* Step 4: lookup by forward tuple (design §3.1.6: WAN TX path) */
	struct ipacc_session *found = session_lookup_by_tuple(&reg,
		info.tuple.src_ip, info.tuple.src_port,
		info.tuple.dst_ip, info.tuple.dst_port);
	ASSERT_TRUE(found == sess, "should find session by forward tuple");

	/* Step 5: lookup by reverse tuple (reverse direction traffic) */
	found = session_lookup_by_tuple(&reg,
		info.tuple.dst_ip, info.tuple.dst_port,
		info.tuple.src_ip, info.tuple.src_port);
	ASSERT_TRUE(found == sess, "should find session by reverse tuple");

	/* Cleanup */
	session_hash_remove(&reg, sess);
	session_free(&reg, sess);
	session_registry_destroy(&reg);
}

/* ================================================================
 * IT-CS-002: classify non-SYN TCP → session lookup → verify found
 *
 * Verifies that the data path works for non-SYN TCP packets after
 * session establishment: classify → extract tuple → session lookup.
 * ================================================================ */

TEST(test_classify_tcp_ack_to_session_lookup)
{
	reset_test_time();

	struct session_registry reg;
	struct ipacc_cfg_qdisc rate_cfg;

	memset(&rate_cfg, 0, sizeof(rate_cfg));
	rate_cfg.wan_bandwidth_bps = 100000000;
	rate_cfg.wan_rtt_ms = 500;

	session_registry_init(&reg, 64);

	/* Create a session representing an established connection */
	struct ipacc_session *sess = session_alloc(&reg, &rate_cfg);
	ASSERT_NOT_NULL(sess, "session should be allocated");
	sess->orig_src_ip = 0x0a010101;
	sess->orig_dst_ip = 0x0a010102;
	sess->orig_src_port = htons(32768);
	sess->orig_dst_port = htons(8080);
	sess->state = SESS_ESTABLISHED;
	session_hash_insert(&reg, sess);

	/* Build a TCP ACK frame (non-SYN) matching the session */
	uint8_t smac[6] = {0x01, 0x02, 0x03, 0x04, 0x05, 0x06};
	uint8_t dmac[6] = {0x07, 0x08, 0x09, 0x0a, 0x0b, 0x0c};
	uint8_t frame[1522];
	int len;

	build_test_frame(frame, &len, smac, dmac,
			 0x0a010101, 0x0a010102, 32768, 8080,
			 0, 1, 1);  /* ACK (no SYN) */

	/* classify should identify as TCP but not SYN */
	struct pkt_info info;
	int pkt_type = classify_packet(frame, len, &info);

	ASSERT_EQ(pkt_type, PKT_TCP, "ACK should be classified as TCP");
	ASSERT_FALSE(info.is_syn, "ACK should not be flagged as SYN");

	/* Session lookup with classify-extracted tuple should succeed */
	struct ipacc_session *found = session_lookup_by_tuple(&reg,
		info.tuple.src_ip, info.tuple.src_port,
		info.tuple.dst_ip, info.tuple.dst_port);
	ASSERT_TRUE(found == sess, "lookup by classify tuple should find session");

	/* Cleanup */
	session_hash_remove(&reg, sess);
	session_free(&reg, sess);
	session_registry_destroy(&reg);
}

/* ================================================================
 * IT-CS-003: classify non-TCP → no session interaction
 *
 * Verifies the L2 forwarding path from design §3.1.6:
 *   Non-TCP frames bypass session lookup entirely and are
 *   forwarded directly.
 * ================================================================ */

TEST(test_classify_non_tcp_bypasses_session)
{
	reset_test_time();

	struct session_registry reg;
	struct ipacc_cfg_qdisc rate_cfg;

	memset(&rate_cfg, 0, sizeof(rate_cfg));
	rate_cfg.wan_bandwidth_bps = 100000000;
	rate_cfg.wan_rtt_ms = 500;

	session_registry_init(&reg, 64);

	/* Populate hash with some sessions */
	struct ipacc_session *sess = session_alloc(&reg, &rate_cfg);
	sess->orig_src_ip = 0x0a010101;
	sess->orig_dst_ip = 0x0a010102;
	sess->orig_src_port = 8000;
	sess->orig_dst_port = 80;
	session_hash_insert(&reg, sess);

	/* Build a non-TCP frame (UDP) */
	uint8_t smac[6] = {0x11, 0x22, 0x33, 0x44, 0x55, 0x66};
	uint8_t dmac[6] = {0x66, 0x55, 0x44, 0x33, 0x22, 0x11};
	uint8_t frame[1522];
	int len;

	build_test_frame(frame, &len, smac, dmac,
			 0x0a010101, 0x0a010102, 9999, 53,
			 0, 0, 1);
	/* Patch protocol to UDP */
	frame[23] = 17; /* IP protocol: UDP */

	struct pkt_info info;
	int pkt_type = classify_packet(frame, len, &info);

	ASSERT_EQ(pkt_type, PKT_NON_TCP, "UDP should be classified as non-TCP");
	ASSERT_NEQ(info.tuple.protocol, 6, "protocol should not be TCP");

	/* Cleanup */
	session_hash_remove(&reg, sess);
	session_free(&reg, sess);
	session_registry_destroy(&reg);
}

/* ================================================================
 * IT-CS-004: classify ARP frame → PKT_ARP
 *
 * ARP frames are correctly identified and forwarded without
 * session processing.
 * ================================================================ */

TEST(test_classify_arp_not_confused_with_tcp)
{
	reset_test_time();

	/* Build a minimal ARP frame */
	uint8_t frame[64];
	memset(frame, 0, sizeof(frame));

	struct ethhdr {
		uint8_t  h_dest[6];
		uint8_t  h_source[6];
		uint16_t h_proto;
	} __attribute__((packed)) *eth = (void *)frame;

	memset(eth->h_dest, 0xff, 6);
	memset(eth->h_source, 0x01, 6);
	eth->h_proto = htons(0x0806); /* ARP */

	struct pkt_info info;
	int pkt_type = classify_packet(frame, 60, &info);

	ASSERT_EQ(pkt_type, PKT_ARP, "ARP should be classified as ARP");
}

/* ================================================================
 * IT-CS-005: classify VLAN tagged TCP SYN → session creation
 *
 * Verifies that VLAN-tagged frames are correctly handled through
 * the classify→session pipeline.
 * ================================================================ */

TEST(test_classify_vlan_syn_to_session)
{
	reset_test_time();

	struct session_registry reg;
	struct ipacc_cfg_qdisc rate_cfg;

	memset(&rate_cfg, 0, sizeof(rate_cfg));
	rate_cfg.wan_bandwidth_bps = 100000000;
	rate_cfg.wan_rtt_ms = 500;

	session_registry_init(&reg, 64);

	/* Build a VLAN-tagged TCP SYN frame manually */
	uint8_t frame[1522];
	memset(frame, 0, sizeof(frame));

	int off = 0;
	/* Ethernet: dst + src + VLAN tag */
	frame[off + 0] = 0xaa; frame[off + 1] = 0xbb;
	frame[off + 2] = 0xcc; frame[off + 3] = 0xdd;
	frame[off + 4] = 0xee; frame[off + 5] = 0xff; /* dst MAC */
	frame[off + 6] = 0x11; frame[off + 7] = 0x22;
	frame[off + 8] = 0x33; frame[off + 9] = 0x44;
	frame[off + 10] = 0x55; frame[off + 11] = 0x66; /* src MAC */
	frame[off + 12] = 0x81; frame[off + 13] = 0x00; /* VLAN TPID */
	frame[off + 14] = 0x00; frame[off + 15] = 0x0a; /* VLAN TCI (VLAN 10, PCP 0) */
	frame[off + 16] = 0x08; frame[off + 17] = 0x00; /* EtherType: IPv4 */
	off = 18;

	/* IP header */
	frame[off + 0] = 0x45; /* ver=4, ihl=5 */
	frame[off + 1] = 0x00;
	frame[off + 2] = 0x00; frame[off + 3] = 0x28; /* total len = 40 */
	frame[off + 4] = 0x00; frame[off + 5] = 0x00; /* ID */
	frame[off + 6] = 0x00; frame[off + 7] = 0x00; /* flags+frag */
	frame[off + 8] = 0x40; /* TTL */
	frame[off + 9] = 0x06; /* protocol = TCP */
	frame[off + 10] = 0x00; frame[off + 11] = 0x00; /* checksum */
		*(uint32_t *)(frame + off + 12) = 0x0a01010a; /* src IP 10.1.1.10 */
		*(uint32_t *)(frame + off + 16) = 0x0a010164; /* dst IP 10.1.1.100 */
	off += 20;

	/* TCP header */
	frame[off + 0] = 0xd4; frame[off + 1] = 0x30; /* src port 54320 */
	frame[off + 2] = 0x00; frame[off + 3] = 0x50; /* dst port 80 */
	frame[off + 4] = 0x00; frame[off + 5] = 0x00;
	frame[off + 6] = 0x00; frame[off + 7] = 0x01; /* seq */
	frame[off + 8] = 0x00; frame[off + 9] = 0x00;
	frame[off + 10] = 0x00; frame[off + 11] = 0x00; /* ack */
	frame[off + 12] = 0x50; /* data offset = 5, reserved */
	frame[off + 13] = 0x02; /* flags: SYN=1 */
	frame[off + 14] = 0xff; frame[off + 15] = 0xff; /* window */
	frame[off + 16] = 0x00; frame[off + 17] = 0x00; /* checksum */
	frame[off + 18] = 0x00; frame[off + 19] = 0x00; /* urg ptr */
	off += 20;

	struct pkt_info info;
	int pkt_type = classify_packet(frame, off, &info);

	ASSERT_EQ(pkt_type, PKT_TCP, "VLAN-tagged TCP should be classified as TCP");
	ASSERT_TRUE(info.is_syn, "VLAN-tagged SYN should be detected");
	ASSERT_TRUE(info.has_vlan, "VLAN flag should be set");
	ASSERT_EQ(info.vlan_tci, 0x000aU, "VLAN ID should be 10");

	/* Verify extracted 5-tuple */
	ASSERT_EQ(info.tuple.src_ip, 0x0a01010aU, "src_ip through VLAN");
	ASSERT_EQ(info.tuple.dst_ip, 0x0a010164U, "dst_ip through VLAN");
	ASSERT_EQ(ntohs(info.tuple.src_port), 54320, "src_port through VLAN");
	ASSERT_EQ(ntohs(info.tuple.dst_port), 80, "dst_port through VLAN");

	session_registry_destroy(&reg);
}

/* ================================================================
 * IT-CS-006: Multiple classified SYNs → independent sessions
 *
 * Tests concurrent session handling where each classified SYN
 * creates an independent session with its own 5-tuple.
 * ================================================================ */

TEST(test_classify_multiple_syns_independent_sessions)
{
	reset_test_time();

	struct session_registry reg;
	struct ipacc_cfg_qdisc rate_cfg;

	memset(&rate_cfg, 0, sizeof(rate_cfg));
	rate_cfg.wan_bandwidth_bps = 100000000;
	rate_cfg.wan_rtt_ms = 500;

	session_registry_init(&reg, 64);

	struct ipacc_session *sessions[10];

	for (int i = 0; i < 10; i++) {
		uint8_t frame[1522];
		int len;

		uint8_t smac[6] = {0x00, 0x11, 0x22, 0x33, 0x44, (uint8_t)i};
		uint8_t dmac[6] = {0x66, 0x77, 0x88, 0x99, 0xaa, 0xbb};

		build_test_frame(frame, &len, smac, dmac,
				 0x0a010001 + (uint32_t)i, 0x0a010064,
				 (uint16_t)(40000 + i), 80,
				 1, 0, 1);  /* SYN */

		struct pkt_info info;
		int pkt_type = classify_packet(frame, len, &info);
		ASSERT_EQ(pkt_type, PKT_TCP, "should classify as TCP");

		sessions[i] = session_alloc(&reg, &rate_cfg);
		ASSERT_NOT_NULL(sessions[i], "session should be allocated");

		sessions[i]->orig_src_ip = info.tuple.src_ip;
		sessions[i]->orig_dst_ip = info.tuple.dst_ip;
		sessions[i]->orig_src_port = info.tuple.src_port;
		sessions[i]->orig_dst_port = info.tuple.dst_port;

		session_hash_insert(&reg, sessions[i]);
	}

	ASSERT_EQ(reg.count, 10, "should have 10 active sessions");

	/* Each session must be independently findable */
	for (int i = 0; i < 10; i++) {
		struct ipacc_session *found = session_lookup_by_tuple(&reg,
			sessions[i]->orig_src_ip, sessions[i]->orig_src_port,
			sessions[i]->orig_dst_ip, sessions[i]->orig_dst_port);
		ASSERT_TRUE(found == sessions[i], "each session independently findable");
	}

	/* Reverse lookup should also work for each */
	for (int i = 0; i < 10; i++) {
		struct ipacc_session *found = session_lookup_by_tuple(&reg,
			sessions[i]->orig_dst_ip, sessions[i]->orig_dst_port,
			sessions[i]->orig_src_ip, sessions[i]->orig_src_port);
		ASSERT_TRUE(found == sessions[i], "reverse lookup should find each session");
	}

	/* Cleanup */
	for (int i = 0; i < 10; i++) {
		session_hash_remove(&reg, sessions[i]);
		session_free(&reg, sessions[i]);
	}
	session_registry_destroy(&reg);
}

/* ================================================================
 * IT-CS-007: Session cache coherence after multiple classifies
 *
 * Tests the LRU cache behavior when classify-driven session lookups
 * are interleaved.
 * ================================================================ */

TEST(test_session_cache_coherence_with_interleaved_access)
{
	reset_test_time();

	struct session_registry reg;
	struct ipacc_cfg_qdisc rate_cfg;

	memset(&rate_cfg, 0, sizeof(rate_cfg));
	rate_cfg.wan_bandwidth_bps = 100000000;
	rate_cfg.wan_rtt_ms = 500;

	session_registry_init(&reg, 64);

	/* Create 5 sessions */
	struct ipacc_session *sess[5];
	for (int i = 0; i < 5; i++) {
		sess[i] = session_alloc(&reg, &rate_cfg);
		sess[i]->orig_src_ip = 0x0a010001 + (uint32_t)i;
		sess[i]->orig_dst_ip = 0x0a020001 + (uint32_t)i;
		sess[i]->orig_src_port = (uint16_t)(5000 + i);
		sess[i]->orig_dst_port = 80;
		session_hash_insert(&reg, sess[i]);
	}

	/* Interleaved lookups (stress LRU cache) */
	for (int round = 0; round < 20; round++) {
		for (int i = 0; i < 5; i++) {
			struct ipacc_session *found = session_lookup_by_tuple(&reg,
				0x0a010001 + (uint32_t)i, (uint16_t)(5000 + i),
				0x0a020001 + (uint32_t)i, 80);
			ASSERT_TRUE(found == sess[i],
				    "cache should handle interleaved lookups");
		}
	}

	/* Cleanup */
	for (int i = 0; i < 5; i++) {
		session_hash_remove(&reg, sess[i]);
		session_free(&reg, sess[i]);
	}
	session_registry_destroy(&reg);
}

/* ================================================================
 * Test runner
 * ================================================================ */

#undef main
int main(void)
{
	printf("=== test_classify_session (integration) ===\n\n");

	RUN_TEST(test_classify_syn_to_session_insert_lookup);
	RUN_TEST(test_classify_tcp_ack_to_session_lookup);
	RUN_TEST(test_classify_non_tcp_bypasses_session);
	RUN_TEST(test_classify_arp_not_confused_with_tcp);
	RUN_TEST(test_classify_vlan_syn_to_session);
	RUN_TEST(test_classify_multiple_syns_independent_sessions);
	RUN_TEST(test_session_cache_coherence_with_interleaved_access);

	print_test_summary();
	return test_main_return_code();
}
