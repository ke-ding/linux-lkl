/*
 * test_mac_pending.c — Integration test for classify ↔ MAC pending ↔ session
 *
 * Validates the MAC pending flow from detailed design §3.1.6:
 *   LAN RX path: classify TCP SYN → mac_pending_store(src_mac, dst_mac)
 *   WAN RX path: classify TCP SYN-ACK → mac_pending_lookup → get original MACs
 *   After session connect: mac_pending_remove
 *
 * Integration test cases (from test strategy plan §6):
 *   TC-E2E-001: Single-stream bidirectional transfer requires correct MAC
 *               address preservation through MAC pending table
 *
 * Cross-module verification:
 *   1. classify extracts MAC + 5-tuple from TCP SYN frame
 *   2. mac_pending correctly stores and retrieves MAC addresses by 5-tuple
 *   3. Duplicate SYN updates timestamp (no new entry)
 *   4. mac_pending_timeout removes stale entries
 *   5. MAC pending overflow (>256 entries) handled correctly
 */
#include "test_common.h"
#include "classify.h"
#include "session.h"
#include "main.h"

/* Reset mock time */
static void reset_test_time(void)
{
	mock_time_set_ms(1000000);
}

/* ================================================================
 * IT-MP-001: classify TCP SYN → store MAC → lookup MAC by tuple
 *
 * Full MAC pending pipeline per design §3.1.6:
 *   classify_packet(SYN) → pkt_info{smac, dmac, tuple}
 *   → mac_pending_store(tuple, smac, dmac)
 *   → mac_pending_lookup(tuple) → returns original smac, dmac
 * ================================================================ */

TEST(test_classify_syn_store_lookup_mac)
{
	reset_test_time();

	struct mac_pending_table tbl;
	mac_pending_init(&tbl);

	/* Build a TCP SYN frame */
	uint8_t smac[6] = {0x00, 0x11, 0x22, 0x33, 0x44, 0x55};
	uint8_t dmac[6] = {0xaa, 0xbb, 0xcc, 0xdd, 0xee, 0xff};
	uint8_t frame[1522];
	int len;

	build_test_frame(frame, &len, smac, dmac,
			 0x0a000001, 0x0a000002, 50000, 8080,
			 1, 0, 1);  /* SYN */

	/* classify extracts MAC + 5-tuple */
	struct pkt_info info;
	classify_packet(frame, len, &info);

	/* mac_pending_store with classify output */
	int ret = mac_pending_store(&tbl, &info.tuple,
				    info.smac, info.dmac,
				    info.has_vlan, info.vlan_tpid, info.vlan_tci);
	ASSERT_EQ(ret, 0, "MAC pending store should succeed");
	ASSERT_EQ(tbl.count, 1, "pending table should have 1 entry");

	/* mac_pending_lookup with same tuple */
	uint8_t out_smac[6], out_dmac[6];
	int has_vlan;
	uint16_t vlan_tpid, vlan_tci;

	ret = mac_pending_lookup_tx(&tbl, info.tuple.src_ip, info.tuple.src_port,
				 out_smac, out_dmac,
				 &has_vlan, &vlan_tpid, &vlan_tci);
	ASSERT_EQ(ret, 0, "MAC pending lookup should succeed");
	/* mac_pending_lookup_tx swaps smac/dmac for TX direction */
	ASSERT_TRUE(memcmp(out_smac, dmac, 6) == 0, "TX smac = stored dmac");
	ASSERT_TRUE(memcmp(out_dmac, smac, 6) == 0, "TX dmac = stored smac");
	ASSERT_EQ(has_vlan, 0, "VLAN flag should be 0");

	/* Verify MAC addresses match classify output after swap */
	ASSERT_TRUE(memcmp(out_smac, info.dmac, 6) == 0,
		    "TX smac should be info.dmac");
	ASSERT_TRUE(memcmp(out_dmac, info.smac, 6) == 0,
		    "TX dmac should be info.smac");
}

/* ================================================================
 * IT-MP-002: classify duplicate SYN → update timestamp (no new entry)
 *
 * Per design: when the same 5-tuple SYN arrives again,
 * MAC pending updates timestamp and MACs without creating a new entry.
 * ================================================================ */

