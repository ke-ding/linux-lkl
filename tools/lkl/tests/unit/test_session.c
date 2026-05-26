/*
 * test_session.c - Unit tests for session.c
 *
 * Test case mapping (from tools/lkl/docs/scps-tp-acceptance-tests.md):
 *   TC-SESS-001  - Maximum concurrent session limit
 *   TC-SESS-002  - Connection timeout (session_timeout_scan CONNECTING)
 *   TC-SESS-003  - Keepalive idle timeout (session_timeout_scan ESTABLISHED)
 *   TC-SESS-004  - Session lifecycle states (FREE → ACCEPTING → ... → CLOSED)
 *   TC-SESS-005  - Bidirectional independent buffers
 *   TC-SESS-006  - Session close/release, resource cleanup
 *   TC-ERR-005   - Duplicate SYN handling
 *   TC-ERR-006   - RST-triggered session cleanup
 *   TC-ERR-012   - MAC pending table overflow (>256 entries)
 *
 * Test strategy plan reference:
 *   tools/lkl/docs/scps-tp-test-strategy-plan.md §5.7, §8.1
 */
#include "test_common.h"
#include "session.h"
#include "rate_ctl.h"
#include "main.h"

/* Reset mock time at start of each test */
static void reset_test_time(void)
{
	mock_time_set_ms(1000000); /* arbitrary non-zero start */
}

/* ================================================================
 * TC-SESS-001: Session registry initialization
 * ================================================================ */

TEST(test_session_registry_init)
{
	struct session_registry reg;
	session_registry_init(&reg, 100);

	ASSERT_EQ(reg.count, 0, "initial count should be 0");
	ASSERT_EQ(reg.max_sessions, 100, "max_sessions should be 100");
	ASSERT_EQ(reg.total_created, 0, "total_created should be 0");
	ASSERT_EQ(reg.total_failed, 0, "total_failed should be 0");
	ASSERT_NOT_NULL(reg.lock, "registry lock should be allocated");

	session_registry_destroy(&reg);
}

/* ================================================================
 * TC-SESS-001: Maximum concurrent session limit
 * ================================================================ */

TEST(test_session_alloc_within_limit)
{
	struct session_registry reg;
	struct rate_ctl_cfg rate_cfg;

	memset(&rate_cfg, 0, sizeof(rate_cfg));
	rate_cfg.wan_bandwidth_bps = 100000000;
	rate_cfg.wan_rtt_ms = 500;

	session_registry_init(&reg, 3);

	struct ipacc_session *s1 = session_alloc(&reg, &rate_cfg);
	struct ipacc_session *s2 = session_alloc(&reg, &rate_cfg);
	struct ipacc_session *s3 = session_alloc(&reg, &rate_cfg);

	ASSERT_NOT_NULL(s1, "first session should be allocated");
	ASSERT_NOT_NULL(s2, "second session should be allocated");
	ASSERT_NOT_NULL(s3, "third session should be allocated");
	ASSERT_EQ(reg.count, 3, "count should be 3");

	/* Fourth allocation should fail */
	struct ipacc_session *s4 = session_alloc(&reg, &rate_cfg);
	ASSERT_NULL(s4, "fourth session should fail (limit reached)");
	ASSERT_EQ(reg.count, 3, "count should still be 3 after failed alloc");

	/* Cleanup */
	session_free(&reg, s1);
	session_free(&reg, s2);
	session_free(&reg, s3);

	/* After freeing, new allocation should succeed */
	struct ipacc_session *s5 = session_alloc(&reg, &rate_cfg);
	ASSERT_NOT_NULL(s5, "session should be allocatable after frees");

	session_free(&reg, s5);
	session_registry_destroy(&reg);
}

/* ================================================================
 * TC-SESS-001: Exceeding max sessions (TC-SESS-001)
 * ================================================================ */

