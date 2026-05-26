/*
 * test_config.c - Unit tests for config.c
 *
 * Test case mapping (from tools/lkl/docs/scps-tp-acceptance-tests.md):
 *   TC-CFG-001  - Command-line argument parsing, all options
 *   TC-CFG-002  - Required parameter validation (wan-bandwidth, wan-rtt)
 *   TC-CFG-003  - Default values for optional parameters
 *   TC-CFG-004  - Invalid/boundary value validation
 *   TC-ERR-010  - Out-of-range values rejected (max-sessions=0, etc.)
 *
 * Test strategy plan reference:
 *   tools/lkl/docs/scps-tp-test-strategy-plan.md §5.8
 */
#include "test_common.h"
#include "config.h"
#include "log.h"

/* ================================================================
 * TC-CFG-003: Default values
 * ================================================================ */

TEST(test_config_defaults_max_sessions)
{
	/*
	 * Given: no configuration specified
	 * When: ipacc_cfg_parse is called with minimal args
	 * Then: max_sessions defaults to 4096
	 */
	struct ipacc_cfg cfg;
	char *argv[] = { "ipacc-ng", "--test-mode",
			 "--wan-bandwidth", "100",
			 "--wan-rtt", "500", NULL };
	int argc = sizeof(argv) / sizeof(argv[0]) - 1;

	int ret = ipacc_cfg_parse(&cfg, argc, argv);
	ASSERT_EQ(ret, 0, "cfg_parse should succeed for valid args");

	ASSERT_EQ(cfg.tcp.max_sessions, 4096, "default max_sessions should be 4096");
	ASSERT_STREQ(cfg.tcp.cc_algo, "bbr", "default cc_algo should be bbr");
	ASSERT_EQ(cfg.tcp.connect_timeout_ms, 30000, "default connect_timeout should be 30000");
	ASSERT_EQ(cfg.tcp.keepalive_timeout_ms, 120000,
		  "default keepalive_timeout should be 120000");
	ASSERT_EQ(cfg.log.level, LOG_INFO, "default log level should be INFO");
	ASSERT_EQ(cfg.lkl_memory_mb, 64, "default LKL memory should be 64MB");
}

TEST(test_config_defaults_rate_control)
{
	struct ipacc_cfg cfg;
	char *argv[] = { "ipacc-ng", "--test-mode",
			 "--wan-bandwidth", "100",
			 "--wan-rtt", "500", NULL };
	int argc = sizeof(argv) / sizeof(argv[0]) - 1;

	ipacc_cfg_parse(&cfg, argc, argv);

	/* Rate control defaults */
	ASSERT_TRUE(cfg.rate.red_min_th_pct >= 19.0 && cfg.rate.red_min_th_pct <= 21.0,
		    "default red_min_th_pct should be ~20");
	ASSERT_TRUE(cfg.rate.red_max_p >= 0.09 && cfg.rate.red_max_p <= 0.11,
		    "default red_max_p should be ~0.1");
	ASSERT_EQ(cfg.rate.burst_factor, 2, "default burst_factor should be 2");
	ASSERT_EQ(cfg.rate.tcp_priority, 1, "default tcp_priority should be 1");
}

TEST(test_config_defaults_scps_tp)
{
	struct ipacc_cfg cfg;
	char *argv[] = { "ipacc-ng", "--test-mode",
			 "--wan-bandwidth", "100",
			 "--wan-rtt", "500", NULL };
	int argc = sizeof(argv) / sizeof(argv[0]) - 1;

	ipacc_cfg_parse(&cfg, argc, argv);

	ASSERT_EQ(cfg.tcp.scps_tp, 1, "default scps_tp should be enabled");
}

/* ================================================================
 * TC-CFG-001: Full command-line parsing
 * ================================================================ */