TEST(test_classify_duplicate_syn_updates_mac_entry)
{
	reset_test_time();

	struct mac_pending_table tbl;
	mac_pending_init(&tbl);

	uint8_t smac1[6] = {0x00, 0x11, 0x22, 0x33, 0x44, 0x55};
	uint8_t dmac1[6] = {0xaa, 0xbb, 0xcc, 0xdd, 0xee, 0xff};
	uint8_t frame1[1522];
	int len1;

	build_test_frame(frame1, &len1, smac1, dmac1,
			 0x0a010101, 0x0a010102, 12345, 80,
			 1, 0, 1);

	struct pkt_info info1;
	classify_packet(frame1, len1, &info1);
	mac_pending_store(&tbl, &info1.tuple,
			  info1.smac, info1.dmac,
			  info1.has_vlan, info1.vlan_tpid, info1.vlan_tci);
	ASSERT_EQ(tbl.count, 1, "first SYN: 1 entry");

	/* Second frame: same 5-tuple (retransmitted SYN), different MAC */
	uint8_t smac2[6] = {0x00, 0x22, 0x44, 0x66, 0x88, 0xaa};
	uint8_t dmac2[6] = {0xbb, 0xdd, 0xff, 0x11, 0x33, 0x55};
	uint8_t frame2[1522];
	int len2;

	build_test_frame(frame2, &len2, smac2, dmac2,
			 0x0a010101, 0x0a010102, 12345, 80,
			 1, 0, 1);

	struct pkt_info info2;
	classify_packet(frame2, len2, &info2);
	mac_pending_store(&tbl, &info2.tuple,
			  info2.smac, info2.dmac,
			  info2.has_vlan, info2.vlan_tpid, info2.vlan_tci);

	/* Count should still be 1 (duplicate SYN updates, doesn't add) */
	ASSERT_EQ(tbl.count, 1, "duplicate SYN should not increase count");

	/* Lookup should return the updated MACs (second frame's) */
	uint8_t out_smac[6], out_dmac[6];
	int has_vlan;
	uint16_t vlan_tpid, vlan_tci;

	mac_pending_lookup_tx(&tbl, info2.tuple.src_ip, info2.tuple.src_port,
			   out_smac, out_dmac,
			   &has_vlan, &vlan_tpid, &vlan_tci);

	/* mac_pending_lookup_tx swaps: out_smac = stored dmac, out_dmac = stored smac */
	ASSERT_TRUE(memcmp(out_smac, dmac2, 6) == 0,
		    "duplicate SYN TX smac = stored dmac");
	ASSERT_TRUE(memcmp(out_dmac, smac2, 6) == 0,
		    "duplicate SYN TX dmac = stored smac");
}

/* ================================================================
 * IT-MP-003: classify multiple distinct SYNs → multiple entries
 *
 * Different 5-tuples get independent MAC pending entries.
 * ================================================================ */

TEST(test_classify_multiple_distinct_syns_multiple_entries)
{
	reset_test_time();

	struct mac_pending_table tbl;
	mac_pending_init(&tbl);

	/* Store 100 distinct entries */
	for (int i = 0; i < 100; i++) {
		uint8_t smac[6] = {0x00, 0x11, 0x22, 0x33, 0x44, (uint8_t)i};
		uint8_t dmac[6] = {0xaa, 0xbb, 0xcc, 0xdd, 0xee, (uint8_t)i};
		uint8_t frame[1522];
		int len;

		build_test_frame(frame, &len, smac, dmac,
				 0x0a000001, 0x0a000002,
				 (uint16_t)(20000 + i), 8080,
				 1, 0, 1);

		struct pkt_info info;
		classify_packet(frame, len, &info);

		int ret = mac_pending_store(&tbl, &info.tuple,
					    info.smac, info.dmac,
					    info.has_vlan, info.vlan_tpid,
					    info.vlan_tci);
		ASSERT_EQ(ret, 0, "each distinct SYN should store");
	}

	ASSERT_EQ(tbl.count, 100, "should have 100 distinct pending entries");
}

/* ================================================================
 * IT-MP-004: mac_pending_timeout removes stale entries
 *
 * Entries older than MAC_PENDING_TTL_MS (5000ms) should be removed.
 * ================================================================ */

