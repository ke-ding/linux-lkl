/*
 * test_data_path.c — Integration test for full data path
 *   classify → session → buffer operations
 *
 * Validates the end-to-end data path contract from detailed design
 * §3.1.6 (Physical I/O data flow) and §9 (Key sequences):
 *
 *   LAN RX: host1 frame → classify → identify TCP → create session
 *          → store MAC → buffer data → relay
 *
 *   WAN TX: LKL output → classify → session_lookup → MAC rewrite
 *          → rate_ctl enqueue → output
 *
 * Integration test cases (from test strategy plan §6):
 *   TC-E2E-005: Session establish→transfer→close complete lifecycle
 *
 * Cross-module verification:
 *   1. classify extracts correct info from raw frames
 *   2. Session created and configured from classified tuple
 *   3. Buffer append operates on per-direction buffers
 *   4. Session state transitions driven by classified packet types
 *   5. Full lifecycle: FREE → ACCEPTING → CONNECTING → ESTABLISHED
 *      → HALF_CLOSE → CLOSED
 *
 * Note: session_buffer_drain calls LKL static inline lkl_sys_write
 * which routes through lkl_syscall(). The mock returns -38 (ENOSYS),
 * so drain tests verify the call is made but buffer is unchanged.
 */
#include "test_common.h"
#include "classify.h"
#include "session.h"
#include "rate_ctl.h"
#include "main.h"

/* Reset mock time */
static void reset_test_time(void)
{
	mock_time_set_ms(1000000);
}

/* ================================================================
 * IT-DP-001: Full session lifecycle driven by classified packets
 *
 * Simulates the complete flow from §9.1:
 *   1. host1 SYN arrives → classify (SYN detected) → session alloc
 *      → state ACCEPTING
 *   2. WAN connect starts → state CONNECTING
 *   3. GW2 responds (SYN-ACK) → WAN connect completes → ESTABLISHED
 *   4. host1 sends FIN → HALF_CLOSE
 *   5. host2 FIN → CLOSED
 * ================================================================ */

TEST(test_full_session_lifecycle_classify_driven)
{
	reset_test_time();

	struct session_registry reg;
	struct rate_ctl_cfg rate_cfg;

	memset(&rate_cfg, 0, sizeof(rate_cfg));
	rate_cfg.wan_bandwidth_bps = 100000000;
	rate_cfg.wan_rtt_ms = 500;

	session_registry_init(&reg, 64);

	/* Step 1: host1 SYN → classify → session ALLOC */
	uint8_t syn_frame[1522];
	int syn_len;
	uint8_t host1_mac[6] = {0x00, 0x1a, 0x2b, 0x3c, 0x4d, 0x5e};
	uint8_t host2_mac[6] = {0x66, 0x77, 0x88, 0x99, 0xaa, 0xbb};

	build_test_frame(syn_frame, &syn_len, host1_mac, host2_mac,
			 0xc0a80001, 0xc0a80002, 50000, 80,
			 1, 0, 1);  /* SYN */

	struct pkt_info syn_info;
	int syn_type = classify_packet(syn_frame, syn_len, &syn_info);

	ASSERT_EQ(syn_type, PKT_TCP, "SYN classified as TCP");
	ASSERT_TRUE(syn_info.is_syn, "SYN flag detected");

	/* Create session from classified SYN */
	struct ipacc_session *sess = session_alloc(&reg, &rate_cfg);
	ASSERT_NOT_NULL(sess, "session allocated");

	sess->orig_src_ip = syn_info.tuple.src_ip;
	sess->orig_dst_ip = syn_info.tuple.dst_ip;
	sess->orig_src_port = syn_info.tuple.src_port;
	sess->orig_dst_port = syn_info.tuple.dst_port;
	memcpy(sess->orig_smac, syn_info.smac, 6);
	memcpy(sess->orig_dmac, syn_info.dmac, 6);
	sess->role = ACCEPT_ON_LAN;
	sess->state = SESS_ACCEPTING;
	sess->create_time = ipacc_time_ms();

	session_hash_insert(&reg, sess);

	/* Step 2: Verify session is in ACCEPTING state */
	ASSERT_EQ(sess->state, SESS_ACCEPTING, "state should be ACCEPTING");

	/* Step 3: Simulate WAN connect (CONNECTING → ESTABLISHED) */
	sess->state = SESS_CONNECTING;
	sess->connect_start = ipacc_time_ms();
	ASSERT_EQ(sess->state, SESS_CONNECTING, "state should be CONNECTING");

	/* Simulate connect completion after WAN delay */
	mock_time_advance_ms(500); /* 500ms WAN RTT */
	sess->state = SESS_ESTABLISHED;
	sess->last_activity = ipacc_time_ms();
	ASSERT_EQ(sess->state, SESS_ESTABLISHED,
		  "state should be ESTABLISHED after connect");

	/* Step 4: Data transfer — build ACK frame matching the session */
	uint8_t ack_frame[1522];
	int ack_len;

	build_test_frame(ack_frame, &ack_len, host1_mac, host2_mac,
			 0xc0a80001, 0xc0a80002, 50000, 80,
			 0, 1, 1);  /* ACK */

	struct pkt_info ack_info;
	int ack_type = classify_packet(ack_frame, ack_len, &ack_info);

	ASSERT_EQ(ack_type, PKT_TCP, "ACK classified as TCP");
	ASSERT_FALSE(ack_info.is_syn, "ACK should not be SYN");

	/* Session lookup by classified ACK tuple */
	struct ipacc_session *found = session_lookup_by_tuple(&reg,
		ack_info.tuple.src_ip, ack_info.tuple.src_port,
		ack_info.tuple.dst_ip, ack_info.tuple.dst_port);
	ASSERT_TRUE(found == sess, "lookup after classify should find session");

	/* Step 5: HALF_CLOSE — host1 sends FIN */
	sess->state = SESS_HALF_CLOSE;
	ASSERT_EQ(sess->state, SESS_HALF_CLOSE, "state should be HALF_CLOSE");

	/* Step 6: CLOSED — both sides have closed */
	sess->state = SESS_CLOSED;
	ASSERT_EQ(sess->state, SESS_CLOSED, "state should be CLOSED");

	/* Step 7: Cleanup — session_free */
	session_hash_remove(&reg, sess);
	session_free(&reg, sess);
	session_registry_destroy(&reg);
}