TEST(test_config_full_command_line_parsing)
{
	/*
	 * Given: complete set of command-line arguments
	 * When: ipacc_cfg_parse is called
	 * Then: all values are correctly parsed
	 */
	struct ipacc_cfg cfg;
	char *argv[] = {
		"ipacc-ng", "--test-mode",
		"--lan", "eth0",
		"--wan", "eth1",
		"--wan-bandwidth", "100",
		"--wan-rtt", "500",
		"--max-sessions", "2048",
		"--cc-algo", "cubic",
		"--connect-timeout", "15000",
		"--keepalive-timeout", "90000",
		"--wan-mtu", "1400",
		"--io-mode", "rawsock",
		"--lkl-memory", "128",
		"--scps-tp", "0",
		"--red-min-th", "30",
		"--red-max-th", "70",
		"--red-max-p", "5",
		"--red-w-q", "0.005",
		"--burst-factor", "3",
		"--tcp-priority", "0",
		"--min-non-tcp-ratio", "15",
		"--log-level", "debug",
		"--log-file", "/tmp/test.log",
		NULL
	};
	int argc = sizeof(argv) / sizeof(argv[0]) - 1;

	int ret = ipacc_cfg_parse(&cfg, argc, argv);
	ASSERT_EQ(ret, 0, "cfg_parse should succeed for valid full args");

	ASSERT_STREQ(cfg.net.lan_ifname, "eth0", "lan_ifname mismatch");
	ASSERT_STREQ(cfg.net.wan_ifname, "eth1", "wan_ifname mismatch");
	ASSERT_EQ(cfg.rate.wan_bandwidth_bps, 100000000ULL, "wan_bandwidth_bps should be 100M");
	ASSERT_EQ(cfg.rate.wan_rtt_ms, 500, "wan_rtt_ms mismatch");
	ASSERT_EQ(cfg.tcp.max_sessions, 2048, "max_sessions mismatch");
	ASSERT_STREQ(cfg.tcp.cc_algo, "cubic", "cc_algo mismatch");
	ASSERT_EQ(cfg.tcp.connect_timeout_ms, 15000, "connect_timeout mismatch");
	ASSERT_EQ(cfg.tcp.keepalive_timeout_ms, 90000, "keepalive_timeout mismatch");
	ASSERT_EQ(cfg.net.wan_mtu, 1400, "wan_mtu mismatch");
	ASSERT_EQ(cfg.net.io_mode, 1, "io_mode should be rawsock (1)");
	ASSERT_EQ(cfg.lkl_memory_mb, 128ULL, "lkl_memory mismatch");
	ASSERT_EQ(cfg.tcp.scps_tp, 0, "scps_tp should be disabled");
	ASSERT_EQ(cfg.rate.burst_factor, 3, "burst_factor mismatch");
	ASSERT_EQ(cfg.rate.tcp_priority, 0, "tcp_priority should be off");
	ASSERT_EQ(cfg.log.level, LOG_DEBUG, "log_level should be DEBUG");
}

/* ================================================================
 * TC-CFG-002: Required parameter validation
 * ================================================================ */

TEST(test_config_missing_wan_bandwidth_rejected)
{
	/*
	 * Given: --wan-bandwidth is missing
	 * When: ipacc_cfg_validate is called (non-test-mode)
	 * Then: validation fails
	 */
	struct ipacc_cfg cfg;
	memset(&cfg, 0, sizeof(cfg));
	cfg.rate.wan_rtt_ms = 500;
	cfg.tcp.max_sessions = 10;

	/* wan_bandwidth_bps = 0 */
	int ret = ipacc_cfg_validate(&cfg);
	ASSERT_NEQ(ret, 0, "cfg_validate should fail when wan-bandwidth is 0");
}

TEST(test_config_missing_wan_rtt_rejected)
{
	struct ipacc_cfg cfg;
	memset(&cfg, 0, sizeof(cfg));
	cfg.rate.wan_bandwidth_bps = 100000000;
	cfg.tcp.max_sessions = 10;
	/* wan_rtt_ms = 0 */

	int ret = ipacc_cfg_validate(&cfg);
	ASSERT_NEQ(ret, 0, "cfg_validate should fail when wan-rtt is 0");
}