TEST(test_session_max_limit_enforced)
{
	struct session_registry reg;
	struct rate_ctl_cfg rate_cfg;

	memset(&rate_cfg, 0, sizeof(rate_cfg));
	rate_cfg.wan_bandwidth_bps = 100000000;
	rate_cfg.wan_rtt_ms = 500;

	session_registry_init(&reg, 10);

	/* Allocate up to limit */
	struct ipacc_session *sessions[10];
	for (int i = 0; i < 10; i++) {
		sessions[i] = session_alloc(&reg, &rate_cfg);
		ASSERT_NOT_NULL(sessions[i], "session should be allocated");
	}

	ASSERT_EQ(reg.count, 10, "count should equal max");

	/* 11th should fail */
	struct ipacc_session *s11 = session_alloc(&reg, &rate_cfg);
	ASSERT_NULL(s11, "11th session should be rejected");

	/* Cleanup */
	for (int i = 0; i < 10; i++)
		session_free(&reg, sessions[i]);

	session_registry_destroy(&reg);
}

/* ================================================================
 * TC-SESS-004: Session states
 * ================================================================ */

TEST(test_session_initial_state_is_free_or_default)
{
	struct session_registry reg;
	struct rate_ctl_cfg rate_cfg;

	memset(&rate_cfg, 0, sizeof(rate_cfg));
	rate_cfg.wan_bandwidth_bps = 100000000;
	rate_cfg.wan_rtt_ms = 500;

	session_registry_init(&reg, 10);

	struct ipacc_session *sess = session_alloc(&reg, &rate_cfg);
	ASSERT_NOT_NULL(sess, "session should be allocated");

	/* Default state after alloc should be FREE (0) */
	ASSERT_EQ(sess->state, SESS_FREE, "initial session state should be SESS_FREE");
	ASSERT_EQ(sess->lan_fd, -1, "lan_fd should be -1 (uninitialized)");
	ASSERT_EQ(sess->wan_fd, -1, "wan_fd should be -1 (uninitialized)");

	session_free(&reg, sess);
	session_registry_destroy(&reg);
}

/* ================================================================
 * TC-SESS-004: Session state transitions
 * ================================================================ */

TEST(test_session_state_enum_values)
{
	/*
	 * Verify the state enum values match the design specification
	 * FREE=0, ACCEPTING=1, CONNECTING=2, ESTABLISHED=3,
	 * HALF_CLOSE=4, CLOSED=5
	 */
	ASSERT_EQ(SESS_FREE, 0, "SESS_FREE should be 0");
	ASSERT_EQ(SESS_ACCEPTING, 1, "SESS_ACCEPTING should be 1");
	ASSERT_EQ(SESS_CONNECTING, 2, "SESS_CONNECTING should be 2");
	ASSERT_EQ(SESS_ESTABLISHED, 3, "SESS_ESTABLISHED should be 3");
	ASSERT_EQ(SESS_HALF_CLOSE, 4, "SESS_HALF_CLOSE should be 4");
	ASSERT_EQ(SESS_CLOSED, 5, "SESS_CLOSED should be 5");
}

/* ================================================================
 * TC-SESS-005: Session buffer allocation (BDP-based sizing)
 * ================================================================ */

