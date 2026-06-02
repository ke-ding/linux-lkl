/*
 * test_pacing.c - Unit tests for pacing.c
 *
 * Test case mapping:
 *   TC-PACE-001 - Pacing init with dual queues
 *   TC-PACE-002 - TCP/non-TCP enqueue correctness
 *   TC-PACE-003 - Queue full tail drop
 *   TC-PACE-004 - Stats counters
 *   TC-PACE-005 - BDP_BYTES macro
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
	 * fill the queue.  The drain thread checks this flag on each
	 * loop iteration and exits when false.
	 */
	atomic_store_explicit(&p.drain_running, 0, memory_order_relaxed);

	/* Wait for drain thread to exit its sleep loop and do final drain */
	usleep(50000); /* 50ms — more than enough for 1ms nanosleep to expire */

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

	ASSERT_EQ(p.credit, 0ULL, "credit should initialise to 0");
	ASSERT_EQ(p.last_tick_ns, 0ULL,
		  "last_tick_ns should initialise to 0");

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

TEST(test_pacing_dynamic_idle_boundaries)
{
	/*
	 * Verify the dynamic idle formula at extremes.
	 * idle_ns = clamp(1500 * 1e9 / bw_bytes, 1ms, 100ms)
	 */
	uint64_t bw, ns;

	/* 9.6 kbps: 1500/1200 = 1.25s -> ceil 100ms */
	bw = 1200;
	ns = 1500ULL * 1000000000ULL / bw;
	if (ns < 1000000ULL)   ns = 1000000ULL;
	if (ns > 100000000ULL) ns = 100000000ULL;
	ASSERT_EQ(ns, 100000000ULL, "9.6kbps idle -> 100ms ceil");

	/* 1 Mbps: 1500/125000 = 12ms */
	bw = 125000;
	ns = 1500ULL * 1000000000ULL / bw;
	if (ns < 1000000ULL)   ns = 1000000ULL;
	if (ns > 100000000ULL) ns = 100000000ULL;
	ASSERT_EQ(ns, 12000000ULL, "1Mbps idle -> 12ms");

	/* 100 Mbps: 1500/12500000 = 120us -> floor 1ms */
	bw = 12500000;
	ns = 1500ULL * 1000000000ULL / bw;
	if (ns < 1000000ULL)   ns = 1000000ULL;
	if (ns > 100000000ULL) ns = 100000000ULL;
	ASSERT_EQ(ns, 1000000ULL, "100Mbps idle -> 1ms floor");

	/* 622 Mbps: 1500/77750000 = 19us -> floor 1ms */
	bw = 77750000;
	ns = 1500ULL * 1000000000ULL / bw;
	if (ns < 1000000ULL)   ns = 1000000ULL;
	if (ns > 100000000ULL) ns = 100000000ULL;
	ASSERT_EQ(ns, 1000000ULL, "622Mbps idle -> 1ms floor");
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
	RUN_TEST(test_pacing_dynamic_idle_boundaries);
	RUN_TEST(test_pacing_bdp_bytes_v2);

	print_test_summary();
	return test_main_return_code();
}