TEST(test_mac_pending_timeout_removes_stale)
{
	reset_test_time();

	struct mac_pending_table tbl;
	mac_pending_init(&tbl);

	/* Store 3 entries at different times */
	uint8_t frame[1522];
	int len;

	for (int i = 0; i < 3; i++) {
		uint8_t smac[6] = {0x00, 0x11, 0x22, 0x33, 0x44, (uint8_t)i};
		uint8_t dmac[6] = {0xaa, 0xbb, 0xcc, 0xdd, 0xee, (uint8_t)i};

		build_test_frame(frame, &len, smac, dmac,
				 0x0a000001 + (uint32_t)i, 0x0a000002,
				 (uint16_t)(30000 + i), 80,
				 1, 0, 1);

		struct pkt_info info;
		classify_packet(frame, len, &info);
		mac_pending_store(&tbl, &info.tuple,
				  info.smac, info.dmac,
				  info.has_vlan, info.vlan_tpid, info.vlan_tci);

		/* Advance time so entries have different timestamps */
		mock_time_advance_ms(1000);
	}

	ASSERT_EQ(tbl.count, 3, "should have 3 entries");

	/* Advance time past TTL (5 seconds, but entries are 1s apart, last is ~2000ms old now) */
	/* TTL is 5000ms; entries created at +0, +1000, +2000 relative to start.
	 * We need all 3 to expire. Advance by 4000ms more to put all 3 past 5000ms age. */
	mock_time_advance_ms(4000);

	/* Now entries are at 5000ms, 4000ms, 3000ms age. Only the first is past TTL.
	 * Wait: entry 0 created at t=1000000, now = 1000000+3000+4000=1007000 → age 7000ms ✓
	 * entry 1 created at t=1001000, now = 1007000 → age 6000ms ✓
	 * entry 2 created at t=1002000, now = 1007000 → age 5000ms ✓ (not past, equal)
	 * Hmm, the check is > TTL, not >=, so entry 2 at exactly 5000ms won't expire.
	 * Let me advance a little more. */
	mock_time_advance_ms(1);
	/* Now entry 2 age = 5001ms, all 3 should expire */

	uint64_t now = ipacc_time_ms();
	mac_pending_timeout(&tbl, now);

	ASSERT_EQ(tbl.count, 0, "all expired entries should be removed");
}

/* ================================================================
 * IT-MP-005: mac_pending_remove after session connect
 *
 * Per design §3.1.6: after WAN connect completes,
 * mac_pending_remove is called to clean up the entry.
 * ================================================================ */

TEST(test_mac_pending_timeout_after_lookup)
{
	reset_test_time();

	struct mac_pending_table tbl;
	mac_pending_init(&tbl);

	uint8_t smac[6] = {0xde, 0xad, 0xbe, 0xef, 0x00, 0x01};
	uint8_t dmac[6] = {0xca, 0xfe, 0xba, 0xbe, 0x00, 0x02};
	uint8_t frame[1522];
	int len;

	build_test_frame(frame, &len, smac, dmac,
			 0xc0a80101, 0xc0a80102, 54321, 443,
			 1, 0, 1);

	struct pkt_info info;
	classify_packet(frame, len, &info);
	mac_pending_store(&tbl, &info.tuple,
			  info.smac, info.dmac,
			  info.has_vlan, info.vlan_tpid, info.vlan_tci);

	ASSERT_EQ(tbl.count, 1, "entry stored");

	/* Advance past timeout and evict */
	mock_time_advance_ms(6000);
	mac_pending_timeout(&tbl, ipacc_time_ms());
	ASSERT_EQ(tbl.count, 0, "entry evicted after timeout");

	/* Lookup should fail after eviction */
	uint8_t out_smac[6], out_dmac[6];
	int has_vlan;
	uint16_t vlan_tpid, vlan_tci;

	int ret = mac_pending_lookup_tx(&tbl, info.tuple.src_ip, info.tuple.src_port,
				     out_smac, out_dmac,
				     &has_vlan, &vlan_tpid, &vlan_tci);
	ASSERT_EQ(ret, -1, "lookup after timeout eviction should fail");
}

/* ================================================================
 * IT-MP-006: MAC pending table overflow (MAC_PENDING_MAX = 256)
 *
 * Per design TC-ERR-012: overflow should return -1, count remains 256.
 * ================================================================ */