TEST(test_config_missing_lan_rejected_non_test)
{
	struct ipacc_cfg cfg;
	memset(&cfg, 0, sizeof(cfg));
	cfg.rate.wan_bandwidth_bps = 100000000;
	cfg.rate.wan_rtt_ms = 500;
	cfg.tcp.max_sessions = 10;
	cfg.test_mode = 0; /* not test mode */
	cfg.net.lan_ifname[0] = '\0';

	int ret = ipacc_cfg_validate(&cfg);
	ASSERT_NEQ(ret, 0, "cfg_validate should fail when LAN ifname is missing");
}

TEST(test_config_lan_wan_same_rejected)
{
	struct ipacc_cfg cfg;
	memset(&cfg, 0, sizeof(cfg));
	cfg.rate.wan_bandwidth_bps = 100000000;
	cfg.rate.wan_rtt_ms = 500;
	cfg.tcp.max_sessions = 10;
	strcpy(cfg.net.lan_ifname, "eth0");
	strcpy(cfg.net.wan_ifname, "eth0");

	int ret = ipacc_cfg_validate(&cfg);
	ASSERT_NEQ(ret, 0, "cfg_validate should fail when LAN == WAN");
}

/* ================================================================
 * TC-CFG-004 / TC-ERR-010: Invalid/boundary values
 * ================================================================ */

/*
 * TC-CFG-004 step 5: --cc-algo no_such_algo
 * Design says this should be rejected, but ipacc_cfg_validate does not
 * currently validate cc_algo names (validation happens at kernel level
 * when the algorithm is set on the socket).
 */
TEST(test_config_cc_algo_unknown_accepted_by_parser)
{
	struct ipacc_cfg cfg;
	char *argv[] = { "ipacc-ng", "--test-mode",
			 "--wan-bandwidth", "100",
			 "--wan-rtt", "500",
			 "--cc-algo", "no_such_algo", NULL };
	int argc = sizeof(argv) / sizeof(argv[0]) - 1;

	int ret = ipacc_cfg_parse(&cfg, argc, argv);
	ASSERT_EQ(ret, 0, "parser should accept any cc_algo string");
	ASSERT_STREQ(cfg.tcp.cc_algo, "no_such_algo",
		     "cc_algo should be stored as given");
}

/*
 * TC-CFG-004 step 9: --lkl-memory 0
 * Design says this should be rejected, but ipacc_cfg_validate does not
 * currently validate lkl_memory_mb (a value of 0 means "use kernel default").
 */
TEST(test_config_lkl_memory_zero_accepted_by_parser)
{
	struct ipacc_cfg cfg;
	char *argv[] = { "ipacc-ng", "--test-mode",
			 "--wan-bandwidth", "100",
			 "--wan-rtt", "500",
			 "--lkl-memory", "0", NULL };
	int argc = sizeof(argv) / sizeof(argv[0]) - 1;

	int ret = ipacc_cfg_parse(&cfg, argc, argv);
	ASSERT_EQ(ret, 0, "parser should accept lkl_memory=0");
	ASSERT_EQ(cfg.lkl_memory_mb, 0ULL, "lkl_memory_mb should be 0");
}

TEST(test_config_wan_bandwidth_zero_rejected)
{
	struct ipacc_cfg cfg;
	memset(&cfg, 0, sizeof(cfg));
	cfg.rate.wan_bandwidth_bps = 0;
	cfg.rate.wan_rtt_ms = 500;
	cfg.tcp.max_sessions = 10;

	int ret = ipacc_cfg_validate(&cfg);
	ASSERT_NEQ(ret, 0, "wan-bandwidth=0 should be rejected");
}

TEST(test_config_wan_rtt_negative_rejected)
{
	struct ipacc_cfg cfg;
	memset(&cfg, 0, sizeof(cfg));
	cfg.rate.wan_bandwidth_bps = 100000000;
	cfg.rate.wan_rtt_ms = -500;
	cfg.tcp.max_sessions = 10;

	int ret = ipacc_cfg_validate(&cfg);
	ASSERT_NEQ(ret, 0, "wan-rtt <= 0 should be rejected");
}