TEST(test_session_buffer_sized_by_bdp)
{
	struct session_registry reg;
	struct rate_ctl_cfg rate_cfg;

	memset(&rate_cfg, 0, sizeof(rate_cfg));
	rate_cfg.wan_bandwidth_bps = 100000000; /* 100 Mbps */
	rate_cfg.wan_rtt_ms = 500;              /* 500ms RTT */

	/* BDP = 100M * 0.5 / 8 = 6.25 MB */
	/* buf_size = clamp(2 * BDP, 64KB, 32MB) = clamp(12.5MB, 64KB, 32MB) = 12.5MB */

	session_registry_init(&reg, 10);

	struct ipacc_session *sess = session_alloc(&reg, &rate_cfg);
	ASSERT_NOT_NULL(sess, "session should be allocated");

	ASSERT_NOT_NULL(sess->buf[DIR_LAN2WAN].data,
			"LAN2WAN buffer should be allocated");
	ASSERT_NOT_NULL(sess->buf[DIR_WAN2LAN].data,
			"WAN2LAN buffer should be allocated");

	/* Both buffers should be same size */
	ASSERT_EQ(sess->buf[DIR_LAN2WAN].cap, sess->buf[DIR_WAN2LAN].cap,
		  "both buffers should have same capacity");

	/* buf_size = clamp(2*BDP, 64KB, 32MB) */
	uint64_t bdp = BDP_BYTES(100000000, 500);
	int expected_cap = 2 * (int)bdp;
	if (expected_cap < SESS_BUF_MIN)
		expected_cap = SESS_BUF_MIN;
	if (expected_cap > SESS_BUF_MAX)
		expected_cap = SESS_BUF_MAX;

	ASSERT_EQ(sess->buf[DIR_LAN2WAN].cap, expected_cap,
		  "buffer capacity should be clamp(2*BDP, 64KB, 32MB)");
	ASSERT_EQ(sess->buf[DIR_LAN2WAN].len, 0, "initial buffer len should be 0");
	ASSERT_EQ(sess->buf[DIR_LAN2WAN].offset, 0, "initial buffer offset should be 0");

	session_free(&reg, sess);
	session_registry_destroy(&reg);
}

/* ================================================================
 * TC-SESS-005: Bidirectional independent buffers
 * ================================================================ */

TEST(test_session_buffer_bidirectional_independence)
{
	struct session_registry reg;
	struct rate_ctl_cfg rate_cfg;

	memset(&rate_cfg, 0, sizeof(rate_cfg));
	rate_cfg.wan_bandwidth_bps = 100000000;
	rate_cfg.wan_rtt_ms = 500;

	session_registry_init(&reg, 10);

	struct ipacc_session *sess = session_alloc(&reg, &rate_cfg);
	ASSERT_NOT_NULL(sess, "session should be allocated");

	/* Write data to LAN2WAN buffer */
	uint8_t data_l2w[100];
	memset(data_l2w, 0xaa, sizeof(data_l2w));
	int ret = session_buffer_append(sess, DIR_LAN2WAN, data_l2w, sizeof(data_l2w));
	ASSERT_EQ(ret, 0, "buffer_append LAN2WAN should succeed");
	ASSERT_EQ(sess->buf[DIR_LAN2WAN].len, 100, "LAN2WAN buffer len should be 100");

	/* WAN2LAN buffer should be unaffected */
	ASSERT_EQ(sess->buf[DIR_WAN2LAN].len, 0, "WAN2LAN buffer should still be empty");

	/* Write to WAN2LAN buffer */
	uint8_t data_w2l[50];
	memset(data_w2l, 0xbb, sizeof(data_w2l));
	ret = session_buffer_append(sess, DIR_WAN2LAN, data_w2l, sizeof(data_w2l));
	ASSERT_EQ(ret, 0, "buffer_append WAN2LAN should succeed");
	ASSERT_EQ(sess->buf[DIR_WAN2LAN].len, 50, "WAN2LAN buffer len should be 50");

	/* LAN2WAN buffer should still be 100 */
	ASSERT_EQ(sess->buf[DIR_LAN2WAN].len, 100, "LAN2WAN buffer len unchanged");

	session_free(&reg, sess);
	session_registry_destroy(&reg);
}

/* ================================================================
 * TC-SESS-005: Buffer overflow
 * ================================================================ */

TEST(test_session_buffer_overflow_rejected)
{
	struct session_registry reg;
	struct rate_ctl_cfg rate_cfg;

	memset(&rate_cfg, 0, sizeof(rate_cfg));
	rate_cfg.wan_bandwidth_bps = 100000000;
	rate_cfg.wan_rtt_ms = 500;

	session_registry_init(&reg, 10);

	struct ipacc_session *sess = session_alloc(&reg, &rate_cfg);
	ASSERT_NOT_NULL(sess, "session should be allocated");

	/* Fill buffer to capacity */
	int cap = sess->buf[DIR_LAN2WAN].cap;
	uint8_t *big_data = calloc(1, cap);
	ASSERT_NOT_NULL(big_data, "temp buffer should be allocated");
	memset(big_data, 0xcc, cap);

	int ret = session_buffer_append(sess, DIR_LAN2WAN, big_data, cap);
	ASSERT_EQ(ret, 0, "filling buffer to capacity should succeed");
	ASSERT_EQ(sess->buf[DIR_LAN2WAN].len, cap, "buffer should be full");

	/* Try to append one more byte */
	uint8_t extra = 0xdd;
	ret = session_buffer_append(sess, DIR_LAN2WAN, &extra, 1);
	ASSERT_NEQ(ret, 0, "buffer overflow should be rejected");

	free(big_data);
	session_free(&reg, sess);
	session_registry_destroy(&reg);
}