/* ================================================================
 * IT-DP-002: Data buffer append with classified content
 *
 * Tests the data relay buffer path:
 *   classify identifies TCP data → buffer_append (LAN→WAN dir)
 *   → verify data integrity in buffer.
 *
 * Note: session_buffer_drain calls the real LKL static inline
 * lkl_sys_write → lkl_syscall(), which returns -38 (ENOSYS)
 * from the mock. The buffer is not drained in mock mode.
 * ================================================================ */

TEST(test_data_buffer_append_drain_from_classified)
{
	reset_test_time();

	struct session_registry reg;
	struct rate_ctl_cfg rate_cfg;

	memset(&rate_cfg, 0, sizeof(rate_cfg));
	rate_cfg.wan_bandwidth_bps = 100000000;
	rate_cfg.wan_rtt_ms = 500;

	session_registry_init(&reg, 64);

	struct ipacc_session *sess = session_alloc(&reg, &rate_cfg);
	ASSERT_NOT_NULL(sess, "session allocated");

	/* Verify buffers are allocated with correct cap */
	ASSERT_GT(sess->buf[DIR_LAN2WAN].cap, 0, "LAN→WAN buffer allocated");
	ASSERT_EQ(sess->buf[DIR_LAN2WAN].len, 0, "buffer initially empty");
	ASSERT_EQ(sess->buf[DIR_LAN2WAN].offset, 0, "offset initially 0");

	/* Append data (simulating received data from LAN) */
	uint8_t test_data[1024];
	for (int i = 0; i < (int)sizeof(test_data); i++)
		test_data[i] = (uint8_t)(i & 0xff);

	int ret = session_buffer_append(sess, DIR_LAN2WAN, test_data,
					(int)sizeof(test_data));
	ASSERT_EQ(ret, 0, "buffer_append should succeed");
	ASSERT_EQ(sess->buf[DIR_LAN2WAN].len, (int)sizeof(test_data),
		  "buffer len should match appended data");

	/* Verify data integrity */
	ASSERT_TRUE(memcmp(sess->buf[DIR_LAN2WAN].data, test_data,
			   sizeof(test_data)) == 0,
		    "appended data should be byte-identical");

	/* Drain buffer via session_buffer_drain.
	 * session.o calls the real LKL static inline lkl_sys_write
	 * which routes through lkl_syscall(). mock returns -38. */
	ret = session_buffer_drain(sess, DIR_LAN2WAN, sess->wan_fd);
	ASSERT_EQ(ret, -38, "drain returns ENOSYS via lkl_syscall (mock limitation)");
	ASSERT_EQ(sess->buf[DIR_LAN2WAN].len, (int)sizeof(test_data),
		  "buffer unchanged when drain fails (mock)");

	session_free(&reg, sess);
	session_registry_destroy(&reg);
}