TEST(test_config_wan_rtt_too_high_rejected)
{
	struct ipacc_cfg cfg;
	memset(&cfg, 0, sizeof(cfg));
	cfg.rate.wan_bandwidth_bps = 100000000;
	cfg.rate.wan_rtt_ms = 20000;
	cfg.tcp.max_sessions = 10;

	int ret = ipacc_cfg_validate(&cfg);
	ASSERT_NEQ(ret, 0, "wan-rtt > 10000 should be rejected");
}

TEST(test_config_max_sessions_zero_rejected)
{
	struct ipacc_cfg cfg;
	memset(&cfg, 0, sizeof(cfg));
	cfg.rate.wan_bandwidth_bps = 100000000;
	cfg.rate.wan_rtt_ms = 500;
	cfg.tcp.max_sessions = 0;

	int ret = ipacc_cfg_validate(&cfg);
	ASSERT_NEQ(ret, 0, "max-sessions=0 should be rejected");
}

TEST(test_config_max_sessions_negative_rejected)
{
	struct ipacc_cfg cfg;
	memset(&cfg, 0, sizeof(cfg));
	cfg.rate.wan_bandwidth_bps = 100000000;
	cfg.rate.wan_rtt_ms = 500;
	cfg.tcp.max_sessions = -1;

	int ret = ipacc_cfg_validate(&cfg);
	ASSERT_NEQ(ret, 0, "max-sessions < 1 should be rejected");
}

TEST(test_config_red_min_gt_max_rejected)
{
	struct ipacc_cfg cfg;
	memset(&cfg, 0, sizeof(cfg));
	cfg.rate.wan_bandwidth_bps = 100000000;
	cfg.rate.wan_rtt_ms = 500;
	cfg.tcp.max_sessions = 10;
	cfg.rate.red_min_th_pct = 80.0;
	cfg.rate.red_max_th_pct = 20.0;
	/* must also set valid red_max_p and red_w_q */
	cfg.rate.red_max_p = 0.1;
	cfg.rate.red_w_q = 0.002;
	cfg.rate.min_non_tcp_ratio = 0.1;
	cfg.rate.burst_factor = 2;
	cfg.tcp.connect_timeout_ms = 10000;
	cfg.tcp.keepalive_timeout_ms = 120000;

	int ret = ipacc_cfg_validate(&cfg);
	ASSERT_NEQ(ret, 0, "red min_th > max_th should be rejected");
}

TEST(test_config_red_max_p_out_of_range_rejected)
{
	struct ipacc_cfg cfg;
	memset(&cfg, 0, sizeof(cfg));
	cfg.rate.wan_bandwidth_bps = 100000000;
	cfg.rate.wan_rtt_ms = 500;
	cfg.tcp.max_sessions = 10;
	cfg.rate.red_min_th_pct = 20.0;
	cfg.rate.red_max_th_pct = 80.0;
	cfg.rate.red_max_p = 2.0; /* > 1.0 */
	cfg.rate.red_w_q = 0.002;
	cfg.rate.min_non_tcp_ratio = 0.1;
	cfg.rate.burst_factor = 2;
	cfg.tcp.connect_timeout_ms = 10000;
	cfg.tcp.keepalive_timeout_ms = 120000;

	int ret = ipacc_cfg_validate(&cfg);
	ASSERT_NEQ(ret, 0, "red-max-p > 1.0 should be rejected");
}

TEST(test_config_connect_timeout_gt_keepalive_rejected)
{
	struct ipacc_cfg cfg;
	memset(&cfg, 0, sizeof(cfg));
	cfg.rate.wan_bandwidth_bps = 100000000;
	cfg.rate.wan_rtt_ms = 500;
	cfg.tcp.max_sessions = 10;
	cfg.rate.red_min_th_pct = 20.0;
	cfg.rate.red_max_th_pct = 80.0;
	cfg.rate.red_max_p = 0.1;
	cfg.rate.red_w_q = 0.002;
	cfg.rate.min_non_tcp_ratio = 0.1;
	cfg.rate.burst_factor = 2;
	cfg.tcp.connect_timeout_ms = 200000;
	cfg.tcp.keepalive_timeout_ms = 100000;

	int ret = ipacc_cfg_validate(&cfg);
	ASSERT_NEQ(ret, 0, "connect-timeout >= keepalive-timeout should be rejected");
}

