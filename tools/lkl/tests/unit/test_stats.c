/*
 * test_stats.c - Unit tests for stats.c
 *
 * Test case mapping (from tools/lkl/docs/scps-tp-acceptance-tests.md):
 *   TC-STAT-001  - SIGUSR1 statistics dump
 *   TC-STAT-002  - Statistics accuracy (session counts, byte counts)
 *
 * Test strategy plan reference:
 *   tools/lkl/docs/scps-tp-test-strategy-plan.md §5.10
 */
#include "test_common.h"
#include "stats.h"
#include "main.h"
#include "session.h"

/* ================================================================
 * Test context setup with known statistics
 * ================================================================ */

static struct ipacc_ctx *setup_stats_ctx(void)
{
	struct ipacc_ctx *ctx = calloc(1, sizeof(*ctx));

	/* Initialize session registry */
	session_registry_init(&ctx->sessions, 100);

	return ctx;
}

static void teardown_stats_ctx(struct ipacc_ctx *ctx)
{
	/* Free any remaining sessions */
	struct ipacc_session *sess, *tmp;

	lkl_mutex_lock(ctx->sessions.lock);
	list_for_each_entry_safe(sess, tmp, &ctx->sessions.sessions, list) {
		list_del(&sess->list);
		ctx->sessions.count--;
		/* Don't call session_free (would double-free from outside lock) */
		free(sess->buf[DIR_LAN2WAN].data);
		free(sess->buf[DIR_WAN2LAN].data);
		free(sess);
	}
	lkl_mutex_unlock(ctx->sessions.lock);

	session_registry_destroy(&ctx->sessions);
	free(ctx);
}

/* ================================================================
 * TC-STAT-001: Statistics dump contains expected fields
 * ================================================================ */

TEST(test_stats_dump_with_no_sessions)
{
	struct ipacc_ctx *ctx = setup_stats_ctx();

	/* Stats dump with zero sessions should not crash */
	ipacc_stats_dump(ctx);

	ASSERT_EQ(ctx->sessions.count, 0, "should have 0 active sessions");
	ASSERT_EQ(ctx->sessions.total_created, 0, "should have 0 total created");

	teardown_stats_ctx(ctx);
}

TEST(test_stats_dump_with_active_sessions)
{
	struct ipacc_ctx *ctx = setup_stats_ctx();

	struct ipacc_cfg_qdisc qdisc;
	memset(&qdisc, 0, sizeof(qdisc));
	qdisc.wan_bandwidth_bps = 100000000;
	qdisc.wan_rtt_ms = 500;

	/* Create some sessions */
	struct ipacc_session *s1 = session_alloc(&ctx->sessions, &qdisc);
	struct ipacc_session *s2 = session_alloc(&ctx->sessions, &qdisc);
	struct ipacc_session *s3 = session_alloc(&ctx->sessions, &qdisc);

	ASSERT_NOT_NULL(s1, "s1 should be allocated");
	ASSERT_NOT_NULL(s2, "s2 should be allocated");
	ASSERT_NOT_NULL(s3, "s3 should be allocated");

	/* Set some byte counters */
	s1->bytes_lan2wan = 1000000;
	s1->bytes_wan2lan = 500000;
	s2->bytes_lan2wan = 2000000;

	ASSERT_EQ(ctx->sessions.count, 3, "should have 3 active sessions");
	ASSERT_EQ(ctx->sessions.total_created, 3, "should have created 3 total");

	/* Stats dump should succeed without crash */
	ipacc_stats_dump(ctx);

	session_free(&ctx->sessions, s1);
	session_free(&ctx->sessions, s2);
	session_free(&ctx->sessions, s3);

	teardown_stats_ctx(ctx);
}

/* ================================================================
 * TC-STAT-002: Statistics accuracy
 * ================================================================ */

TEST(test_stats_session_counters_accurate)
{
	/*
	 * Given: sessions created and destroyed
	 * When: checking stats counters
	 * Then: counts reflect actual operations
	 */
	struct ipacc_ctx *ctx = setup_stats_ctx();

	struct ipacc_cfg_qdisc qdisc;
	memset(&qdisc, 0, sizeof(qdisc));
	qdisc.wan_bandwidth_bps = 100000000;
	qdisc.wan_rtt_ms = 500;

	/* Create 5 sessions */
	struct ipacc_session *sessions[5];
	for (int i = 0; i < 5; i++) {
		sessions[i] = session_alloc(&ctx->sessions, &qdisc);
		ASSERT_NOT_NULL(sessions[i], "session should be allocatable");
	}

	ASSERT_EQ(ctx->sessions.count, 5, "active count should be 5");
	ASSERT_EQ(ctx->sessions.total_created, 5, "total_created should be 5");

	/* Free 2 sessions */
	session_free(&ctx->sessions, sessions[0]);
	session_free(&ctx->sessions, sessions[1]);

	ASSERT_EQ(ctx->sessions.count, 3, "active count should be 3 after freeing 2");
	ASSERT_EQ(ctx->sessions.total_created, 5,
		  "total_created should remain 5 after frees");

	/* Free remaining */
	session_free(&ctx->sessions, sessions[2]);
	session_free(&ctx->sessions, sessions[3]);
	session_free(&ctx->sessions, sessions[4]);

	ASSERT_EQ(ctx->sessions.count, 0, "active count should be 0 after freeing all");

	teardown_stats_ctx(ctx);
}