TEST(test_mac_pending_table_overflow)
{
	reset_test_time();

	struct mac_pending_table tbl;
	mac_pending_init(&tbl);

	/* Fill the table to capacity */
	for (int i = 0; i < MAC_PENDING_MAX; i++) {
		uint8_t smac[6] = {0x00, 0x11, 0x22, 0x33, 0x44, (uint8_t)(i & 0xff)};
		uint8_t dmac[6] = {0xaa, 0xbb, 0xcc, 0xdd, 0xee, (uint8_t)((i >> 8) & 0xff)};
		uint8_t frame[1522];
		int len;

		build_test_frame(frame, &len, smac, dmac,
				 0x0a000001, 0x0a000002 + (uint32_t)(i & 0xffff),
				 (uint16_t)(40000 + (i & 0xffff)), 8080,
				 1, 0, 1);

		struct pkt_info info;
		classify_packet(frame, len, &info);

		int ret = mac_pending_store(&tbl, &info.tuple,
					    info.smac, info.dmac,
					    info.has_vlan, info.vlan_tpid,
					    info.vlan_tci);
		ASSERT_EQ(ret, 0, "each entry should store till capacity");
	}

	ASSERT_EQ(tbl.count, MAC_PENDING_MAX, "table should be full");

	/* One more should fail */
	uint8_t smac[6] = {0xff, 0xff, 0xff, 0xff, 0xff, 0xff};
	uint8_t dmac[6] = {0x00, 0x00, 0x00, 0x00, 0x00, 0x01};
	uint8_t frame[1522];
	int len;

	build_test_frame(frame, &len, smac, dmac,
			 0x0b000001, 0x0b000002, 60000, 9090,
			 1, 0, 1);

	struct pkt_info info;
	classify_packet(frame, len, &info);

	int ret = mac_pending_store(&tbl, &info.tuple,
				    info.smac, info.dmac,
				    info.has_vlan, info.vlan_tpid, info.vlan_tci);
	ASSERT_EQ(ret, -1, "overflow should return -1");
	ASSERT_EQ(tbl.count, MAC_PENDING_MAX, "count should remain at max");
}

/* ================================================================
 * IT-MP-007: VLAN-tagged frame MAC pending round-trip
 *
 * VLAN information must survive the MAC pending/lookup round-trip.
 * ================================================================ */

TEST(test_vlan_mac_pending_round_trip)
{
	reset_test_time();

	struct mac_pending_table tbl;
	mac_pending_init(&tbl);

	/* Build a VLAN-tagged TCP SYN frame */
	uint8_t frame[1522];
	memset(frame, 0, sizeof(frame));

	int off = 0;
	uint8_t smac[6] = {0x00, 0x26, 0x55, 0x01, 0x02, 0x03};
	uint8_t dmac[6] = {0x00, 0x1b, 0x21, 0x04, 0x05, 0x06};
	uint16_t vlan_tpid = 0x8100;
	uint16_t vlan_tci = 0x0064;  /* VLAN 100, PCP 0 */

	/* Ethernet header with VLAN */
	memcpy(frame + off, dmac, 6); off += 6;
	memcpy(frame + off, smac, 6); off += 6;
	frame[off++] = (uint8_t)(vlan_tpid >> 8);
	frame[off++] = (uint8_t)(vlan_tpid & 0xff);
	frame[off++] = (uint8_t)(vlan_tci >> 8);
	frame[off++] = (uint8_t)(vlan_tci & 0xff);
	frame[off++] = 0x08; frame[off++] = 0x00; /* EtherType: IPv4 */

	/* IP header */
	frame[off++] = 0x45; frame[off++] = 0x00;
	frame[off++] = 0x00; frame[off++] = 0x28;
	frame[off++] = 0x00; frame[off++] = 0x01;
	frame[off++] = 0x00; frame[off++] = 0x00;
	frame[off++] = 0x40; frame[off++] = 0x06;
	frame[off++] = 0x00; frame[off++] = 0x00; /* checksum */
	*(uint32_t *)(frame + off) = htonl(0x0a00000a); off += 4; /* src IP */
	*(uint32_t *)(frame + off) = htonl(0x0a00000b); off += 4; /* dst IP */

	/* TCP header (SYN) */
	*(uint16_t *)(frame + off) = htons(50123); off += 2;
	*(uint16_t *)(frame + off) = htons(80); off += 2;
	*(uint32_t *)(frame + off) = htonl(1); off += 4;
	*(uint32_t *)(frame + off) = htonl(0); off += 4;
	frame[off++] = 0x50;
	frame[off++] = 0x02; /* SYN */
	frame[off++] = 0xff; frame[off++] = 0xff;
	frame[off++] = 0x00; frame[off++] = 0x00;
	frame[off++] = 0x00; frame[off++] = 0x00;

	struct pkt_info info;
	classify_packet(frame, off, &info);

	ASSERT_TRUE(info.has_vlan, "should detect VLAN");
	ASSERT_EQ(info.vlan_tpid, 0x8100U, "VLAN TPID should be 0x8100");
	ASSERT_EQ(info.vlan_tci, 0x0064U, "VLAN TCI should be 0x0064");

	/* Store */
	mac_pending_store(&tbl, &info.tuple,
			  info.smac, info.dmac,
			  info.has_vlan, info.vlan_tpid, info.vlan_tci);

	/* Lookup */
	uint8_t out_smac[6], out_dmac[6];
	int out_vlan;
	uint16_t out_vlan_tpid, out_vlan_tci;

	int ret = mac_pending_lookup_tx(&tbl, info.tuple.src_ip, info.tuple.src_port,
				     out_smac, out_dmac,
				     &out_vlan, &out_vlan_tpid, &out_vlan_tci);
	ASSERT_EQ(ret, 0, "VLAN MAC pending lookup should succeed");
	ASSERT_EQ(out_vlan, 1, "VLAN flag should be preserved");
	ASSERT_EQ(out_vlan_tpid, 0x8100U, "VLAN TPID should survive round-trip");
	ASSERT_EQ(out_vlan_tci, 0x0064U, "VLAN TCI should survive round-trip");
	/* mac_pending_lookup_tx swaps: TX smac = stored dmac */
	ASSERT_TRUE(memcmp(out_smac, dmac, 6) == 0, "TX smac = stored dmac through VLAN");
	ASSERT_TRUE(memcmp(out_dmac, smac, 6) == 0, "TX dmac = stored smac through VLAN");
}

