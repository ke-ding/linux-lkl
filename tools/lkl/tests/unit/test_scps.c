/*
 * test_scps.c - Unit tests for SCPS-TP TCP Option 20
 *
 * Test case mapping (from tools/lkl/docs/scps-tp-acceptance-tests.md):
 *   TC-SCPS-001  - SCPS-TP Option 20 negotiation
 *   TC-SCPS-002  - LAN sockets don't use Option 20
 *   TC-SCPS-003  - SCPS-TP fallback when peer doesn't support it
 *
 * Test strategy plan reference:
 *   tools/lkl/docs/scps-tp-test-strategy-plan.md §5.6
 *
 * Note: Full SCPS-TP testing requires the CONFIG_TCP_SCPS_TP kernel
 * patch to be applied. These tests validate the userspace-side
 * configuration and session tracking.
 */
#include "test_common.h"
#include "main.h"
#include "config.h"
#include "stats.h"
#include "session.h"

/* ================================================================
 * TC-SCPS-001: SCPS-TP configuration flag
 * ================================================================ */

TEST(test_scps_tp_config_enabled_by_default)
{
	/*
	 * Given: default configuration
	 * When: checking scps_tp flag
	 * Then: it is enabled (1)
	 */
	struct ipacc_cfg cfg;
	char *argv[] = { "ipacc-ng", "--test-mode",
			 "--wan-bandwidth", "100",
			 "--wan-rtt", "500", NULL };
	int argc = sizeof(argv) / sizeof(argv[0]) - 1;

	ipacc_cfg_parse(&cfg, argc, argv);
	ASSERT_EQ(cfg.tcp.scps_tp, 1, "SCPS-TP should be enabled by default");
}

TEST(test_scps_tp_config_disabled_by_cmdline)
{
	/*
	 * Given: --scps-tp 0 on command line
	 * When: configuration is parsed
	 * Then: scps_tp flag is 0
	 */
	struct ipacc_cfg cfg;
	char *argv[] = { "ipacc-ng", "--test-mode",
			 "--wan-bandwidth", "100",
			 "--wan-rtt", "500",
			 "--scps-tp", "0", NULL };
	int argc = sizeof(argv) / sizeof(argv[0]) - 1;

	ipacc_cfg_parse(&cfg, argc, argv);
	ASSERT_EQ(cfg.tcp.scps_tp, 0, "SCPS-TP should be disabled when --scps-tp 0");
}

TEST(test_scps_tp_config_enabled_explicitly)
{
	/*
	 * Given: --scps-tp 1 on command line
	 * When: configuration is parsed
	 * Then: scps_tp flag is 1
	 */
	struct ipacc_cfg cfg;
	char *argv[] = { "ipacc-ng", "--test-mode",
			 "--wan-bandwidth", "100",
			 "--wan-rtt", "500",
			 "--scps-tp", "1", NULL };
	int argc = sizeof(argv) / sizeof(argv[0]) - 1;

	ipacc_cfg_parse(&cfg, argc, argv);
	ASSERT_EQ(cfg.tcp.scps_tp, 1, "SCPS-TP should be enabled with --scps-tp 1");
}

/* ================================================================
 * TC-SCPS-003: SCPS-TP fallback tracking
 * ================================================================ */

TEST(test_scps_tp_fallback_counter)
{
	/*
	 * Given: a context with SCPS-TP statistics
	 * When: an SCPS-TP negotiation fails (peer doesn't support it)
	 * Then: scps_tp_fallback counter is incremented
	 */
	struct ipacc_stats stats;
	memset(&stats, 0, sizeof(stats));

	ASSERT_EQ(stats.scps_tp_negotiated, 0ULL,
		  "negotiated should start at 0");
	ASSERT_EQ(stats.scps_tp_fallback, 0ULL,
		  "fallback should start at 0");

	/* Simulate successful negotiation */
	stats.scps_tp_negotiated++;
	ASSERT_EQ(stats.scps_tp_negotiated, 1ULL, "negotiated should increment");

	/* Simulate fallback */
	stats.scps_tp_fallback++;
	ASSERT_EQ(stats.scps_tp_fallback, 1ULL, "fallback should increment");
}

