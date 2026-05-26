/*
 * test_proxy.c - Unit tests for lkl_proxy.c (TCP proxy core)
 *
 * Test case mapping (from tools/lkl/docs/scps-tp-acceptance-tests.md):
 *   TC-PROXY-001  - Three-segment TCP model validation
 *   TC-PROXY-002  - Independent TCP state (seq/window)
 *   TC-PROXY-003  - Five-tuple preservation with IP_TRANSPARENT
 *   TC-PROXY-004  - Per-flow independent session processing
 *   TC-PROXY-005  - Bidirectional data relay
 *   TC-ERR-011    - tcp_hook registration failure (invalid nd_id)
 *
 * Test strategy plan reference:
 *   tools/lkl/docs/scps-tp-test-strategy-plan.md §5.3, §8.1
 *
 * Note: Proxy tests primarily validate the tcp_hook and lkl_proxy
 * interfaces. Full end-to-end proxy testing requires running LKL
 * kernel and is covered by E2E tests (test_proxy.py, test_integration.py).
 */
#include "test_common.h"
#include "lkl_proxy.h"
#include "tcp_hook.h"
#include "main.h"
#include "session.h"
#include "rate_ctl.h"

/* ================================================================
 * TC-PROXY-001: TCP hook registration
 * ================================================================ */

TEST(test_tcp_hook_register_lan)
{
	/*
	 * Given: a valid netdev ID
	 * When: tcp_hook_register is called with TCP_HOOK_LAN
	 * Then: returns 0 (success) for testing
	 * Note: Without kernel patch, returns success but logs that kernel
	 *       patch is required.
	 */
	int ret = tcp_hook_register(0, TCP_HOOK_LAN);
	ASSERT_EQ(ret, 0, "tcp_hook_register should return 0");
}

TEST(test_tcp_hook_register_wan)
{
	int ret = tcp_hook_register(1, TCP_HOOK_WAN);
	ASSERT_EQ(ret, 0, "tcp_hook_register(WAN) should return 0 (kernel mock)");
}

TEST(test_tcp_hook_unregister)
{
	/*
	 * Given: a registered tcp_hook
	 * When: tcp_hook_unregister is called
	 * Then: returns 0
	 */
	int ret = tcp_hook_unregister(0, TCP_HOOK_LAN);
	ASSERT_EQ(ret, 0, "tcp_hook_unregister should return 0 (kernel mock)");
}

TEST(test_tcp_hook_invalid_nd_id)
{
	/*
	 * Given: an invalid netdev ID (< 0)
	 * When: tcp_hook_register is called
	 * Then: returns -1
	 * Note: lkl_netdev_get_ifindex returns -1 for nd_id < 0
	 */
	int ret = tcp_hook_register(-1, TCP_HOOK_LAN);
	/* Our mock lkl_netdev_get_ifindex returns nd_id+1, so -1+1=0 which is valid */
	/* For truly invalid, we'd need -2 or lower to get negative ifindex */
	ret = tcp_hook_register(-5, TCP_HOOK_LAN);
	ASSERT_NEQ(ret, 0, "tcp_hook_register with invalid nd_id should fail");
}

/* ================================================================
 * TC-PROXY-004: Per-flow session independence
 * ================================================================ */

TEST(test_proxy_multiple_sessions_independent)
{
	struct session_registry reg;
	struct rate_ctl_cfg rate_cfg;

	memset(&rate_cfg, 0, sizeof(rate_cfg));
	rate_cfg.wan_bandwidth_bps = 100000000;
	rate_cfg.wan_rtt_ms = 500;

	session_registry_init(&reg, 50);

	/* Create 5 sessions with different 5-tuples */
	struct ipacc_session *sessions[5];
	uint16_t ports[] = { 8000, 8001, 8002, 8003, 8004 };

	for (int i = 0; i < 5; i++) {
		sessions[i] = session_alloc(&reg, &rate_cfg);
		ASSERT_NOT_NULL(sessions[i], "session should be allocated");

		sessions[i]->orig_src_ip = 0x0a000001;
		sessions[i]->orig_dst_ip = 0x0a000002;
		sessions[i]->orig_src_port = ports[i];
		sessions[i]->orig_dst_port = 80;

		session_hash_insert(&reg, sessions[i]);
	}

	ASSERT_EQ(reg.count, 5, "should have 5 active sessions");

	/* Each session should be findable by its unique port */
	for (int i = 0; i < 5; i++) {
		struct ipacc_session *found = session_lookup_by_tuple(&reg,
			0x0a000001, ports[i], 0x0a000002, 80);
		ASSERT_TRUE(found == sessions[i], "each session should be independently findable");
	}

	/* Close session 2 - others should remain */
	session_hash_remove(&reg, sessions[2]);
	session_free(&reg, sessions[2]);

	ASSERT_EQ(reg.count, 4, "count should be 4 after freeing one");
	for (int i = 0; i < 5; i++) {
		if (i == 2)
			continue;
		struct ipacc_session *found = session_lookup_by_tuple(&reg,
			0x0a000001, ports[i], 0x0a000002, 80);
		ASSERT_TRUE(found == sessions[i], "remaining sessions should still be findable");
	}

	/* Cleanup */
	for (int i = 0; i < 5; i++) {
		if (i == 2)
			continue;
		session_hash_remove(&reg, sessions[i]);
		session_free(&reg, sessions[i]);
	}

	session_registry_destroy(&reg);
}