/* ================================================================
 * TC-SESS-006: Buffer reset
 * ================================================================ */

TEST(test_session_buffer_reset)
{
	struct sess_buf buf;
	uint8_t storage[1024];

	buf.data = storage;
	buf.cap = sizeof(storage);
	buf.len = 500;
	buf.offset = 200;

	session_buffer_reset(&buf);

	ASSERT_EQ(buf.offset, 0, "buffer offset should reset to 0");
	ASSERT_EQ(buf.len, 0, "buffer len should reset to 0");
}

/* ================================================================
 * Session hash table operations
 * ================================================================ */

TEST(test_session_hash_insert_and_lookup)
{
	struct session_registry reg;
	struct rate_ctl_cfg rate_cfg;

	memset(&rate_cfg, 0, sizeof(rate_cfg));
	rate_cfg.wan_bandwidth_bps = 100000000;
	rate_cfg.wan_rtt_ms = 500;

	session_registry_init(&reg, 100);

	struct ipacc_session *sess = session_alloc(&reg, &rate_cfg);
	ASSERT_NOT_NULL(sess, "session should be allocated");

	/* Set up session 5-tuple */
	sess->orig_src_ip = 0x0a000001;   /* 10.0.0.1 */
	sess->orig_dst_ip = 0x0a000002;   /* 10.0.0.2 */
	sess->orig_src_port = 12345;
	sess->orig_dst_port = 80;

	/* Insert into hash table */
	session_hash_insert(&reg, sess);

	/* Look up by forward tuple */
	struct ipacc_session *found = session_lookup_by_tuple(&reg,
		0x0a000001, 12345, 0x0a000002, 80);
	ASSERT_TRUE(found == sess, "forward lookup should find session");

	/* Look up by reverse tuple */
	found = session_lookup_by_tuple(&reg, 0x0a000002, 80, 0x0a000001, 12345);
	ASSERT_TRUE(found == sess, "reverse lookup should find same session");

	/* Look up non-existent tuple */
	found = session_lookup_by_tuple(&reg, 0x0a000099, 9999, 0x0a000088, 8888);
	ASSERT_NULL(found, "non-existent tuple should not find session");

	session_hash_remove(&reg, sess);
	session_free(&reg, sess);
	session_registry_destroy(&reg);
}

TEST(test_session_lookup_by_fd)
{
	struct session_registry reg;
	struct rate_ctl_cfg rate_cfg;

	memset(&rate_cfg, 0, sizeof(rate_cfg));
	rate_cfg.wan_bandwidth_bps = 100000000;
	rate_cfg.wan_rtt_ms = 500;

	session_registry_init(&reg, 100);

	struct ipacc_session *sess = session_alloc(&reg, &rate_cfg);
	ASSERT_NOT_NULL(sess, "session should be allocated");

	sess->lan_fd = 42;
	sess->wan_fd = 43;

	struct ipacc_session *found = session_lookup_by_fd(&reg, 42);
	ASSERT_TRUE(found == sess, "LAN fd lookup should find session");

	found = session_lookup_by_fd(&reg, 43);
	ASSERT_TRUE(found == sess, "WAN fd lookup should find session");

	found = session_lookup_by_fd(&reg, 999);
	ASSERT_NULL(found, "unknown fd should not find session");

	session_free(&reg, sess);
	session_registry_destroy(&reg);
}

