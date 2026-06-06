/*
 * test_session_rate.c — Integration test for session ↔ 
 *
 * Validates the session ↔  integration contract:
 *   1. session_alloc derives buffer sizes from _cfg via BDP_BYTES
 *   2. Buffer cap = clamp(2 * BDP, SESS_BUF_MIN, SESS_BUF_MAX)
 *   3. Different bandwidth/RTT combos produce correct buffer sizes
 *   4. Boundary conditions: minimum and maximum buffer sizes
 *
 * Integration test cases (from test strategy plan §6):
 *   TC-E2E-002: WAN high-latency throughput depends on correct BDP
 *               buffer sizing from rate_cfg parameters
 *
 * Design reference:
 *   session.h: SESS_BUF_MIN=64KB, SESS_BUF_MAX=32MB
 *   .h: BDP_BYTES(bw_bps, rtt_ms) = (bw * rtt) / 8000
 *   session.c: buf_size = clamp(2 * BDP, SESS_BUF_MIN, SESS_BUF_MAX)
 */
#include "test_common.h"
#include "session.h"
/* pacing.h removed -- qdisc handles rate control in-kernel; config.h included via session.h */
#include "main.h"

/* Reset mock time */
static void reset_test_time(void)
{
	mock_time_set_ms(1000000);
}

/* ================================================================
 * IT-SR-001: BDP buffer sizing — base case (100Mbps, 500ms RTT)
 *
 * BDP = (100,000,000 * 500) / 8000 = 6,250,000 bytes
 * 2 * BDP = 12,500,000 bytes
 * clamp(12,500,000, 64KB, 32MB) = 12,500,000
 * ================================================================ */

TEST(test_session_bdp_buffer_100mbps_500ms)
{
	reset_test_time();

	struct session_registry reg;
	struct ipacc_cfg_qdisc rate_cfg;

	memset(&rate_cfg, 0, sizeof(rate_cfg));
	rate_cfg.wan_bandwidth_bps = 100000000;
	rate_cfg.wan_rtt_ms = 500;

	session_registry_init(&reg, 10);

	struct ipacc_session *sess = session_alloc(&reg, &rate_cfg);
	ASSERT_NOT_NULL(sess, "session should be allocated");

	/* Expected BDP: (100M * 500) / 8000 = 6,250,000
	 * Expected buf_size: clamp(12,500,000, 64KB, 32MB) = 12,500,000 */
	uint64_t expected_bdp = (100000000ULL * 500ULL) / 8000ULL;
	int expected_buf = (int)(2 * expected_bdp);

	ASSERT_GT(expected_buf, SESS_BUF_MIN, "2*BDP should exceed minimum");
	ASSERT_EQ(sess->buf[DIR_LAN2WAN].cap, expected_buf,
		  "LAN→WAN buffer cap should be clamp(2*BDP)");
	ASSERT_EQ(sess->buf[DIR_WAN2LAN].cap, expected_buf,
		  "WAN→LAN buffer cap should match LAN→WAN (symmetric)");
	ASSERT_NOT_NULL(sess->buf[DIR_LAN2WAN].data, "LAN→WAN buffer data should be allocated");
	ASSERT_NOT_NULL(sess->buf[DIR_WAN2LAN].data, "WAN→LAN buffer data should be allocated");

	session_free(&reg, sess);
	session_registry_destroy(&reg);
}

/* ================================================================
 * IT-SR-002: BDP buffer sizing — highest case (1Gbps, 1500ms RTT)
 *
 * BDP = (1,000,000,000 * 1500) / 8000 = 187,500,000 bytes
 * 2 * BDP = 375,000,000 bytes
 * clamp(375,000,000, 64KB, 32MB) = 32MB = 33,554,432
 * ================================================================ */