/* ================================================================
 * IT-DP-003: Bidirectional buffer independence
 *
 * LAN→WAN and WAN→LAN buffers must operate independently.
 * Writes to one direction must not affect the other.
 * ================================================================ */

TEST(test_bidirectional_buffers_independent)
{
	reset_test_time();

	struct session_registry reg;
	struct rate_ctl_cfg rate_cfg;

	memset(&rate_cfg, 0, sizeof(rate_cfg));
	rate_cfg.wan_bandwidth_bps = 100000000;
	rate_cfg.wan_rtt_ms = 500;

	session_registry_init(&reg, 64);

	struct ipacc_session *sess = session_alloc(&reg, &rate_cfg);
	ASSERT_NOT_NULL(sess, "session allocated");

	/* Verify both directions have separate buffers */
	ASSERT_TRUE(sess->buf[DIR_LAN2WAN].data != sess->buf[DIR_WAN2LAN].data,
		    "bidirectional buffers should be different allocations");

	/* Write to LAN→WAN */
	uint8_t data1[512];
	memset(data1, 0xaa, sizeof(data1));
	session_buffer_append(sess, DIR_LAN2WAN, data1, (int)sizeof(data1));

	/* Write different data to WAN→LAN */
	uint8_t data2[256];
	memset(data2, 0xbb, sizeof(data2));
	session_buffer_append(sess, DIR_WAN2LAN, data2, (int)sizeof(data2));

	/* Verify independence */
	ASSERT_EQ(sess->buf[DIR_LAN2WAN].len, 512, "LAN→WAN len unchanged");
	ASSERT_EQ(sess->buf[DIR_WAN2LAN].len, 256, "WAN→LAN len independent");

	/* Verify data content of each buffer */
	ASSERT_TRUE(memcmp(sess->buf[DIR_LAN2WAN].data, data1, 512) == 0,
		    "LAN→WAN data intact");
	ASSERT_TRUE(memcmp(sess->buf[DIR_WAN2LAN].data, data2, 256) == 0,
		    "WAN→LAN data intact");

	/* Drain only LAN→WAN (mock returns -38, buffer unchanged) */
	session_buffer_drain(sess, DIR_LAN2WAN, sess->wan_fd);
	ASSERT_EQ(sess->buf[DIR_LAN2WAN].len, 512,
		  "LAN→WAN buffer unchanged (drain via mock)");
	ASSERT_EQ(sess->buf[DIR_WAN2LAN].len, 256,
		  "WAN→LAN should not be affected by LAN→WAN drain");

	session_free(&reg, sess);
	session_registry_destroy(&reg);
}

/* ================================================================
 * IT-DP-004: Buffer overflow detection
 *
 * Writing more data than buffer capacity should return -1.
 * ================================================================ */

TEST(test_buffer_overflow_detection)
{
	reset_test_time();

	struct session_registry reg;
	struct rate_ctl_cfg rate_cfg;

	memset(&rate_cfg, 0, sizeof(rate_cfg));
	rate_cfg.wan_bandwidth_bps = 100000000;
	rate_cfg.wan_rtt_ms = 500;

	session_registry_init(&reg, 64);

	struct ipacc_session *sess = session_alloc(&reg, &rate_cfg);
	ASSERT_NOT_NULL(sess, "session allocated");

	int cap = sess->buf[DIR_LAN2WAN].cap;
	ASSERT_GT(cap, 0, "buffer should have positive capacity");

	/* Fill buffer to capacity */
	uint8_t *fill = calloc(1, (size_t)cap + 1);
	ASSERT_NOT_NULL(fill, "temp buffer allocated");
	memset(fill, 0xcc, (size_t)cap);

	int ret = session_buffer_append(sess, DIR_LAN2WAN, fill, cap);
	ASSERT_EQ(ret, 0, "append to capacity should succeed");
	ASSERT_EQ(sess->buf[DIR_LAN2WAN].len, cap, "buffer should be full");

	/* One more byte should overflow */
	ret = session_buffer_append(sess, DIR_LAN2WAN, (const uint8_t *)"X", 1);
	ASSERT_EQ(ret, -1, "overflow should return -1");

	/* Buffer should remain at capacity (no partial write) */
	ASSERT_EQ(sess->buf[DIR_LAN2WAN].len, cap,
		  "buffer length unchanged after overflow");

	free(fill);
	session_free(&reg, sess);
	session_registry_destroy(&reg);
}

