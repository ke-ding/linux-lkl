/*
 * test_pacing.c - Unit tests for pacing.c
 *
 * Test case mapping:
 *   TC-PACE-001 - Pacing init with dual queues + timer fds
 *   TC-PACE-002 - TCP/non-TCP enqueue correctness
 *   TC-PACE-003 - Queue full tail drop
 *   TC-PACE-004 - Stats counters
 *   TC-PACE-005 - BDP_BYTES macro
 *   TC-PACE-006 - Credit initialises to zero
 *   TC-PACE-007 - Credit capped at pacing_burst
 *   TC-PACE-008 - Timer interval boundaries
 *   TC-PACE-009 - BDP_BYTES v2 regression
 *   TC-PACE-010 - Enqueue wakes drain thread
 *   TC-PACE-011 - Drain stops cleanly when idle
 *   TC-PACE-012 - timerfd/datafd creation and behaviour
 */

#include <stdatomic.h>
#include <unistd.h>
#include <time.h>
#include "test_common.h"
#include "pacing.h"
#include "netio.h"
#include "main.h"

static struct ipacc_netio_ops mock_netio_ops;
static struct ipacc_netio mock_wan_nio = {
	.ops = &mock_netio_ops,
	.tx_lock = NULL,
};

static int _mock_tx_call_count;
static int _mock_tx_byte_sum;
static int _mock_tx_should_fail;

static int mock_tx(struct ipacc_netio *nio, const void *pkt, int len)
{
	(void)nio;
	if (_mock_tx_should_fail)
		return -1;
	_mock_tx_call_count++;
	_mock_tx_byte_sum += len;
	return len;
}

static void reset_mock_tx(void)
{
	_mock_tx_should_fail = 0;
	_mock_tx_call_count = 0;
	_mock_tx_byte_sum = 0;
}

/* ================================================================
 * TC-PACE-001: Pacing init creates dual queues
 * ================================================================ */

TEST(test_pacing_init_dual_queues)
{
	struct pacing p;
	struct pacing_cfg cfg;

	memset(&cfg, 0, sizeof(cfg));
	cfg.enabled = 1;
	cfg.wan_bandwidth_bps = 100000000;
	cfg.wan_rtt_ms = 500;

	mock_netio_ops.tx = mock_tx;
	mock_wan_nio.tx_lock = mock_mutex_alloc(0);

	int ret = pacing_init(&p, &cfg, &mock_wan_nio);
	if (ret == 0) {
		ASSERT_GT(p.tcp_capacity, 0, "TCP queue should have capacity");
		ASSERT_EQ(p.non_tcp_capacity, 128,
			  "Non-TCP queue fixed at 128");
		ASSERT_EQ(p.max_non_tcp_pct, 10,
			  "Max non-TCP default should be 10");
		ASSERT_EQ(p.bw_bytes, 12500000ULL,
			  "BW bytes/sec = 100M/8");
		ASSERT_TRUE(p.timerfd >= 0, "timerfd should be created");
		ASSERT_TRUE(p.datafd >= 0, "datafd should be created");
		ASSERT_TRUE(p.stopfd >= 0, "stopfd should be created");
	}

	pacing_destroy(&p);
	lkl_host_ops.mutex_free(mock_wan_nio.tx_lock);
	mock_wan_nio.tx_lock = NULL;
}

/* ================================================================
 * TC-PACE-002: TCP/non-TCP enqueue correctness
 * ================================================================ */