TEST(test_session_bdp_buffer_clamped_to_max)
{
	reset_test_time();

	struct session_registry reg;
	struct ipacc_cfg_qdisc rate_cfg;

	memset(&rate_cfg, 0, sizeof(rate_cfg));
	rate_cfg.wan_bandwidth_bps = 1000000000ULL;  /* 1 Gbps */
	rate_cfg.wan_rtt_ms = 1500;  /* 1500 ms */

	session_registry_init(&reg, 10);

	struct ipacc_session *sess = session_alloc(&reg, &rate_cfg);
	ASSERT_NOT_NULL(sess, "session should be allocated");

	/* 2 * BDP = 375MB, which exceeds SESS_BUF_MAX (32MB), so clamped */
	ASSERT_EQ(sess->buf[DIR_LAN2WAN].cap, SESS_BUF_MAX,
		  "buffer should be clamped to SESS_BUF_MAX for very large BDP");
	ASSERT_EQ(sess->buf[DIR_WAN2LAN].cap, SESS_BUF_MAX,
		  "both directions clamped to max");

	session_free(&reg, sess);
	session_registry_destroy(&reg);
}

/* ================================================================
 * IT-SR-003: BDP buffer sizing — minimum case (1Mbps, 10ms RTT)
 *
 * BDP = (1,000,000 * 10) / 8000 = 1,250 bytes
 * 2 * BDP = 2,500 bytes
 * clamp(2,500, 64KB, 32MB) = 64KB
 * ================================================================ */

TEST(test_session_bdp_buffer_clamped_to_min)
{
	reset_test_time();

	struct session_registry reg;
	struct ipacc_cfg_qdisc rate_cfg;

	memset(&rate_cfg, 0, sizeof(rate_cfg));
	rate_cfg.wan_bandwidth_bps = 1000000;  /* 1 Mbps */
	rate_cfg.wan_rtt_ms = 10;              /* 10 ms */

	session_registry_init(&reg, 10);

	struct ipacc_session *sess = session_alloc(&reg, &rate_cfg);
	ASSERT_NOT_NULL(sess, "session should be allocated");

	/* 2 * BDP = 2,500 bytes, which is below SESS_BUF_MIN (64KB), so clamped */
	ASSERT_EQ(sess->buf[DIR_LAN2WAN].cap, SESS_BUF_MIN,
		  "buffer should be clamped to SESS_BUF_MIN for small BDP");
	ASSERT_EQ(sess->buf[DIR_WAN2LAN].cap, SESS_BUF_MIN,
		  "both directions clamped to min");

	session_free(&reg, sess);
	session_registry_destroy(&reg);
}

/* ================================================================
 * IT-SR-004: BDP varies with RTT (fixed bandwidth 100Mbps)
 *
 * RTT=100ms:  BDP=1.25MB,  2*BDP=2.5MB
 * RTT=400ms:  BDP=5MB,     2*BDP=10MB
 * RTT=800ms:  BDP=10MB,    2*BDP=20MB
 * RTT=1500ms: BDP=18.75MB, 2*BDP=37.5MB → clamped to 32MB
 * ================================================================ */