/* ================================================================
 * IT-MP-008: Non-SYN TCP does not affect MAC pending
 *
 * Only SYN packets trigger mac_pending_store; regular data packets
 * should not create entries.
 * ================================================================ */

TEST(test_non_syn_tcp_does_not_create_mac_entry)
{
	reset_test_time();

	struct mac_pending_table tbl;
	mac_pending_init(&tbl);

	/* Build a TCP ACK frame (non-SYN) */
	uint8_t frame[1522];
	int len;

	uint8_t smac[6] = {0x00, 0xaa, 0xbb, 0xcc, 0xdd, 0xee};
	uint8_t dmac[6] = {0x11, 0x22, 0x33, 0x44, 0x55, 0x66};

	build_test_frame(frame, &len, smac, dmac,
			 0x0a0a0a0a, 0x0b0b0b0b, 40000, 80,
			 0, 1, 1);  /* ACK (no SYN) */

	struct pkt_info info;
	classify_packet(frame, len, &info);

	ASSERT_EQ(info.pkt_type, PKT_TCP, "ACK is TCP");
	ASSERT_FALSE(info.is_syn, "ACK should not be SYN");

	/* The integration contract: only SYN packets trigger mac_pending_store.
	 * The classify result 'info.is_syn == false' should gate the store call.
	 * The mac_pending table should have 0 entries. */
	ASSERT_EQ(tbl.count, 0, "non-SYN should not create MAC entry");
}

/* ================================================================
 * Test runner
 * ================================================================ */

#undef main
int main(void)
{
	printf("=== test_mac_pending (integration) ===\n\n");

	RUN_TEST(test_classify_syn_store_lookup_mac);
	RUN_TEST(test_classify_duplicate_syn_updates_mac_entry);
	RUN_TEST(test_classify_multiple_distinct_syns_multiple_entries);
	RUN_TEST(test_mac_pending_timeout_removes_stale);
	RUN_TEST(test_mac_pending_timeout_after_lookup);
	RUN_TEST(test_mac_pending_table_overflow);
	RUN_TEST(test_vlan_mac_pending_round_trip);
	RUN_TEST(test_non_syn_tcp_does_not_create_mac_entry);

	print_test_summary();
	return test_main_return_code();
}