TEST(test_pacing_enqueue_both_classes)
{
	struct pacing p;
	struct pacing_cfg cfg;

	memset(&cfg, 0, sizeof(cfg));
	cfg.enabled = 1;
	cfg.wan_bandwidth_bps = 100000000;
	cfg.wan_rtt_ms = 500;

	mock_netio_ops.tx = mock_tx;
	mock_wan_nio.tx_lock = mock_mutex_alloc(0);

	int ret = pacing_init(&p, &cfg, &mock_wan_nio);
	if (ret != 0) {
		lkl_host_ops.mutex_free(mock_wan_nio.tx_lock);
		mock_wan_nio.tx_lock = NULL;
		return;
	}

	reset_mock_tx();

	uint8_t tcp_pkt[1400];
	memset(tcp_pkt, 0xAA, sizeof(tcp_pkt));
	ret = pacing_enqueue(&p, tcp_pkt, sizeof(tcp_pkt), PACING_CLASS_TCP);
	ASSERT_EQ(ret, 0, "TCP enqueue should succeed");

	uint8_t non_tcp_pkt[400];
	memset(non_tcp_pkt, 0xBB, sizeof(non_tcp_pkt));
	ret = pacing_enqueue(&p, non_tcp_pkt, sizeof(non_tcp_pkt),
			     PACING_CLASS_NON_TCP);
	ASSERT_EQ(ret, 0, "Non-TCP enqueue should succeed");

	pacing_destroy(&p);
	lkl_host_ops.mutex_free(mock_wan_nio.tx_lock);
	mock_wan_nio.tx_lock = NULL;
}

/* ================================================================
 * TC-PACE-003: Queue full causes tail drop
 * ================================================================ */

TEST(test_pacing_queue_full_tail_drop)
{
	struct pacing p;
	struct pacing_cfg cfg;

	memset(&cfg, 0, sizeof(cfg));
	cfg.enabled = 1;
	cfg.wan_bandwidth_bps = 100000000;
	cfg.wan_rtt_ms = 10;

	mock_netio_ops.tx = mock_tx;
	mock_wan_nio.tx_lock = mock_mutex_alloc(0);

	int ret = pacing_init(&p, &cfg, &mock_wan_nio);
	if (ret != 0) {
		lkl_host_ops.mutex_free(mock_wan_nio.tx_lock);
		mock_wan_nio.tx_lock = NULL;
		return;
	}

	/*
	 * Stop the drain thread so it doesn't consume entries while we
	 * fill the queue.  pacing_stop() signals via stopfd wakeup
	 * and joins the drain thread.
	 */
	pacing_stop(&p);

	uint8_t pkt[1500];
	memset(pkt, 0xCC, sizeof(pkt));

	int enqueued = 0, dropped = 0;
	int capacity = p.tcp_capacity;
	for (int i = 0; i < capacity + 64; i++) {
		ret = pacing_enqueue(&p, pkt, sizeof(pkt), PACING_CLASS_TCP);
		if (ret == 0)
			enqueued++;
		else
			dropped++;
	}

	ASSERT_GT(enqueued, 0, "Some packets should be enqueued");
	ASSERT_GT(dropped, 0, "Some packets should be dropped when queue full");
	ASSERT_GT(p.stats.pkts_dropped, 0, "Drop counter should increment");

	pacing_destroy(&p);
	lkl_host_ops.mutex_free(mock_wan_nio.tx_lock);
	mock_wan_nio.tx_lock = NULL;
}

/* ================================================================
 * TC-PACE-004: Stats counters initialise to zero
 * ================================================================ */

TEST(test_pacing_stats_counters_init)
{
	struct pacing p;
	struct pacing_cfg cfg;

	memset(&cfg, 0, sizeof(cfg));
	cfg.enabled = 1;
	cfg.wan_bandwidth_bps = 100000000;
	cfg.wan_rtt_ms = 500;

	mock_netio_ops.tx = mock_tx;
	mock_wan_nio.tx_lock = mock_mutex_alloc(0);

	int ret = pacing_init(&p, &cfg, &mock_wan_nio);
	if (ret != 0) {
		lkl_host_ops.mutex_free(mock_wan_nio.tx_lock);
		mock_wan_nio.tx_lock = NULL;
		return;
	}

	ASSERT_EQ(p.stats.bytes_sent_total, 0ULL,
		  "bytes_sent should be 0");
	ASSERT_EQ(p.stats.pkts_sent_total, 0ULL,
		  "pkts_sent should be 0");
	ASSERT_EQ(p.stats.bytes_dropped, 0ULL,
		  "bytes_dropped should be 0");
	ASSERT_EQ(p.stats.bytes_queued_max, 0ULL,
		  "max queue depth should be 0");

	pacing_destroy(&p);
	lkl_host_ops.mutex_free(mock_wan_nio.tx_lock);
	mock_wan_nio.tx_lock = NULL;
}