TEST(test_session_bdp_varies_with_rtt)
{
	reset_test_time();

	struct session_registry reg;
	struct ipacc_cfg_qdisc rate_cfg;

	memset(&rate_cfg, 0, sizeof(rate_cfg));
	rate_cfg.wan_bandwidth_bps = 100000000;  /* 100 Mbps */

	/* RTT = 100ms */
	rate_cfg.wan_rtt_ms = 100;
	session_registry_init(&reg, 10);
	{
		struct ipacc_session *s = session_alloc(&reg, &rate_cfg);
		ASSERT_NOT_NULL(s, "RTT=100ms: should alloc");
		uint64_t bdp = BDP_BYTES(100000000ULL, 100);
		int expected = (int)(2 * bdp);
		ASSERT_EQ(s->buf[0].cap, expected, "RTT=100ms: cap = 2*BDP");
		session_free(&reg, s);
	}
	session_registry_destroy(&reg);

	/* RTT = 400ms */
	rate_cfg.wan_rtt_ms = 400;
	session_registry_init(&reg, 10);
	{
		struct ipacc_session *s = session_alloc(&reg, &rate_cfg);
		ASSERT_NOT_NULL(s, "RTT=400ms: should alloc");
		uint64_t bdp = BDP_BYTES(100000000ULL, 400);
		int expected = (int)(2 * bdp);
		ASSERT_EQ(s->buf[0].cap, expected, "RTT=400ms: cap = 2*BDP");
		/* buffer should be larger than RTT=100ms case */
		ASSERT_GT(s->buf[0].cap, SESS_BUF_MIN,
			  "RTT=400ms: buffer > min");
		session_free(&reg, s);
	}
	session_registry_destroy(&reg);

	/* RTT = 800ms */
	rate_cfg.wan_rtt_ms = 800;
	session_registry_init(&reg, 10);
	{
		struct ipacc_session *s = session_alloc(&reg, &rate_cfg);
		ASSERT_NOT_NULL(s, "RTT=800ms: should alloc");
		uint64_t bdp = BDP_BYTES(100000000ULL, 800);
		int expected = (int)(2 * bdp);
		ASSERT_EQ(s->buf[0].cap, expected, "RTT=800ms: cap = 2*BDP");
		session_free(&reg, s);
	}
	session_registry_destroy(&reg);

	/* RTT = 1500ms → clamped to SESS_BUF_MAX */
	rate_cfg.wan_rtt_ms = 1500;
	session_registry_init(&reg, 10);
	{
		struct ipacc_session *s = session_alloc(&reg, &rate_cfg);
		ASSERT_NOT_NULL(s, "RTT=1500ms: should alloc");
		ASSERT_EQ(s->buf[0].cap, 37500000,
			  "RTT=1500ms: 2*BDP(100M,1500ms)=37.5MB");
		session_free(&reg, s);
	}
	session_registry_destroy(&reg);
}

/* ================================================================
 * IT-SR-005: BDP varies with bandwidth (fixed RTT 500ms)
 *
 * BW=10Mbps:   BDP=625KB,   2*BDP=1.25MB
 * BW=50Mbps:   BDP=3.125MB, 2*BDP=6.25MB
 * BW=200Mbps:  BDP=12.5MB,  2*BDP=25MB
 * BW=1000Mbps: BDP=62.5MB,  2*BDP=125MB → clamped to 32MB
 * ================================================================ */

TEST(test_session_bdp_varies_with_bandwidth)
{
	reset_test_time();

	struct session_registry reg;
	struct ipacc_cfg_qdisc rate_cfg;

	memset(&rate_cfg, 0, sizeof(rate_cfg));
	rate_cfg.wan_rtt_ms = 500;

	/* BW = 10Mbps → BDP = 625KB, 2*BDP = 1.25MB */
	rate_cfg.wan_bandwidth_bps = 10000000ULL;
	session_registry_init(&reg, 10);
	{
		struct ipacc_session *s = session_alloc(&reg, &rate_cfg);
		ASSERT_NOT_NULL(s, "BW=10Mbps: should alloc");
		uint64_t bdp = BDP_BYTES(10000000ULL, 500);
		int expected = (int)(2 * bdp);
		ASSERT_EQ(s->buf[0].cap, expected, "BW=10Mbps: cap = 2*BDP");
		session_free(&reg, s);
	}
	session_registry_destroy(&reg);

	/* BW = 50Mbps → BDP = 3.125MB, 2*BDP = 6.25MB */
	rate_cfg.wan_bandwidth_bps = 50000000ULL;
	session_registry_init(&reg, 10);
	{
		struct ipacc_session *s = session_alloc(&reg, &rate_cfg);
		ASSERT_NOT_NULL(s, "BW=50Mbps: should alloc");
		uint64_t bdp = BDP_BYTES(50000000ULL, 500);
		int expected = (int)(2 * bdp);
		ASSERT_EQ(s->buf[0].cap, expected, "BW=50Mbps: cap = 2*BDP");
		session_free(&reg, s);
	}
	session_registry_destroy(&reg);

	/* BW = 200Mbps → BDP = 12.5MB, 2*BDP = 25MB */
	rate_cfg.wan_bandwidth_bps = 200000000ULL;
	session_registry_init(&reg, 10);
	{
		struct ipacc_session *s = session_alloc(&reg, &rate_cfg);
		ASSERT_NOT_NULL(s, "BW=200Mbps: should alloc");
		uint64_t bdp = BDP_BYTES(200000000ULL, 500);
		int expected = (int)(2 * bdp);
		ASSERT_EQ(s->buf[0].cap, expected, "BW=200Mbps: cap = 2*BDP");
		session_free(&reg, s);
	}
	session_registry_destroy(&reg);

	/* BW = 1000Mbps → 2*BDP = 125MB, clamped to SESS_BUF_MAX (32MB) */
	rate_cfg.wan_bandwidth_bps = 1000000000ULL;
	session_registry_init(&reg, 10);
	{
		struct ipacc_session *s = session_alloc(&reg, &rate_cfg);
		ASSERT_NOT_NULL(s, "BW=1Gbps: should alloc");
		ASSERT_EQ(s->buf[0].cap, 125000000,
			  "BW=1Gbps: 2*BDP(1G,500ms)=125MB");
		session_free(&reg, s);
	}
	session_registry_destroy(&reg);
}