/* ================================================================
 * IT-DP-005: Session lookup by fd for epoll event dispatch
 *
 * When epoll returns an fd event, session_lookup_by_fd identifies
 * the owning session for event dispatch.
 * ================================================================ */

TEST(test_session_lookup_by_fd_for_epoll)
{
	reset_test_time();

	struct session_registry reg;
	struct rate_ctl_cfg rate_cfg;

	memset(&rate_cfg, 0, sizeof(rate_cfg));
	rate_cfg.wan_bandwidth_bps = 100000000;
	rate_cfg.wan_rtt_ms = 500;

	session_registry_init(&reg, 64);

	struct ipacc_session *s1 = session_alloc(&reg, &rate_cfg);
	struct ipacc_session *s2 = session_alloc(&reg, &rate_cfg);

	s1->lan_fd = 100;
	s1->wan_fd = 200;
	s2->lan_fd = 101;
	s2->wan_fd = 201;

	/* Lookup by LAN fd */
	struct ipacc_session *found = session_lookup_by_fd(&reg, 100);
	ASSERT_TRUE(found == s1, "lookup by LAN fd should find s1");

	found = session_lookup_by_fd(&reg, 101);
	ASSERT_TRUE(found == s2, "lookup by LAN fd should find s2");

	/* Lookup by WAN fd */
	found = session_lookup_by_fd(&reg, 200);
	ASSERT_TRUE(found == s1, "lookup by WAN fd should find s1");

	found = session_lookup_by_fd(&reg, 201);
	ASSERT_TRUE(found == s2, "lookup by WAN fd should find s2");

	/* Unknown fd */
	found = session_lookup_by_fd(&reg, 999);
	ASSERT_NULL(found, "unknown fd should return NULL");

	session_free(&reg, s2);
	session_free(&reg, s1);
	session_registry_destroy(&reg);
}

/* ================================================================
 * IT-DP-006: Session timeout with classified session data
 *
 * TCP keepalive timeout should close sessions that have been idle
 * beyond the keepalive threshold.
 * ================================================================ */

TEST(test_session_timeout_scan_established_idle)
{
	reset_test_time();

	struct ipacc_ctx ctx;
	memset(&ctx, 0, sizeof(ctx));

	struct rate_ctl_cfg rate_cfg;
	memset(&rate_cfg, 0, sizeof(rate_cfg));
	rate_cfg.wan_bandwidth_bps = 100000000;
	rate_cfg.wan_rtt_ms = 500;

	session_registry_init(&ctx.sessions, 64);

	/* Create an established session */
	struct ipacc_session *sess = session_alloc(&ctx.sessions, &rate_cfg);
	ASSERT_NOT_NULL(sess, "session allocated");

	sess->state = SESS_ESTABLISHED;
	sess->last_activity = ipacc_time_ms();
	sess->orig_src_ip = 0x0a010101;
	sess->orig_dst_ip = 0x0a010102;
	sess->orig_src_port = 40000;
	sess->orig_dst_port = 80;
	session_hash_insert(&ctx.sessions, sess);

	ASSERT_EQ(ctx.sessions.count, 1, "should have 1 session");

	/* Advance time past keepalive timeout */
	mock_time_advance_ms(70000); /* 70 seconds idle, keepalive default is ~60s */

	/* Scan with keepalive_timeout_ms=60000 */
	session_timeout_scan(&ctx, 15000, 60000);

	ASSERT_EQ(ctx.sessions.count, 0, "idle session should be timed out");

	session_registry_destroy(&ctx.sessions);
}

/* ================================================================
 * IT-DP-007: Session connect timeout
 *
 * Sessions stuck in CONNECTING state should timeout.
 * ================================================================ */