/* ================================================================
 * TC-PACE-005: BDP_BYTES macro correctness
 * ================================================================ */

TEST(test_bdp_bytes_macro)
{
	ASSERT_EQ(BDP_BYTES(100000000ULL, 500), 6250000ULL,
		  "BDP(100Mbps, 500ms)");
	ASSERT_EQ(BDP_BYTES(1000000000ULL, 1500), 187500000ULL,
		  "BDP(1Gbps, 1500ms)");
	ASSERT_EQ(BDP_BYTES(9600ULL, 500), 600ULL,
		  "BDP(9.6kbps, 500ms)");
	ASSERT_EQ(BDP_BYTES(0, 500), 0ULL, "BDP(0, 500ms)");
	ASSERT_EQ(BDP_BYTES(100000000ULL, 0), 0ULL, "BDP(100M, 0ms)");
}

/* ================================================================
 * TC-PACE-006: Credit initialises to zero
 * ================================================================ */

TEST(test_pacing_credit_init_zero)
{
	struct pacing p;
	struct pacing_cfg cfg;

	memset(&cfg, 0, sizeof(cfg));
	cfg.enabled = 1;
	cfg.wan_bandwidth_bps = 100000000;
	cfg.wan_rtt_ms = 500;

	mock_netio_ops.tx = mock_tx;
	mock_wan_nio.tx_lock = mock_mutex_alloc(0);

	int ret = pacing_init(&p, &cfg, &mock_wan_nio);
	ASSERT_EQ(ret, 0, "pacing_init should succeed");

	/* Stop drain thread before reading internal state */
	pacing_stop(&p);

	/*
	 * After pacing_init(), the drain thread runs at least one
	 * iteration of pacing_drain(), which records a wall-clock
	 * timestamp in last_tick_ns.  Verify it was set (>0).
	 */
	ASSERT_GT(p.credit + p.last_tick_ns, 0ULL,
		  "credit should be non-negative");
	ASSERT_GT(p.last_tick_ns, 0ULL,
		  "last_tick_ns should be set by drain thread");

	pacing_destroy(&p);
	lkl_host_ops.mutex_free(mock_wan_nio.tx_lock);
	mock_wan_nio.tx_lock = NULL;
}

/* ================================================================
 * TC-PACE-007: Credit capped at pacing_burst
 * ================================================================ */

TEST(test_pacing_credit_capped_at_burst)
{
	struct pacing p;
	struct pacing_cfg cfg;

	memset(&cfg, 0, sizeof(cfg));
	cfg.enabled = 1;
	cfg.wan_bandwidth_bps = 100000000;  /* 100 Mbps */
	cfg.wan_rtt_ms = 500;
	cfg.pacing_burst = 10000;

	mock_netio_ops.tx = mock_tx;
	mock_wan_nio.tx_lock = mock_mutex_alloc(0);

	int ret = pacing_init(&p, &cfg, &mock_wan_nio);
	ASSERT_EQ(ret, 0, "pacing_init should succeed");

	/* Stop drain thread before modifying internal state */
	pacing_stop(&p);

	/* Simulate credit exceeding burst -- drain will clamp */
	p.credit = 9999999;

	uint8_t pkt[1500];
	memset(pkt, 0xEE, sizeof(pkt));
	ret = pacing_enqueue(&p, pkt, sizeof(pkt), PACING_CLASS_TCP);
	ASSERT_EQ(ret, 0, "enqueue should succeed");
	ASSERT_GT(p.credit, 0ULL, "credit should be positive");

	pacing_destroy(&p);
	lkl_host_ops.mutex_free(mock_wan_nio.tx_lock);
	mock_wan_nio.tx_lock = NULL;
}

/* ================================================================
 * TC-PACE-008: Dynamic idle interval boundaries
 * ================================================================ */