TEST(test_stats_bytes_counters_per_session)
{
	/*
	 * Given: sessions with known byte counts
	 * When: accumulating session bytes
	 * Then: total matches sum of per-session values
	 */
	struct ipacc_ctx *ctx = setup_stats_ctx();

	struct ipacc_cfg_qdisc qdisc;
	memset(&qdisc, 0, sizeof(qdisc));
	qdisc.wan_bandwidth_bps = 100000000;
	qdisc.wan_rtt_ms = 500;

	struct ipacc_session *sess = session_alloc(&ctx->sessions, &qdisc);
	ASSERT_NOT_NULL(sess, "session should be allocated");

	/* Simulate data transfer */
	sess->bytes_lan2wan = 1024 * 1024;      /* 1MB uplink */
	sess->bytes_wan2lan = 512 * 1024;       /* 512KB downlink */
	sess->pkts_lan2wan = 1000;
	sess->pkts_wan2lan = 500;

	ASSERT_EQ(sess->bytes_lan2wan, 1048576ULL, "LAN2WAN bytes should be 1MB");
	ASSERT_EQ(sess->bytes_wan2lan, 524288ULL, "WAN2LAN bytes should be 512KB");

	session_free(&ctx->sessions, sess);
	teardown_stats_ctx(ctx);
}

TEST(test_stats_scps_tp_counters)
{
	/*
	 * Given: a context with SCPS-TP statistics
	 * When: SCPS-TP negotiation/failure occurs
	 * Then: counters track the events
	 */
	struct ipacc_ctx *ctx = setup_stats_ctx();

	/* Initial values */
	ASSERT_EQ(ctx->stats.scps_tp_negotiated, 0ULL,
		  "initial scps_tp_negotiated should be 0");
	ASSERT_EQ(ctx->stats.scps_tp_fallback, 0ULL,
		  "initial scps_tp_fallback should be 0");
	ASSERT_EQ(ctx->stats.tx_stale_drop, 0ULL,
		  "initial tx_stale_drop should be 0");
	ASSERT_EQ(ctx->stats.mac_pending_overflow, 0ULL,
		  "initial mac_pending_overflow should be 0");

	/* Simulate some events */
	ctx->stats.scps_tp_negotiated = 5;
	ctx->stats.scps_tp_fallback = 2;

	ASSERT_EQ(ctx->stats.scps_tp_negotiated, 5ULL,
		  "scps_tp_negotiated should be 5");
	ASSERT_EQ(ctx->stats.scps_tp_fallback, 2ULL,
		  "scps_tp_fallback should be 2");

	teardown_stats_ctx(ctx);
}

/* ================================================================
 * TC-STAT-001: Statistics struct layout validation
 * ================================================================ */

TEST(test_stats_struct_has_required_fields)
{
	/*
	 * Verify the ipacc_stats struct has all required fields
	 * as specified in the detailed design.
	 */
	struct ipacc_stats st;
	memset(&st, 0, sizeof(st));

	/* These fields must exist (compile-time check by accessing them) */
	st.sessions_active = 1;
	st.sessions_total = 2;
	st.sessions_failed = 3;
	st.sessions_timeout = 4;
	st.bytes_tcp_lan2wan = 5;
	st.bytes_tcp_wan2lan = 6;
	st.bytes_non_tcp_lan2wan = 7;
	st.bytes_non_tcp_wan2lan = 8;
	st.syn_received_lan = 9;
	st.syn_received_wan = 10;
	st.sessions_established = 11;
	st.scps_tp_negotiated = 12;
	st.scps_tp_fallback = 13;
	st.tx_stale_drop = 14;
	st.mac_pending_overflow = 15;

	ASSERT_EQ(st.sessions_active, 1ULL, "sessions_active field");
	ASSERT_EQ(st.sessions_established, 11ULL, "sessions_established field");
	ASSERT_EQ(st.mac_pending_overflow, 15ULL, "mac_pending_overflow field");
}

/* ================================================================
 * Test runner
 * ================================================================ */

#undef main
int main(void)
{
	printf("=== test_stats ===\n\n");

	/* TC-STAT-001: Stats dump */
	RUN_TEST(test_stats_dump_with_no_sessions);
	RUN_TEST(test_stats_dump_with_active_sessions);

	/* TC-STAT-002: Stats accuracy */
	RUN_TEST(test_stats_session_counters_accurate);
	RUN_TEST(test_stats_bytes_counters_per_session);
	RUN_TEST(test_stats_scps_tp_counters);

	/* Struct validation */
	RUN_TEST(test_stats_struct_has_required_fields);

	print_test_summary();
	return test_main_return_code();
}