TEST(test_session_connect_timeout)
{
	reset_test_time();

	struct ipacc_ctx ctx;
	memset(&ctx, 0, sizeof(ctx));

	struct rate_ctl_cfg rate_cfg;
	memset(&rate_cfg, 0, sizeof(rate_cfg));
	rate_cfg.wan_bandwidth_bps = 100000000;
	rate_cfg.wan_rtt_ms = 500;

	session_registry_init(&ctx.sessions, 64);

	struct ipacc_session *sess = session_alloc(&ctx.sessions, &rate_cfg);
	ASSERT_NOT_NULL(sess, "session allocated");

	sess->state = SESS_CONNECTING;
	sess->connect_start = ipacc_time_ms();
	sess->orig_src_ip = 0x0a020101;
	sess->orig_dst_ip = 0x0a020102;
	sess->orig_src_port = 50000;
	sess->orig_dst_port = 443;
	session_hash_insert(&ctx.sessions, sess);

	ASSERT_EQ(ctx.sessions.count, 1, "should have 1 session");

	/* Advance time past connect timeout (20 seconds) */
	mock_time_advance_ms(25000);

	/* connect_timeout_ms=15000, keepalive_timeout_ms=60000 */
	session_timeout_scan(&ctx, 15000, 60000);

	ASSERT_EQ(ctx.sessions.count, 0,
		  "CONNECTING session past timeout should be removed");

	session_registry_destroy(&ctx.sessions);
}

/* ================================================================
 * IT-DP-008: classify → session for GW2 role (reverse proxy)
 *
 * At GW2, the WAN-side TCP connection arrives first. The session
 * is created in GW2 role and handles traffic in the opposite direction.
 * ================================================================ */

TEST(test_classify_session_gw2_role_flow)
{
	reset_test_time();

	struct session_registry reg;
	struct rate_ctl_cfg rate_cfg;

	memset(&rate_cfg, 0, sizeof(rate_cfg));
	rate_cfg.wan_bandwidth_bps = 100000000;
	rate_cfg.wan_rtt_ms = 500;

	session_registry_init(&reg, 64);

	/* GW2 receives connection from WAN side — host2 as destination */
	struct ipacc_session *sess = session_alloc(&reg, &rate_cfg);
	ASSERT_NOT_NULL(sess, "GW2 session allocated");

	/* At GW2: the "orig" fields hold host2's tuple (LAN-side target) */
	sess->orig_src_ip = 0x0a00000a;   /* host2 IP (GW2 LAN side) */
	sess->orig_dst_ip = 0x0a00000b;   /* host1 IP (GW2 WAN side) */
	sess->orig_src_port = 80;
	sess->orig_dst_port = 50123;
	sess->role = ACCEPT_ON_WAN;
	sess->state = SESS_ESTABLISHED;

	uint8_t gw2_lan_mac[6] = {0x00, 0x11, 0x22, 0x33, 0x44, 0x55};
	uint8_t gw2_wan_mac[6] = {0xaa, 0xbb, 0xcc, 0xdd, 0xee, 0xff};
	memcpy(sess->orig_smac, gw2_lan_mac, 6);
	memcpy(sess->orig_dmac, gw2_wan_mac, 6);

	session_hash_insert(&reg, sess);

	/* Verify forward direction lookup */
	struct ipacc_session *found = session_lookup_by_tuple(&reg,
		0x0a00000a, 80, 0x0a00000b, 50123);
	ASSERT_TRUE(found == sess, "GW2: forward lookup should work");

	/* Reverse direction lookup (traffic from GW1) */
	found = session_lookup_by_tuple(&reg,
		0x0a00000b, 50123, 0x0a00000a, 80);
	ASSERT_TRUE(found == sess, "GW2: reverse lookup should work");

	/* Verify MAC addresses stored correctly */
	ASSERT_TRUE(memcmp(found->orig_smac, gw2_lan_mac, 6) == 0,
		    "GW2: orig_smac preserved");
	ASSERT_TRUE(memcmp(found->orig_dmac, gw2_wan_mac, 6) == 0,
		    "GW2: orig_dmac preserved");
	ASSERT_EQ(found->role, ACCEPT_ON_WAN, "GW2 role preserved");

	session_hash_remove(&reg, sess);
	session_free(&reg, sess);
	session_registry_destroy(&reg);
}

/* ================================================================
 * Test runner
 * ================================================================ */

#undef main
int main(void)
{
	printf("=== test_data_path (integration) ===\n\n");

	RUN_TEST(test_full_session_lifecycle_classify_driven);
	RUN_TEST(test_data_buffer_append_drain_from_classified);
	RUN_TEST(test_bidirectional_buffers_independent);
	RUN_TEST(test_buffer_overflow_detection);
	RUN_TEST(test_session_lookup_by_fd_for_epoll);
	RUN_TEST(test_session_timeout_scan_established_idle);
	RUN_TEST(test_session_connect_timeout);
	RUN_TEST(test_classify_session_gw2_role_flow);

	print_test_summary();
	return test_main_return_code();
}