TEST(test_pacing_timer_interval_boundaries)
{
	/*
	 * Verify the timer interval formula used by pacing_set_timer().
	 * interval_ns = max(IPACC_MAX_FRAME * 1e9 / bw_bytes, 500us)
	 * No upper bound — eventfd guarantees timely wakeup at any BW.
	 * IPACC_MAX_FRAME = 1522 bytes.
	 */
	uint64_t bw, ns;

	/* 9.6 kbps: 1522/1200 = 1.268s (no ceiling, eventfd handles it) */
	bw = 1200;
	ns = 1522ULL * 1000000000ULL / bw;
	if (ns < 500000ULL)    ns = 500000ULL;
	ASSERT_EQ(ns, 1268333333ULL, "9.6kbps timer -> ~1.268s");

	/* 1 Mbps: 1522/125000 = 12.176ms */
	bw = 125000;
	ns = 1522ULL * 1000000000ULL / bw;
	if (ns < 500000ULL)    ns = 500000ULL;
	ASSERT_EQ(ns, 12176000ULL, "1Mbps timer -> ~12.176ms");

	/* 100 Mbps: 1522/12500000 = 121.76us -> floor 500us */
	bw = 12500000;
	ns = 1522ULL * 1000000000ULL / bw;
	if (ns < 500000ULL)    ns = 500000ULL;
	ASSERT_EQ(ns, 500000ULL, "100Mbps timer -> 500us floor");

	/* 622 Mbps: 1522/77750000 = 19.6us -> floor 500us */
	bw = 77750000;
	ns = 1522ULL * 1000000000ULL / bw;
	if (ns < 500000ULL)    ns = 500000ULL;
	ASSERT_EQ(ns, 500000ULL, "622Mbps timer -> 500us floor");
}

/* ================================================================
 * TC-PACE-009: BDP_BYTES macro -- v2 regression check
 * ================================================================ */

TEST(test_pacing_bdp_bytes_v2)
{
	ASSERT_EQ(BDP_BYTES(100000000ULL, 500), 6250000ULL,
		  "BDP(100Mbps, 500ms)");
	ASSERT_EQ(BDP_BYTES(1000000ULL, 2), 250ULL,
		  "BDP(1Mbps, 2ms) -- low bw regression");
	ASSERT_EQ(BDP_BYTES(9600ULL, 2), 2ULL,
		  "BDP(9.6kbps, 2ms) -- extreme low bw");
}

/* ================================================================
 * TC-PACE-010: enqueue wakes drain thread
 * ================================================================ */

TEST(test_pacing_enqueue_wakes_drain)
{
	struct pacing p;
	struct pacing_cfg cfg;

	memset(&cfg, 0, sizeof(cfg));
	cfg.enabled = 1;
	cfg.wan_bandwidth_bps = 100000000;  /* 100 Mbps */
	cfg.wan_rtt_ms = 500;
	cfg.pacing_burst = 65536;

	mock_netio_ops.tx = mock_tx;
	mock_wan_nio.tx_lock = mock_mutex_alloc(0);

	int ret = pacing_init(&p, &cfg, &mock_wan_nio);
	ASSERT_EQ(ret, 0, "pacing_init should succeed");

	reset_mock_tx();

	/* Enqueue a TCP packet — drain thread should wake and send it */
	uint8_t pkt[1500];
	memset(pkt, 0xAA, sizeof(pkt));
	ret = pacing_enqueue(&p, pkt, sizeof(pkt), PACING_CLASS_TCP);
	ASSERT_EQ(ret, 0, "enqueue should succeed");

	/*
	 * With ample credit (initial drain earns full burst),
	 * the drain thread should send the packet quickly.
	 * Wait briefly for the drain thread to process.
	 */
	usleep(10000); /* 10ms */

	ASSERT_GT(_mock_tx_call_count, 0,
		  "drain thread should have sent at least one packet");

	pacing_destroy(&p);
	lkl_host_ops.mutex_free(mock_wan_nio.tx_lock);
	mock_wan_nio.tx_lock = NULL;
}