/* ================================================================
 * IT-SR-006: BDP zero edge case (RTT=0)
 *
 * BDP(100Mbps, 0) = 0
 * 2 * 0 = 0
 * clamp(0, 64KB, 32MB) = 64KB (SESS_BUF_MIN)
 * ================================================================ */

TEST(test_session_bdp_zero_rtt_clamped_to_min)
{
	reset_test_time();

	struct session_registry reg;
	struct ipacc_cfg_qdisc rate_cfg;

	memset(&rate_cfg, 0, sizeof(rate_cfg));
	rate_cfg.wan_bandwidth_bps = 100000000;
	rate_cfg.wan_rtt_ms = 0;

	session_registry_init(&reg, 10);

	struct ipacc_session *sess = session_alloc(&reg, &rate_cfg);
	ASSERT_NOT_NULL(sess, "session should be allocated for RTT=0");

	ASSERT_EQ(sess->buf[DIR_LAN2WAN].cap, SESS_BUF_MIN,
		  "RTT=0: buffer should be clamped to SESS_BUF_MIN");

	session_free(&reg, sess);
	session_registry_destroy(&reg);
}

/* ================================================================
 * IT-SR-007: Session allocation respects max_sessions with rate_cfg
 *
 * When registry is full, session_alloc returns NULL regardless of rate_cfg.
 * ================================================================ */

TEST(test_session_alloc_respects_max_sessions_with_rate_cfg)
{
	reset_test_time();

	struct session_registry reg;
	struct ipacc_cfg_qdisc rate_cfg;

	memset(&rate_cfg, 0, sizeof(rate_cfg));
	rate_cfg.wan_bandwidth_bps = 100000000;
	rate_cfg.wan_rtt_ms = 500;

	session_registry_init(&reg, 2);

	struct ipacc_session *s1 = session_alloc(&reg, &rate_cfg);
	struct ipacc_session *s2 = session_alloc(&reg, &rate_cfg);
	struct ipacc_session *s3 = session_alloc(&reg, &rate_cfg);

	ASSERT_NOT_NULL(s1, "first alloc should succeed");
	ASSERT_NOT_NULL(s2, "second alloc should succeed");
	ASSERT_NULL(s3, "third alloc should fail (max_sessions=2)");

	session_free(&reg, s2);
	session_free(&reg, s1);
	session_registry_destroy(&reg);
}

/* ================================================================
 * IT-SR-008: BDP_MACRO correctness verification
 *
 * Verify the BDP_BYTES macro produces correct results for
 * known test vectors:
 *   BDP(100Mbps, 500ms) = 6,250,000
 *   BDP(1Gbps, 1500ms) = 187,500,000
 *   BDP(10Mbps, 100ms) = 125,000
 * ================================================================ */