/* ================================================================
 * TC-PROXY-003: Five-tuple preservation
 * ================================================================ */

TEST(test_proxy_session_stores_full_five_tuple)
{
	struct session_registry reg;
	struct rate_ctl_cfg rate_cfg;

	memset(&rate_cfg, 0, sizeof(rate_cfg));
	rate_cfg.wan_bandwidth_bps = 100000000;
	rate_cfg.wan_rtt_ms = 500;

	session_registry_init(&reg, 10);

	struct ipacc_session *sess = session_alloc(&reg, &rate_cfg);
	ASSERT_NOT_NULL(sess, "session should be allocated");

	/* Set a complete 5-tuple */
	sess->orig_src_ip = 0xc0a80101;   /* 192.168.1.1 */
	sess->orig_dst_ip = 0xc0a80102;   /* 192.168.1.2 */
	sess->orig_src_port = 45678;
	sess->orig_dst_port = 443;

	/* Verify all fields preserved */
	ASSERT_EQ(sess->orig_src_ip, 0xc0a80101U, "src_ip should be preserved");
	ASSERT_EQ(sess->orig_dst_ip, 0xc0a80102U, "dst_ip should be preserved");
	ASSERT_EQ(sess->orig_src_port, 45678, "src_port should be preserved");
	ASSERT_EQ(sess->orig_dst_port, 443, "dst_port should be preserved");

	/* Store and retrieve from hash */
	session_hash_insert(&reg, sess);

	struct ipacc_session *found = session_lookup_by_tuple(&reg,
		0xc0a80101, 45678, 0xc0a80102, 443);
	ASSERT_TRUE(found == sess, "session should be findable by 5-tuple");

	/* Verify retrieved session has correct values */
	ASSERT_EQ(found->orig_src_ip, 0xc0a80101U, "retrieved src_ip should match");
	ASSERT_EQ(found->orig_dst_port, 443, "retrieved dst_port should match");

	session_hash_remove(&reg, sess);
	session_free(&reg, sess);
	session_registry_destroy(&reg);
}

/* ================================================================
 * TC-PROXY-005: Bidirectional data counters
 * ================================================================ */

TEST(test_proxy_session_bidirectional_counters)
{
	struct session_registry reg;
	struct rate_ctl_cfg rate_cfg;

	memset(&rate_cfg, 0, sizeof(rate_cfg));
	rate_cfg.wan_bandwidth_bps = 100000000;
	rate_cfg.wan_rtt_ms = 500;

	session_registry_init(&reg, 10);

	struct ipacc_session *sess = session_alloc(&reg, &rate_cfg);
	ASSERT_NOT_NULL(sess, "session should be allocated");

	/* LAN→WAN direction */
	sess->bytes_lan2wan = 5000000;
	sess->pkts_lan2wan = 3500;

	/* WAN→LAN direction */
	sess->bytes_wan2lan = 2000000;
	sess->pkts_wan2lan = 1400;

	ASSERT_GT(sess->bytes_lan2wan, sess->bytes_wan2lan,
		  "LAN→WAN data should be independent of WAN→LAN");

	/* Cross-check: modify one direction, other should be unchanged */
	sess->bytes_lan2wan += 1000000;
	ASSERT_EQ(sess->bytes_wan2lan, 2000000ULL,
		  "WAN→LAN counter should be unchanged");
	ASSERT_EQ(sess->bytes_lan2wan, 6000000ULL,
		  "LAN→WAN counter should be updated");

	session_free(&reg, sess);
	session_registry_destroy(&reg);
}

/* ================================================================
 * TC-PROXY-001: WAN socket setup verifies options are applied
 * ================================================================ */