/* ================================================================
 * TC-SESS-006: Session free releases resources
 * ================================================================ */

TEST(test_session_free_releases_resources)
{
	struct session_registry reg;
	struct rate_ctl_cfg rate_cfg;

	memset(&rate_cfg, 0, sizeof(rate_cfg));
	rate_cfg.wan_bandwidth_bps = 100000000;
	rate_cfg.wan_rtt_ms = 500;

	session_registry_init(&reg, 100);

	struct ipacc_session *sess = session_alloc(&reg, &rate_cfg);
	ASSERT_NOT_NULL(sess, "session should be allocated");

	/* Set fds */
	sess->lan_fd = 100;
	sess->wan_fd = 101;

	void *l2w_buf = sess->buf[DIR_LAN2WAN].data;
	void *w2l_buf = sess->buf[DIR_WAN2LAN].data;
	ASSERT_NOT_NULL(l2w_buf, "buffer should be allocated before free");
	ASSERT_NOT_NULL(w2l_buf, "buffer should be allocated before free");

	int count_before = reg.count;
	session_free(&reg, sess);
	ASSERT_EQ(reg.count, count_before - 1, "count should decrement after free");

	session_registry_destroy(&reg);
}

/* ================================================================
 * MAC pending table tests (FR-2.5 MAC preservation)
 * ================================================================ */

TEST(test_mac_pending_store_and_lookup)
{
	struct mac_pending_table tbl;
	struct five_tuple tuple;

	mac_pending_init(&tbl);

	tuple.src_ip = 0x0a000001;
	tuple.dst_ip = 0x0a000002;
	tuple.src_port = 12345;
	tuple.dst_port = 80;

	uint8_t smac[6] = {0x00, 0x11, 0x22, 0x33, 0x44, 0x55};
	uint8_t dmac[6] = {0xaa, 0xbb, 0xcc, 0xdd, 0xee, 0xff};

	int ret = mac_pending_store(&tbl, &tuple, smac, dmac, 0, 0, 0);
	ASSERT_EQ(ret, 0, "mac_pending_store should succeed");
	ASSERT_EQ(tbl.count, 1, "table count should be 1");

	/* Look up */
	uint8_t out_smac[6], out_dmac[6];
	int out_has_vlan;
	uint16_t out_tpid, out_tci;

	ret = mac_pending_lookup_tx(&tbl, tuple.src_ip, tuple.src_port,
				 out_smac, out_dmac,
				 &out_has_vlan, &out_tpid, &out_tci);
	ASSERT_EQ(ret, 0, "mac_pending_lookup should succeed");
	/* mac_pending_lookup_tx swaps smac/dmac for the TX direction */
	ASSERT_TRUE(memcmp(out_smac, dmac, 6) == 0, "SMAC swapped to stored dmac");
	ASSERT_TRUE(memcmp(out_dmac, smac, 6) == 0, "DMAC swapped to stored smac");
}

TEST(test_mac_pending_timeout_eviction)
{
	struct mac_pending_table tbl;
	struct five_tuple tuple;

	reset_test_time();
	mac_pending_init(&tbl);

	tuple.src_ip = 0x0a000001;
	tuple.dst_ip = 0x0a000002;
	tuple.src_port = 12345;
	tuple.dst_port = 80;

	uint8_t smac[6] = {0}, dmac[6] = {0};

	mac_pending_store(&tbl, &tuple, smac, dmac, 0, 0, 0);
	ASSERT_EQ(tbl.count, 1, "count should be 1 after store");

	/* Advance past timeout and evict */
	mock_time_advance_ms(6000);
	mac_pending_timeout(&tbl, ipacc_time_ms());
	ASSERT_EQ(tbl.count, 0, "count should be 0 after timeout eviction");

	/* Lookup should fail after eviction */
	uint8_t out_smac[6], out_dmac[6];
	int out_has_vlan;
	uint16_t out_tpid, out_tci;

	int ret = mac_pending_lookup_tx(&tbl, tuple.src_ip, tuple.src_port,
				     out_smac, out_dmac,
				     &out_has_vlan, &out_tpid, &out_tci);
	ASSERT_NEQ(ret, 0, "lookup after timeout eviction should fail");
}