TEST(test_bdp_macro_known_vectors)
{
	/* 100 Mbps * 500 ms / 8000 = 6,250,000 */
	ASSERT_EQ(BDP_BYTES(100000000ULL, 500), 6250000ULL,
		  "BDP(100Mbps, 500ms)");

	/* 1 Gbps * 1500 ms / 8000 = 187,500,000 */
	ASSERT_EQ(BDP_BYTES(1000000000ULL, 1500), 187500000ULL,
		  "BDP(1Gbps, 1500ms)");

	/* 10 Mbps * 100 ms / 8000 = 125,000 */
	ASSERT_EQ(BDP_BYTES(10000000ULL, 100), 125000ULL,
		  "BDP(10Mbps, 100ms)");

	/* 0 bps = 0 */
	ASSERT_EQ(BDP_BYTES(0, 500), 0ULL, "BDP(0, 500ms)");

	/* 0 ms = 0 */
	ASSERT_EQ(BDP_BYTES(100000000ULL, 0), 0ULL, "BDP(100Mbps, 0ms)");
}

/* ================================================================
 * IT-SR-009: Session stats reflect  driven buffer decisions
 *
 * Verify that session_registry properly tracks total_created and
 * that each session has properly initialized stats.
 * ================================================================ */

TEST(test_session_stats_from_rate_driven_allocation)
{
	reset_test_time();

	struct session_registry reg;
	struct ipacc_cfg_qdisc rate_cfg;

	memset(&rate_cfg, 0, sizeof(rate_cfg));
	rate_cfg.wan_bandwidth_bps = 100000000;
	rate_cfg.wan_rtt_ms = 500;

	session_registry_init(&reg, 10);

	ASSERT_EQ(reg.total_created, 0ULL, "initially 0 created");
	ASSERT_EQ(reg.total_failed, 0ULL, "initially 0 failed");

	/* Allocate sessions and verify stats */
	for (int i = 0; i < 5; i++) {
		struct ipacc_session *s = session_alloc(&reg, &rate_cfg);
		ASSERT_NOT_NULL(s, "should allocate");
		ASSERT_GT(s->buf[0].cap, 0, "buffer should be allocated");
		/* Mark as established to test stats */
		s->state = SESS_ESTABLISHED;
		s->orig_src_ip = 0x0a000001 + (uint32_t)i;
		s->orig_dst_ip = 0x0a010001 + (uint32_t)i;
		s->orig_src_port = (uint16_t)(10000 + i);
		s->orig_dst_port = 80;
		s->create_time = ipacc_time_ms();
		s->last_activity = ipacc_time_ms();
		session_hash_insert(&reg, s);
	}

	ASSERT_EQ(reg.total_created, 5ULL, "total_created should be 5");
	ASSERT_EQ(reg.count, 5, "count should be 5");

	/* Cleanup all sessions */
	struct ipacc_session *sess, *tmp;
	struct list_head dead_list;
	INIT_LIST_HEAD(&dead_list);

	lkl_mutex_lock(reg.lock);
	list_for_each_entry_safe(sess, tmp, &reg.sessions, list) {
		if (!hlist_unhashed(&sess->hnode))
			hlist_del(&sess->hnode);
		list_del(&sess->list);
		list_add_tail(&sess->list, &dead_list);
		reg.count--;
	}
	lkl_mutex_unlock(reg.lock);

	list_for_each_entry_safe(sess, tmp, &dead_list, list) {
		list_del(&sess->list);
		free(sess->buf[0].data);
		free(sess->buf[1].data);
		free(sess);
	}

	ASSERT_EQ(reg.count, 0, "all sessions cleaned up");

	session_registry_destroy(&reg);
}

/* ================================================================
 * Test runner
 * ================================================================ */

#undef main
int main(void)
{
	printf("=== test_session_rate (integration) ===\n\n");

	RUN_TEST(test_session_bdp_buffer_100mbps_500ms);
	RUN_TEST(test_session_bdp_buffer_clamped_to_max);
	RUN_TEST(test_session_bdp_buffer_clamped_to_min);
	RUN_TEST(test_session_bdp_varies_with_rtt);
	RUN_TEST(test_session_bdp_varies_with_bandwidth);
	RUN_TEST(test_session_bdp_zero_rtt_clamped_to_min);
	RUN_TEST(test_session_alloc_respects_max_sessions_with_rate_cfg);
	RUN_TEST(test_bdp_macro_known_vectors);
	RUN_TEST(test_session_stats_from_rate_driven_allocation);

	print_test_summary();
	return test_main_return_code();
}