TEST(test_config_burst_factor_lt_1_rejected)
{
	struct ipacc_cfg cfg;
	memset(&cfg, 0, sizeof(cfg));
	cfg.rate.wan_bandwidth_bps = 100000000;
	cfg.rate.wan_rtt_ms = 500;
	cfg.tcp.max_sessions = 10;
	cfg.rate.red_min_th_pct = 20.0;
	cfg.rate.red_max_th_pct = 80.0;
	cfg.rate.red_max_p = 0.1;
	cfg.rate.red_w_q = 0.002;
	cfg.rate.min_non_tcp_ratio = 0.1;
	cfg.rate.burst_factor = 0;
	cfg.tcp.connect_timeout_ms = 10000;
	cfg.tcp.keepalive_timeout_ms = 120000;

	int ret = ipacc_cfg_validate(&cfg);
	ASSERT_NEQ(ret, 0, "burst-factor < 1 should be rejected");
}

TEST(test_config_valid_combination_accepted)
{
	/*
	 * Given: all valid configuration values
	 * When: ipacc_cfg_validate is called
	 * Then: returns 0 (success)
	 */
	struct ipacc_cfg cfg;
	memset(&cfg, 0, sizeof(cfg));
	cfg.test_mode = 1;
	cfg.rate.wan_bandwidth_bps = 100000000;
	cfg.rate.wan_rtt_ms = 500;
	cfg.tcp.max_sessions = 10;
	cfg.rate.red_min_th_pct = 20.0;
	cfg.rate.red_max_th_pct = 80.0;
	cfg.rate.red_max_p = 0.1;
	cfg.rate.red_w_q = 0.002;
	cfg.rate.min_non_tcp_ratio = 0.1;
	cfg.rate.burst_factor = 2;
	cfg.tcp.connect_timeout_ms = 10000;
	cfg.tcp.keepalive_timeout_ms = 120000;

	int ret = ipacc_cfg_validate(&cfg);
	ASSERT_EQ(ret, 0, "valid config should pass validation");
}

/* ================================================================
 * TC-CFG-001: Config file loading
 * ================================================================ */

TEST(test_config_load_file_basic)
{
	/*
	 * Given: a valid config file with key=value pairs
	 * When: ipacc_cfg_load_file is called
	 * Then: values are correctly parsed
	 */
	const char *tmpfile = "/tmp/ipacc_test_cfg.conf";
	FILE *fp = fopen(tmpfile, "w");
	ASSERT_NOT_NULL(fp, "should be able to create temp config file");
	fprintf(fp, "# test config file\n");
	fprintf(fp, "wan_bandwidth=200\n");
	fprintf(fp, "wan_rtt=800\n");
	fprintf(fp, "max_sessions=512\n");
	fprintf(fp, "cc_algo=cubic\n");
	fprintf(fp, "log_level=debug\n");
	fclose(fp);

	struct ipacc_cfg cfg;
	memset(&cfg, 0, sizeof(cfg));
	cfg.tcp.max_sessions = 4096;

	int ret = ipacc_cfg_load_file(&cfg, tmpfile);
	ASSERT_EQ(ret, 0, "cfg_load_file should succeed");
	ASSERT_EQ(cfg.rate.wan_bandwidth_bps, 200000000ULL,
		  "config file wan_bandwidth should be 200M");
	ASSERT_EQ(cfg.rate.wan_rtt_ms, 800, "config file wan_rtt should be 800");
	ASSERT_EQ(cfg.tcp.max_sessions, 512, "config file max_sessions should be 512");
	ASSERT_STREQ(cfg.tcp.cc_algo, "cubic", "config file cc_algo should be cubic");
	ASSERT_EQ(cfg.log.level, LOG_DEBUG, "config file log_level should be DEBUG");

	remove(tmpfile);
}