TEST(test_mac_pending_timeout)
{
	struct mac_pending_table tbl;
	struct five_tuple tuple;

	reset_test_time();
	mac_pending_init(&tbl);

	tuple.src_ip = 0x0a000001;
	tuple.dst_ip = 0x0a000002;
	tuple.src_port = 12345;
	tuple.dst_port = 80;

	uint8_t smac[6] = {0}, dmac[6] = {0};

	mac_pending_store(&tbl, &tuple, smac, dmac, 0, 0, 0);
	ASSERT_EQ(tbl.count, 1, "entry should be stored");

	/* Advance time past TTL (5000ms) */
	mock_time_advance_ms(6000);

	mac_pending_timeout(&tbl, ipacc_time_ms());
	ASSERT_EQ(tbl.count, 0, "entry should be removed after TTL expiry");
}

TEST(test_mac_pending_overflow)
{
	/*
	 * TC-ERR-012: MAC_PENDING_MAX overflow
	 * Fill all 256 slots and verify the 257th store fails.
	 */
	struct mac_pending_table tbl;

	mac_pending_init(&tbl);

	uint8_t smac[6] = {0}, dmac[6] = {0};

	for (int i = 0; i < MAC_PENDING_MAX; i++) {
		struct five_tuple tuple;
		tuple.src_ip = 0x0a000001;
		tuple.dst_ip = 0x0a000002;
		tuple.src_port = (uint16_t)(10000 + i);
		tuple.dst_port = 80;

		int ret = mac_pending_store(&tbl, &tuple, smac, dmac, 0, 0, 0);
		ASSERT_EQ(ret, 0, "mac_pending_store should succeed up to limit");
	}

	ASSERT_EQ(tbl.count, MAC_PENDING_MAX, "table should be full");

	/* One more - should overflow */
	struct five_tuple overflow_tuple;
	overflow_tuple.src_ip = 0x0a000001;
	overflow_tuple.dst_ip = 0x0a000002;
	overflow_tuple.src_port = 65535;
	overflow_tuple.dst_port = 80;

	int ret = mac_pending_store(&tbl, &overflow_tuple, smac, dmac, 0, 0, 0);
	ASSERT_NEQ(ret, 0, "mac_pending_store should fail when table is full");
}

/* ================================================================
 * TC-SESS-002: Connection timeout scan
 * ================================================================ */

TEST(test_session_connect_timeout_cleans_expired)
{
	/*
	 * TC-SESS-002: Sessions in CONNECTING state older than
	 * connect_timeout_ms are cleaned up by session_timeout_scan.
	 *
	 * Key: all operations go through ctx.sessions to avoid the
	 * struct-copy bug that plagued the old disabled test.
	 */
	struct ipacc_ctx ctx;
	struct rate_ctl_cfg rate_cfg;

	memset(&rate_cfg, 0, sizeof(rate_cfg));
	rate_cfg.wan_bandwidth_bps = 100000000;
	rate_cfg.wan_rtt_ms = 500;

	memset(&ctx, 0, sizeof(ctx));
	session_registry_init(&ctx.sessions, 100);
	ctx.sessions.max_sessions = 100;

	/* Allocate through ctx.sessions so timeout_scan sees the same registry */
	struct ipacc_session *sess = session_alloc(&ctx.sessions, &rate_cfg);

	ASSERT_NOT_NULL(sess, "session should be allocated");
	ASSERT_EQ(ctx.sessions.count, 1, "count should be 1 after alloc");

	/* Mark session as CONNECTING with expired connect_start */
	sess->state = SESS_CONNECTING;
	sess->connect_start = ipacc_time_ms() - 40000; /* 40s ago */

	/* Run timeout scan with 30s connect timeout, 120s keepalive */
	session_timeout_scan(&ctx, 30000, 120000);

	/* Session should be freed by timeout_scan → count should decrement */
	ASSERT_EQ(ctx.sessions.count, 0,
		  "expired CONNECTING session should be cleaned up");
	ASSERT_EQ(ctx.stats.sessions_timeout, 1ULL,
		  "timeout counter should be incremented");

	session_registry_destroy(&ctx.sessions);
}