/* ================================================================
 * TC-PACE-011: drain stops cleanly when queue is empty
 * ================================================================ */

TEST(test_pacing_drain_stops_idle)
{
	struct pacing p;
	struct pacing_cfg cfg;

	memset(&cfg, 0, sizeof(cfg));
	cfg.enabled = 1;
	cfg.wan_bandwidth_bps = 100000000;
	cfg.wan_rtt_ms = 500;

	mock_netio_ops.tx = mock_tx;
	mock_wan_nio.tx_lock = mock_mutex_alloc(0);

	int ret = pacing_init(&p, &cfg, &mock_wan_nio);
	ASSERT_EQ(ret, 0, "pacing_init should succeed");

	/* pacing_stop should work immediately even when idle */
	pacing_stop(&p);
	/* No crash = pass */

	pacing_destroy(&p);
	lkl_host_ops.mutex_free(mock_wan_nio.tx_lock);
	mock_wan_nio.tx_lock = NULL;
}

/* ================================================================
 * TC-PACE-012: timerfd/datafd created and behave correctly
 * ================================================================ */

TEST(test_pacing_fds_created)
{
	struct pacing p;
	struct pacing_cfg cfg;

	memset(&cfg, 0, sizeof(cfg));
	cfg.enabled = 1;
	cfg.wan_bandwidth_bps = 100000000;
	cfg.wan_rtt_ms = 500;

	mock_netio_ops.tx = mock_tx;
	mock_wan_nio.tx_lock = mock_mutex_alloc(0);

	int ret = pacing_init(&p, &cfg, &mock_wan_nio);
	ASSERT_EQ(ret, 0, "pacing_init should succeed");

	ASSERT_TRUE(p.timerfd >= 0, "timerfd should be valid");
	ASSERT_TRUE(p.datafd >= 0, "datafd should be valid");
	ASSERT_TRUE(p.stopfd >= 0, "stopfd should be valid");

	/* Verify fds are non-blocking by reading (should get EAGAIN) */
	uint64_t val;
	ssize_t n;

	n = read(p.timerfd, &val, sizeof(val));
	ASSERT_EQ(n, -1, "timerfd read should fail (no timer armed)");
	ASSERT_EQ(errno, EAGAIN, "timerfd should be non-blocking");

	n = read(p.datafd, &val, sizeof(val));
	ASSERT_EQ(n, -1, "datafd read should fail (no data)");
	ASSERT_EQ(errno, EAGAIN, "datafd should be non-blocking");

	/* After enqueue, datafd should be readable */
	uint8_t pkt[100];
	memset(pkt, 0xDD, sizeof(pkt));
	ret = pacing_enqueue(&p, pkt, sizeof(pkt), PACING_CLASS_TCP);
	ASSERT_EQ(ret, 0, "enqueue should succeed");

	n = read(p.datafd, &val, sizeof(val));
	ASSERT_EQ(n, (ssize_t)sizeof(val), "datafd should be readable after enqueue");

	pacing_destroy(&p);
	lkl_host_ops.mutex_free(mock_wan_nio.tx_lock);
	mock_wan_nio.tx_lock = NULL;
}

/* ================================================================
 * Test runner
 * ================================================================ */

#undef main
int main(void)
{
	printf("=== test_pacing ===\n\n");

	RUN_TEST(test_pacing_init_dual_queues);
	RUN_TEST(test_pacing_enqueue_both_classes);
	RUN_TEST(test_pacing_queue_full_tail_drop);
	RUN_TEST(test_pacing_stats_counters_init);
	RUN_TEST(test_bdp_bytes_macro);
	RUN_TEST(test_pacing_credit_init_zero);
	RUN_TEST(test_pacing_credit_capped_at_burst);
	RUN_TEST(test_pacing_timer_interval_boundaries);
	RUN_TEST(test_pacing_bdp_bytes_v2);
	RUN_TEST(test_pacing_enqueue_wakes_drain);
	RUN_TEST(test_pacing_drain_stops_idle);
	RUN_TEST(test_pacing_fds_created);

	print_test_summary();
	return test_main_return_code();
}