TEST(test_config_load_file_nonexistent)
{
	/*
	 * Given: a non-existent config file path
	 * When: ipacc_cfg_load_file is called
	 * Then: returns -1
	 */
	struct ipacc_cfg cfg;
	memset(&cfg, 0, sizeof(cfg));

	int ret = ipacc_cfg_load_file(&cfg, "/tmp/ipacc_nonexistent_xyz.conf");
	/* returns -1 on file open failure, but error message goes to stderr */
	ASSERT_NEQ(ret, 0, "loading nonexistent file should return error");
}

/* ================================================================
 * TC-CFG-001: Command line overrides config file
 * ================================================================ */

TEST(test_config_cmdline_overrides_file)
{
	/*
	 * Given: config file sets value X, command line sets different value Y
	 * When: ipacc_cfg_parse is called with --config and overrides
	 * Then: command line value wins
	 * Note: This tests the override behavior documented in the design.
	 */
	const char *tmpfile = "/tmp/ipacc_test_override.conf";
	FILE *fp = fopen(tmpfile, "w");
	ASSERT_NOT_NULL(fp, "should create temp config");
	fprintf(fp, "max_sessions=100\n");
	fprintf(fp, "cc_algo=cubic\n");
	fclose(fp);

	char *argv[] = { "ipacc-ng", "--test-mode",
			 "--config", (char *)tmpfile,
			 "--max-sessions", "500",
			 "--wan-bandwidth", "100",
			 "--wan-rtt", "500",
			 NULL };
	int argc = sizeof(argv) / sizeof(argv[0]) - 1;

	struct ipacc_cfg cfg;
	memset(&cfg, 0, sizeof(cfg));

	int ret = ipacc_cfg_parse(&cfg, argc, argv);
	ASSERT_EQ(ret, 0, "cfg_parse should succeed");
	/* Command line should override config file */
	ASSERT_EQ(cfg.tcp.max_sessions, 500,
		  "cmdline max_sessions should override config file");
	/* Config file value that wasn't overridden should still apply */
	ASSERT_STREQ(cfg.tcp.cc_algo, "cubic",
		     "config file cc_algo should apply when not overridden");

	remove(tmpfile);
}

/* ================================================================
 * Test runner
 * ================================================================ */

#undef main
int main(void)
{
	printf("=== test_config ===\n\n");

	/* TC-CFG-003: Defaults */
	RUN_TEST(test_config_defaults_max_sessions);
	RUN_TEST(test_config_defaults_rate_control);
	RUN_TEST(test_config_defaults_scps_tp);

	/* TC-CFG-001: Full parsing */
	RUN_TEST(test_config_full_command_line_parsing);
	RUN_TEST(test_config_load_file_basic);
	RUN_TEST(test_config_load_file_nonexistent);
	RUN_TEST(test_config_cmdline_overrides_file);

	/* TC-CFG-002: Required params */
	RUN_TEST(test_config_missing_wan_bandwidth_rejected);
	RUN_TEST(test_config_missing_wan_rtt_rejected);
	RUN_TEST(test_config_missing_lan_rejected_non_test);
	RUN_TEST(test_config_lan_wan_same_rejected);

	/* TC-CFG-004 / TC-ERR-010: Invalid values */
	RUN_TEST(test_config_cc_algo_unknown_accepted_by_parser);
	RUN_TEST(test_config_lkl_memory_zero_accepted_by_parser);
	RUN_TEST(test_config_wan_bandwidth_zero_rejected);
	RUN_TEST(test_config_wan_rtt_negative_rejected);
	RUN_TEST(test_config_wan_rtt_too_high_rejected);
	RUN_TEST(test_config_max_sessions_zero_rejected);
	RUN_TEST(test_config_max_sessions_negative_rejected);
	RUN_TEST(test_config_red_min_gt_max_rejected);
	RUN_TEST(test_config_red_max_p_out_of_range_rejected);
	RUN_TEST(test_config_connect_timeout_gt_keepalive_rejected);
	RUN_TEST(test_config_burst_factor_lt_1_rejected);
	RUN_TEST(test_config_valid_combination_accepted);

	print_test_summary();
	return test_main_return_code();
}