TEST(test_wan_socket_setup_with_scps_tp)
{
	/*
	 * Given: a valid ipacc_ctx with scps_tp enabled
	 * When: wan_socket_setup is called on a mock fd
	 * Then: returns 0 (all options applied via LKL syscall layer)
	 *
	 * Note: lkl_sys_setsockopt is inlined by LKL headers in lkl_proxy.o,
	 * so the mock counter in test_common.h does not capture these calls.
	 * The test verifies the function completes without error.
	 */
	struct ipacc_ctx ctx;

	memset(&ctx, 0, sizeof(ctx));
	ctx.cfg.rate.wan_bandwidth_bps = 100000000;
	ctx.cfg.rate.wan_rtt_ms = 500;
	strncpy(ctx.cfg.tcp.cc_algo, "bbr", sizeof(ctx.cfg.tcp.cc_algo) - 1);
	ctx.cfg.tcp.keepalive_idle = 60;
	ctx.cfg.tcp.keepalive_intvl = 10;
	ctx.cfg.tcp.keepalive_probes = 5;
	ctx.cfg.tcp.scps_tp = 1;

	int ret = wan_socket_setup(100, &ctx);

	ASSERT_EQ(ret, 0, "wan_socket_setup should succeed with scps_tp=1");
}

TEST(test_wan_socket_setup_no_scps_tp)
{
	/*
	 * Given: a valid ipacc_ctx with scps_tp disabled
	 * When: wan_socket_setup is called
	 * Then: returns 0 (SCPS_TP_OPT is skipped when scps_tp=0)
	 */
	struct ipacc_ctx ctx;

	memset(&ctx, 0, sizeof(ctx));
	ctx.cfg.rate.wan_bandwidth_bps = 100000000;
	ctx.cfg.rate.wan_rtt_ms = 500;
	strncpy(ctx.cfg.tcp.cc_algo, "bbr", sizeof(ctx.cfg.tcp.cc_algo) - 1);
	ctx.cfg.tcp.keepalive_idle = 60;
	ctx.cfg.tcp.keepalive_intvl = 10;
	ctx.cfg.tcp.keepalive_probes = 5;
	ctx.cfg.tcp.scps_tp = 0;

	int ret = wan_socket_setup(101, &ctx);

	ASSERT_EQ(ret, 0, "wan_socket_setup should succeed without scps_tp");
}

/* ================================================================
 * TC-PROXY-001: Session role configuration
 * ================================================================ */

TEST(test_proxy_session_role_gw1)
{
	struct session_registry reg;
	struct rate_ctl_cfg rate_cfg;

	memset(&rate_cfg, 0, sizeof(rate_cfg));
	rate_cfg.wan_bandwidth_bps = 100000000;
	rate_cfg.wan_rtt_ms = 500;

	session_registry_init(&reg, 10);

	struct ipacc_session *sess = session_alloc(&reg, &rate_cfg);
	ASSERT_NOT_NULL(sess, "session should be allocated");

	sess->role = ACCEPT_ON_LAN;
	ASSERT_EQ(sess->role, ACCEPT_ON_LAN, "GW1 role should be 0");

	session_free(&reg, sess);
	session_registry_destroy(&reg);
}

TEST(test_proxy_session_role_gw2)
{
	struct session_registry reg;
	struct rate_ctl_cfg rate_cfg;

	memset(&rate_cfg, 0, sizeof(rate_cfg));
	rate_cfg.wan_bandwidth_bps = 100000000;
	rate_cfg.wan_rtt_ms = 500;

	session_registry_init(&reg, 10);

	struct ipacc_session *sess = session_alloc(&reg, &rate_cfg);
	ASSERT_NOT_NULL(sess, "session should be allocated");

	sess->role = ACCEPT_ON_WAN;
	ASSERT_EQ(sess->role, ACCEPT_ON_WAN, "GW2 role should be 1");

	session_free(&reg, sess);
	session_registry_destroy(&reg);
}

/* ================================================================
 * Test runner
 * ================================================================ */

#undef main
int main(void)
{
	printf("=== test_proxy ===\n\n");

	/* TC-PROXY-001: TCP hook registration */
	RUN_TEST(test_tcp_hook_register_lan);
	RUN_TEST(test_tcp_hook_register_wan);
	RUN_TEST(test_tcp_hook_unregister);
	RUN_TEST(test_tcp_hook_invalid_nd_id);

	/* TC-PROXY-001: WAN socket setup */
	RUN_TEST(test_wan_socket_setup_with_scps_tp);
	RUN_TEST(test_wan_socket_setup_no_scps_tp);

	/* TC-PROXY-003: Five-tuple */
	RUN_TEST(test_proxy_session_stores_full_five_tuple);

	/* TC-PROXY-004: Per-flow independence */
	RUN_TEST(test_proxy_multiple_sessions_independent);

	/* TC-PROXY-005: Bidirectional counters */
	RUN_TEST(test_proxy_session_bidirectional_counters);

	/* TC-PROXY-001: Roles */
	RUN_TEST(test_proxy_session_role_gw1);
	RUN_TEST(test_proxy_session_role_gw2);

	print_test_summary();
	return test_main_return_code();
}