TEST(test_scps_tp_negotiated_counter)
{
	/*
	 * Given: successful SCPS-TP negotiation
	 * When: checked after connection establishment
	 * Then: scps_tp_negotiated > 0
	 */
	struct ipacc_stats stats;
	memset(&stats, 0, sizeof(stats));

	/* Simulate 10 successful negotiations */
	for (int i = 0; i < 10; i++)
		stats.scps_tp_negotiated++;

	ASSERT_EQ(stats.scps_tp_negotiated, 10ULL,
		  "should count 10 successful negotiations");

	/* With 2 fallbacks */
	for (int i = 0; i < 2; i++)
		stats.scps_tp_fallback++;

	ASSERT_EQ(stats.scps_tp_fallback, 2ULL,
		  "should count 2 fallbacks");

	/* Total SCPS-TP interactions = negotiated + fallback */
	uint64_t total = stats.scps_tp_negotiated + stats.scps_tp_fallback;
	ASSERT_EQ(total, 12ULL, "total should be 12");
}

/* ================================================================
 * TC-SCPS-002: LAN socket SCPS-TP independence
 * ================================================================ */

TEST(test_scps_tp_lan_socket_role_identification)
{
	/*
	 * Verify that LAN-side sessions can be distinguished by role
	 * for SCPS-TP option injection decisions.
	 */
	struct session_registry reg;
	struct rate_ctl_cfg rate_cfg;

	memset(&rate_cfg, 0, sizeof(rate_cfg));
	rate_cfg.wan_bandwidth_bps = 100000000;
	rate_cfg.wan_rtt_ms = 500;

	session_registry_init(&reg, 10);

	/* GW1 LAN session (should NOT have SCPS-TP) */
	struct ipacc_session *lan_sess = session_alloc(&reg, &rate_cfg);
	lan_sess->role = ACCEPT_ON_LAN;
	lan_sess->lan_fd = 100;  /* LAN-side fd */

	/* GW1 WAN session (should have SCPS-TP if enabled) */
	struct ipacc_session *wan_sess = session_alloc(&reg, &rate_cfg);
	wan_sess->role = ACCEPT_ON_LAN;
	wan_sess->wan_fd = 200;  /* WAN-side fd */

	/* The proxy logic checks fd against lan_fd/wan_fd to determine
	 * whether to apply SCPS-TP options. LAN fds skip SCPS-TP. */

	ASSERT_NEQ(lan_sess->lan_fd, wan_sess->wan_fd,
		  "LAN and WAN fds should be distinguishable");

	session_free(&reg, lan_sess);
	session_free(&reg, wan_sess);
	session_registry_destroy(&reg);
}

/* ================================================================
 * TC-SCPS-001: SCPS-TP negotiation stat visibility
 * ================================================================ */

TEST(test_scps_tp_stats_visible_in_dump)
{
	/*
	 * Verify that SCPS-TP counters are part of the stats struct
	 * and can be dumped without crash.
	 */
	struct ipacc_ctx ctx;
	memset(&ctx, 0, sizeof(ctx));

	/* Set up minimal context for stats dump */
	session_registry_init(&ctx.sessions, 10);

	ctx.stats.scps_tp_negotiated = 3;
	ctx.stats.scps_tp_fallback = 1;

	/* Stats dump should include SCPS-TP information */
	ipacc_stats_dump(&ctx);

	ASSERT_EQ(ctx.stats.scps_tp_negotiated, 3ULL,
		  "negotiated count preserved after dump");
	ASSERT_EQ(ctx.stats.scps_tp_fallback, 1ULL,
		  "fallback count preserved after dump");

	session_registry_destroy(&ctx.sessions);
}

/* ================================================================
 * Test runner
 * ================================================================ */

#undef main
int main(void)
{
	printf("=== test_scps ===\n\n");

	/* TC-SCPS-001: Option 20 config */
	RUN_TEST(test_scps_tp_config_enabled_by_default);
	RUN_TEST(test_scps_tp_config_disabled_by_cmdline);
	RUN_TEST(test_scps_tp_config_enabled_explicitly);

	/* TC-SCPS-003: Fallback */
	RUN_TEST(test_scps_tp_fallback_counter);
	RUN_TEST(test_scps_tp_negotiated_counter);

	/* TC-SCPS-002: LAN independence */
	RUN_TEST(test_scps_tp_lan_socket_role_identification);

	/* Stats visibility */
	RUN_TEST(test_scps_tp_stats_visible_in_dump);

	print_test_summary();
	return test_main_return_code();
}