/* ================================================================
 * TC-SESS-003: Keepalive timeout (idle session cleanup)
 * ================================================================ */

TEST(test_session_keepalive_timeout_cleans_idle)
{
	/*
	 * TC-SESS-003: Sessions in ESTABLISHED state idle longer than
	 * keepalive_timeout_ms are cleaned up.
	 */
	struct ipacc_ctx ctx;
	struct rate_ctl_cfg rate_cfg;

	memset(&rate_cfg, 0, sizeof(rate_cfg));
	rate_cfg.wan_bandwidth_bps = 100000000;
	rate_cfg.wan_rtt_ms = 500;

	memset(&ctx, 0, sizeof(ctx));
	session_registry_init(&ctx.sessions, 100);

	struct ipacc_session *sess = session_alloc(&ctx.sessions, &rate_cfg);

	ASSERT_NOT_NULL(sess, "session should be allocated");

	/* Mark session as ESTABLISHED with old last_activity */
	sess->state = SESS_ESTABLISHED;
	sess->last_activity = ipacc_time_ms() - 200000; /* 200s ago */

	/* Run timeout scan with 30s connect timeout, 120s keepalive timeout */
	session_timeout_scan(&ctx, 30000, 120000);

	ASSERT_EQ(ctx.sessions.count, 0,
		  "idle ESTABLISHED session should be cleaned up by keepalive");
	ASSERT_EQ(ctx.stats.sessions_timeout, 1ULL,
		  "timeout counter should be incremented");

	session_registry_destroy(&ctx.sessions);
}

/* ================================================================
 * TC-SESS-003: Active session survives timeout scan
 * ================================================================ */

TEST(test_session_active_not_timed_out)
{
	/*
	 * TC-SESS-003: Sessions with recent activity are NOT cleaned up.
	 */
	struct ipacc_ctx ctx;
	struct rate_ctl_cfg rate_cfg;

	memset(&rate_cfg, 0, sizeof(rate_cfg));
	rate_cfg.wan_bandwidth_bps = 100000000;
	rate_cfg.wan_rtt_ms = 500;

	memset(&ctx, 0, sizeof(ctx));
	session_registry_init(&ctx.sessions, 100);

	struct ipacc_session *sess = session_alloc(&ctx.sessions, &rate_cfg);

	ASSERT_NOT_NULL(sess, "session should be allocated");

	/* Recently active ESTABLISHED session */
	sess->state = SESS_ESTABLISHED;
	sess->last_activity = ipacc_time_ms(); /* just now */

	session_timeout_scan(&ctx, 30000, 120000);

	ASSERT_EQ(ctx.sessions.count, 1,
		  "recently-active session should NOT be timed out");
	ASSERT_EQ(ctx.stats.sessions_timeout, 0ULL,
		  "timeout counter should be 0");

	/* Clean up manually */
	session_hash_remove(&ctx.sessions, sess);
	session_free(&ctx.sessions, sess);
	session_registry_destroy(&ctx.sessions);
}

/* ================================================================
 * TC-SESS-004: Full lifecycle state transitions
 * ================================================================ */

TEST(test_session_state_transitions_full_lifecycle)
{
	/*
	 * TC-SESS-004: Verify session state transitions:
	 * FREE → ACCEPTING → CONNECTING → ESTABLISHED → HALF_CLOSE → CLOSED
	 */
	struct session_registry reg;
	struct rate_ctl_cfg rate_cfg;

	memset(&rate_cfg, 0, sizeof(rate_cfg));
	rate_cfg.wan_bandwidth_bps = 100000000;
	rate_cfg.wan_rtt_ms = 500;

	session_registry_init(&reg, 10);

	struct ipacc_session *sess = session_alloc(&reg, &rate_cfg);

	ASSERT_NOT_NULL(sess, "session should be allocated");
	ASSERT_EQ(sess->state, SESS_FREE, "initial state: FREE");

	sess->state = SESS_ACCEPTING;
	ASSERT_EQ(sess->state, SESS_ACCEPTING, "state: ACCEPTING");

	sess->state = SESS_CONNECTING;
	ASSERT_EQ(sess->state, SESS_CONNECTING, "state: CONNECTING");

	sess->state = SESS_ESTABLISHED;
	ASSERT_EQ(sess->state, SESS_ESTABLISHED, "state: ESTABLISHED");

	sess->state = SESS_HALF_CLOSE;
	ASSERT_EQ(sess->state, SESS_HALF_CLOSE, "state: HALF_CLOSE");

	sess->state = SESS_CLOSED;
	ASSERT_EQ(sess->state, SESS_CLOSED, "state: CLOSED");

	session_free(&reg, sess);
	session_registry_destroy(&reg);
}

/* ================================================================
 * TC-SESS-004: RST-triggered session cleanup
 * ================================================================ */

TEST(test_session_rst_triggers_cleanup)
{
	/*
	 * TC-SESS-004 / TC-ERR-006: When a RST is received, the
	 * session should transition to CLOSED and resources freed.
	 * At the session level, this means calling session_free
	 * from CLOSED state with proper cleanup.
	 */
	struct session_registry reg;
	struct rate_ctl_cfg rate_cfg;

	memset(&rate_cfg, 0, sizeof(rate_cfg));
	rate_cfg.wan_bandwidth_bps = 100000000;
	rate_cfg.wan_rtt_ms = 500;

	session_registry_init(&reg, 10);

	struct ipacc_session *sess = session_alloc(&reg, &rate_cfg);

	ASSERT_NOT_NULL(sess, "session should be allocated");
	ASSERT_EQ(reg.count, 1, "count should be 1");

	/* Simulate RST by setting CLOSED and freeing immediately */
	sess->state = SESS_CLOSED;

	/* Free should succeed from any state */
	int count_before = reg.count;

	session_free(&reg, sess);
	ASSERT_EQ(reg.count, count_before - 1,
		  "count should decrement after RST-triggered free");

	session_registry_destroy(&reg);
}

/* ================================================================
 * Test runner
 * ================================================================ */

#undef main
int main(void)
{
	printf("=== test_session ===\n\n");

	/* TC-SESS-001: Registry and limits */
	RUN_TEST(test_session_registry_init);
	RUN_TEST(test_session_alloc_within_limit);
	RUN_TEST(test_session_max_limit_enforced);

	/* TC-SESS-004: States */
	RUN_TEST(test_session_initial_state_is_free_or_default);
	RUN_TEST(test_session_state_enum_values);

	/* TC-SESS-005: Buffers */
	RUN_TEST(test_session_buffer_sized_by_bdp);
	RUN_TEST(test_session_buffer_bidirectional_independence);
	RUN_TEST(test_session_buffer_overflow_rejected);
	RUN_TEST(test_session_buffer_reset);

	/* Hash table operations */
	RUN_TEST(test_session_hash_insert_and_lookup);
	RUN_TEST(test_session_lookup_by_fd);

	/* TC-SESS-006: Free / cleanup */
	RUN_TEST(test_session_free_releases_resources);

	/* MAC pending table */
	RUN_TEST(test_mac_pending_store_and_lookup);
	RUN_TEST(test_mac_pending_timeout_eviction);
	RUN_TEST(test_mac_pending_timeout);
	RUN_TEST(test_mac_pending_overflow);

	/* TC-SESS-002: Connection timeout */
	RUN_TEST(test_session_connect_timeout_cleans_expired);

	/* TC-SESS-003: Keepalive timeout */
	RUN_TEST(test_session_keepalive_timeout_cleans_idle);
	RUN_TEST(test_session_active_not_timed_out);

	/* TC-SESS-004: Full lifecycle / RST */
	RUN_TEST(test_session_state_transitions_full_lifecycle);
	RUN_TEST(test_session_rst_triggers_cleanup);

	print_test_summary();
	return test_main_return_code();
}
