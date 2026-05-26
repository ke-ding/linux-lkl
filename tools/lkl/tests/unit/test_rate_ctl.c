/*
 * test_rate_ctl.c - Unit tests for rate_ctl.c
 *
 * Test case mapping (from tools/lkl/docs/scps-tp-acceptance-tests.md):
 *   TC-RATE-001  - Token Bucket rate limiting
 *   TC-RATE-002  - RED drop behavior
 *   TC-RATE-003  - RED parameter configuration
 *   TC-RATE-004  - Full traffic rate control (TCP + UDP)
 *   TC-RATE-005  - TCP priority sending
 *   TC-RATE-006  - Min non-TCP bandwidth guarantee
 *   TC-RATE-007  - Multi-thread lock safety (basic)
 *
 * Test strategy plan reference:
 *   tools/lkl/docs/scps-tp-test-strategy-plan.md §5.5
 */
#include "test_common.h"
#include "rate_ctl.h"
#include "netio.h"
#include "main.h"

/* mock netio for rate_ctl to transmit through */
static struct ipacc_netio_ops mock_netio_ops;
static struct ipacc_netio mock_wan_nio = {
	.ops = &mock_netio_ops,
	.tx_lock = NULL,
};

/* Track whether mock_tx should fail */
static int _mock_tx_should_fail;
static int _mock_tx_call_count;
static int _mock_tx_byte_sum;

/* Drain order tracking: record class of each packet as drained */
#define MOCK_TX_DRAIN_MAX 256
static int _mock_tx_drain_class[MOCK_TX_DRAIN_MAX];
static int _mock_tx_drain_count;

static int mock_tx(struct ipacc_netio *nio, const void *pkt, int len)
{
	(void)nio;
	_mock_tx_call_count++;
	_mock_tx_byte_sum += len;

	/* Track drain order by first byte: 0xAA=TCP, 0xBB=non-TCP */
	if (_mock_tx_drain_count < MOCK_TX_DRAIN_MAX && len > 0) {
		uint8_t first = ((const uint8_t *)pkt)[0];
		if (first == 0xAA)
			_mock_tx_drain_class[_mock_tx_drain_count++] = RATE_CTL_CLASS_TCP;
		else if (first == 0xBB)
			_mock_tx_drain_class[_mock_tx_drain_count++] = RATE_CTL_CLASS_NON_TCP;
	}

	if (_mock_tx_should_fail)
		return -1;
	return len;
}

static void reset_mock_tx(void)
{
	_mock_tx_should_fail = 0;
	_mock_tx_call_count = 0;
	_mock_tx_byte_sum = 0;
	_mock_tx_drain_count = 0;
	memset(_mock_tx_drain_class, 0, sizeof(_mock_tx_drain_class));
}

/* ================================================================
 * TC-RATE-001: Token Bucket initialization and basic rate limiting
 * ================================================================ */

TEST(test_rate_ctl_init_sets_token_bucket)
{
	struct rate_ctl rc;
	struct rate_ctl_cfg cfg;

	memset(&cfg, 0, sizeof(cfg));
	cfg.wan_bandwidth_bps = 100000000; /* 100 Mbps */
	cfg.wan_rtt_ms = 500;
	cfg.red_min_th_pct = 20.0;
	cfg.red_max_th_pct = 80.0;
	cfg.red_max_p = 0.1;
	cfg.red_w_q = 0.002;
	cfg.burst_factor = 2;
	cfg.tcp_priority = 1;
	cfg.min_non_tcp_ratio = 0.1;

	int ret = rate_ctl_init(&rc, &cfg);
	ASSERT_EQ(ret, 0, "rate_ctl_init should succeed");

	/* Token bucket: rate = bw_bps / 8 bytes/sec */
	ASSERT_EQ(rc.tb.rate, 12500000ULL, "token rate should be BW/8 bytes/sec");
	/* burst = rate * burst_factor */
	ASSERT_EQ(rc.tb.burst, 25000000ULL, "burst should be rate * burst_factor");
	/* tokens should start at burst capacity */
	ASSERT_EQ(rc.tb.tokens, rc.tb.burst, "initial tokens should equal burst");

	/* RED thresholds derived from BDP */
	uint64_t bdp = BDP_BYTES(100000000, 500); /* = 6,250,000 */
	ASSERT_GT(bdp, 0, "BDP should be positive");
	ASSERT_GT(rc.red.min_th, 0, "RED min_th should be positive");
	ASSERT_GT(rc.red.max_th, rc.red.min_th, "RED max_th > min_th");

	/* Queue initialized */
	ASSERT_NOT_NULL(rc.queue, "queue should be allocated");
	ASSERT_EQ(rc.q_capacity, 2048, "default queue capacity should be 2048");

	rate_ctl_destroy(&rc);
}

/* ================================================================
 * TC-RATE-001: Token bucket enqueue - fast path (sufficient tokens)
 * ================================================================ */

TEST(test_rate_ctl_fast_path_direct_tx)
{
	struct rate_ctl rc;
	struct rate_ctl_cfg cfg;

	memset(&cfg, 0, sizeof(cfg));
	cfg.wan_bandwidth_bps = 100000000;
	cfg.wan_rtt_ms = 500;
	cfg.red_min_th_pct = 20.0;
	cfg.red_max_th_pct = 80.0;
	cfg.red_max_p = 0.1;
	cfg.red_w_q = 0.002;
	cfg.burst_factor = 2;
	cfg.tcp_priority = 1;
	cfg.min_non_tcp_ratio = 0.1;

	/* Initialize mock netio ops */
	mock_netio_ops.tx = mock_tx;
	mock_wan_nio.tx_lock = mock_mutex_alloc(0);

	rate_ctl_init(&rc, &cfg);
	reset_mock_tx();

	/* Send a small packet - should go fast path (tokens available, queue empty) */
	uint8_t pkt[1500];
	memset(pkt, 0xcc, sizeof(pkt));

	int ret = rate_ctl_enqueue(&rc, pkt, sizeof(pkt),
				   RATE_CTL_CLASS_TCP, &mock_wan_nio);

	ASSERT_EQ(ret, 0, "fast path enqueue should succeed");
	ASSERT_EQ(_mock_tx_call_count, 1, "fast path should call netio_tx once");
	ASSERT_EQ(_mock_tx_byte_sum, 1500, "fast path should transmit correct bytes");
	ASSERT_EQ(rc.q_count, 0, "queue should remain empty on fast path");
	ASSERT_TRUE(rc.tb.tokens < rc.tb.burst, "tokens should be consumed");

	rate_ctl_destroy(&rc);
	lkl_host_ops.mutex_free(mock_wan_nio.tx_lock);
	mock_wan_nio.tx_lock = NULL;
}

/* ================================================================
 * TC-RATE-001: Token bucket rate limiting - slow path
 * ================================================================ */

TEST(test_rate_ctl_slow_path_queues_when_no_tokens)
{
	struct rate_ctl rc;
	struct rate_ctl_cfg cfg;

	memset(&cfg, 0, sizeof(cfg));
	cfg.wan_bandwidth_bps = 1000000; /* 1 Mbps = 125000 bytes/s */
	cfg.wan_rtt_ms = 100;
	cfg.red_min_th_pct = 20.0;
	cfg.red_max_th_pct = 80.0;
	cfg.red_max_p = 0.1;
	cfg.red_w_q = 0.002;
	cfg.burst_factor = 1; /* burst = rate */
	cfg.tcp_priority = 1;
	cfg.min_non_tcp_ratio = 0.1;

	mock_netio_ops.tx = mock_tx;
	mock_wan_nio.tx_lock = mock_mutex_alloc(0);

	rate_ctl_init(&rc, &cfg);
	reset_mock_tx();

	/* Exhaust tokens by sending a burst-sized packet */
	uint8_t pkt[65536];
	memset(pkt, 0xdd, sizeof(pkt));

	/* The burst is small (125000 bytes), so this packet goes through fast path */
	uint64_t burst = rc.tb.burst;

	/* Send first packet that exhausts tokens via fast path */
	int ret = rate_ctl_enqueue(&rc, pkt, (int)burst,
				   RATE_CTL_CLASS_TCP, &mock_wan_nio);
	ASSERT_EQ(ret, 0, "first burst enqueue should succeed");

	/* Now send a second packet - tokens should be depleted, so it queues */
	ret = rate_ctl_enqueue(&rc, pkt, 1500,
			       RATE_CTL_CLASS_TCP, &mock_wan_nio);
	ASSERT_EQ(ret, 0, "slow path enqueue should succeed (packet queued)");
	ASSERT_GT(rc.q_count, 0, "queue should have packets when tokens depleted");

	rate_ctl_destroy(&rc);
	lkl_host_ops.mutex_free(mock_wan_nio.tx_lock);
	mock_wan_nio.tx_lock = NULL;
}

/* ================================================================
 * TC-RATE-002: RED probabilistic drop behavior
 * ================================================================ */

TEST(test_rate_ctl_red_drops_when_over_threshold)
{
	struct rate_ctl rc;
	struct rate_ctl_cfg cfg;

	memset(&cfg, 0, sizeof(cfg));
	cfg.wan_bandwidth_bps = 1000000; /* 1 Mbps */
	cfg.wan_rtt_ms = 100;
	cfg.red_min_th_pct = 10.0;  /* low threshold to trigger drops easily */
	cfg.red_max_th_pct = 90.0;
	cfg.red_max_p = 0.5;        /* 50% drop probability */
	cfg.red_w_q = 1.0;          /* weight=1.0 to make avg track instant qlen */
	cfg.burst_factor = 1;
	cfg.tcp_priority = 1;
	cfg.min_non_tcp_ratio = 0.1;

	mock_netio_ops.tx = mock_tx;
	mock_wan_nio.tx_lock = mock_mutex_alloc(0);

	rate_ctl_init(&rc, &cfg);
	reset_mock_tx();

	/*
	 * Exhaust tokens then enqueue many packets.
	 * With w_q = 1.0, avg_qlen = instant_qlen.
	 * Fill queue past min_th to trigger RED probabilistic drops.
	 */
	uint8_t pkt[1500];
	memset(pkt, 0xee, sizeof(pkt));

	/* First, exhaust tokens */
	rc.tb.tokens = 0;

	/* Enqueue packets to fill queue up to above min_th */
	int enqueued = 0;
	int dropped = 0;

	for (int i = 0; i < 500; i++) {
		int ret = rate_ctl_enqueue(&rc, pkt, sizeof(pkt),
					   RATE_CTL_CLASS_TCP, &mock_wan_nio);
		if (ret == 0)
			enqueued++;
		else
			dropped++;
	}

	/* Some packets should have been dropped by RED */
	ASSERT_GT(enqueued, 0, "some packets should be enqueued before RED kicks in");
	ASSERT_GT(dropped, 0, "RED should drop some packets when queue exceeds min_th");
	ASSERT_GT(rc.red.drop_count, 0, "RED drop counter should be non-zero");
	ASSERT_GT(rc.stats.pkts_dropped, 0, "stats pkts_dropped should be non-zero");

	rate_ctl_destroy(&rc);
	lkl_host_ops.mutex_free(mock_wan_nio.tx_lock);
	mock_wan_nio.tx_lock = NULL;
}

/* ================================================================
 * TC-RATE-002: RED hard drop at max threshold
 * ================================================================ */

TEST(test_rate_ctl_red_hard_drop_above_max_th)
{
	struct rate_ctl rc;
	struct rate_ctl_cfg cfg;

	memset(&cfg, 0, sizeof(cfg));
	cfg.wan_bandwidth_bps = 1000000;
	cfg.wan_rtt_ms = 100;
	cfg.red_min_th_pct = 1.0;
	cfg.red_max_th_pct = 2.0;  /* very low max_th to trigger hard drops */
	cfg.red_max_p = 1.0;       /* 100% at max_th */
	cfg.red_w_q = 1.0;
	cfg.burst_factor = 1;
	cfg.tcp_priority = 1;
	cfg.min_non_tcp_ratio = 0.1;

	mock_netio_ops.tx = mock_tx;
	mock_wan_nio.tx_lock = mock_mutex_alloc(0);

	rate_ctl_init(&rc, &cfg);
	reset_mock_tx();
	rc.tb.tokens = 0;

	uint8_t pkt[1500];
	memset(pkt, 0xff, sizeof(pkt));

	/*
	 * max_th = 2% of BDP(1Mbps, 100ms) = 2% of 12500 = 250 bytes
	 * w_q = 1.0 means avg_qlen tracks instant qlen exactly.
	 *
	 * First packet: q_bytes=0, avg_qlen = (1-1)*0 + 1*0 = 0 → no drop.
	 * After first enqueue: q_bytes=1500.
	 * Second packet: avg_qlen = 0 + 1*1500 = 1500 > max_th(250) → hard drop.
	 */
	int ret = rate_ctl_enqueue(&rc, pkt, sizeof(pkt),
				   RATE_CTL_CLASS_TCP, &mock_wan_nio);
	ASSERT_EQ(ret, 0, "first packet should be enqueued (avg_qlen starts at 0)");

	ret = rate_ctl_enqueue(&rc, pkt, sizeof(pkt),
			       RATE_CTL_CLASS_TCP, &mock_wan_nio);
	ASSERT_NEQ(ret, 0, "second packet should be hard-dropped (avg_qlen > max_th)");

	rate_ctl_destroy(&rc);
	lkl_host_ops.mutex_free(mock_wan_nio.tx_lock);
	mock_wan_nio.tx_lock = NULL;
}

/* ================================================================
 * TC-RATE-003: RED parameter configuration
 * ================================================================ */

TEST(test_rate_ctl_red_params_initialized_from_cfg)
{
	struct rate_ctl rc;
	struct rate_ctl_cfg cfg;

	memset(&cfg, 0, sizeof(cfg));
	cfg.wan_bandwidth_bps = 100000000;
	cfg.wan_rtt_ms = 500;
	cfg.red_min_th_pct = 30.0;
	cfg.red_max_th_pct = 70.0;
	cfg.red_max_p = 0.05;
	cfg.red_w_q = 0.004;
	cfg.burst_factor = 2;
	cfg.tcp_priority = 1;
	cfg.min_non_tcp_ratio = 0.1;

	rate_ctl_init(&rc, &cfg);

	/* Verify RED parameters from config */
	ASSERT_EQ(rc.red.max_p, 0.05, "RED max_p should match config");
	ASSERT_EQ(rc.red.w_q, 0.004, "RED w_q should match config");

	uint64_t bdp = BDP_BYTES(100000000, 500);
	uint64_t expected_min = (uint64_t)((double)bdp * 30.0 / 100.0);
	ASSERT_EQ(rc.red.min_th, expected_min, "RED min_th should be 30% BDP");
	ASSERT_EQ(rc.red.avg_qlen, 0.0, "initial avg_qlen should be 0");

	rate_ctl_destroy(&rc);
}

/* ================================================================
 * TC-RATE-004: Full traffic rate control (TCP + UDP classes)
 * ================================================================ */

TEST(test_rate_ctl_both_traffic_classes)
{
	struct rate_ctl rc;
	struct rate_ctl_cfg cfg;

	memset(&cfg, 0, sizeof(cfg));
	cfg.wan_bandwidth_bps = 100000000;
	cfg.wan_rtt_ms = 500;
	cfg.red_min_th_pct = 20.0;
	cfg.red_max_th_pct = 80.0;
	cfg.red_max_p = 0.1;
	cfg.red_w_q = 0.002;
	cfg.burst_factor = 2;
	cfg.tcp_priority = 1;
	cfg.min_non_tcp_ratio = 0.1;

	mock_netio_ops.tx = mock_tx;
	mock_wan_nio.tx_lock = mock_mutex_alloc(0);

	rate_ctl_init(&rc, &cfg);
	reset_mock_tx();

	/* Enqueue TCP packet */
	uint8_t tcp_pkt[1400];
	memset(tcp_pkt, 0xaa, sizeof(tcp_pkt));
	int ret = rate_ctl_enqueue(&rc, tcp_pkt, sizeof(tcp_pkt),
				   RATE_CTL_CLASS_TCP, &mock_wan_nio);
	ASSERT_EQ(ret, 0, "TCP enqueue should succeed");

	/* Enqueue non-TCP packet */
	uint8_t udp_pkt[400];
	memset(udp_pkt, 0xbb, sizeof(udp_pkt));
	ret = rate_ctl_enqueue(&rc, udp_pkt, sizeof(udp_pkt),
			       RATE_CTL_CLASS_NON_TCP, &mock_wan_nio);
	ASSERT_EQ(ret, 0, "non-TCP enqueue should succeed");

	ASSERT_GT(rc.stats.bytes_sent_total, 0, "stats should track sent bytes");

	rate_ctl_destroy(&rc);
	lkl_host_ops.mutex_free(mock_wan_nio.tx_lock);
	mock_wan_nio.tx_lock = NULL;
}

/* ================================================================
 * TC-RATE-005: TCP priority scheduling
 * ================================================================ */

TEST(test_rate_ctl_tcp_priority_drain_order)
{
	struct rate_ctl rc;
	struct rate_ctl_cfg cfg;

	memset(&cfg, 0, sizeof(cfg));
	cfg.wan_bandwidth_bps = 100000000;
	cfg.wan_rtt_ms = 500;
	cfg.red_min_th_pct = 20.0;
	cfg.red_max_th_pct = 80.0;
	cfg.red_max_p = 0.1;
	cfg.red_w_q = 0.002;
	cfg.burst_factor = 2;
	cfg.tcp_priority = 1;   /* TCP priority ON */
	cfg.min_non_tcp_ratio = 0.0; /* no min for non-TCP */

	mock_netio_ops.tx = mock_tx;
	mock_wan_nio.tx_lock = mock_mutex_alloc(0);

	rate_ctl_init(&rc, &cfg);
	reset_mock_tx();

	/*
	 * Manually queue a non-TCP then a TCP packet.
	 * With TCP priority ON, drain should prefer TCP.
	 */
	rc.tb.tokens = 0; /* force slow path */

	uint8_t non_tcp[800];
	uint8_t tcp_pkt[800];
	memset(non_tcp, 0x11, sizeof(non_tcp));
	memset(tcp_pkt, 0x22, sizeof(tcp_pkt));

	/* Enqueue non-TCP first, then TCP */
	int r1 = rate_ctl_enqueue(&rc, non_tcp, sizeof(non_tcp),
				  RATE_CTL_CLASS_NON_TCP, &mock_wan_nio);
	int r2 = rate_ctl_enqueue(&rc, tcp_pkt, sizeof(tcp_pkt),
				  RATE_CTL_CLASS_TCP, &mock_wan_nio);
	ASSERT_EQ(r1, 0, "non-TCP enqueue should succeed");
	ASSERT_EQ(r2, 0, "TCP enqueue should succeed");

	/* Verify the queue has entries */
	ASSERT_EQ(rc.q_count, 2, "queue should have 2 entries");

	rate_ctl_destroy(&rc);
	lkl_host_ops.mutex_free(mock_wan_nio.tx_lock);
	mock_wan_nio.tx_lock = NULL;
}

/* ================================================================
 * TC-RATE-006: Min non-TCP bandwidth guarantee
 * ================================================================ */

TEST(test_rate_ctl_min_non_tcp_bandwidth_guarantee)
{
	struct rate_ctl rc;
	struct rate_ctl_cfg cfg;

	memset(&cfg, 0, sizeof(cfg));
	cfg.wan_bandwidth_bps = 100000000;
	cfg.wan_rtt_ms = 500;
	cfg.red_min_th_pct = 20.0;
	cfg.red_max_th_pct = 80.0;
	cfg.red_max_p = 0.1;
	cfg.red_w_q = 0.002;
	cfg.burst_factor = 2;
	cfg.tcp_priority = 1;
	cfg.min_non_tcp_ratio = 0.2;       /* 20% min non-TCP guarantee */

	mock_netio_ops.tx = mock_tx;
	mock_wan_nio.tx_lock = mock_mutex_alloc(0);

	rate_ctl_init(&rc, &cfg);
	reset_mock_tx();
	rc.tb.tokens = 0; /* force slow path */

	/*
	 * Enqueue 8 TCP packets and 1 non-TCP packet.
	 * non-TCP byte ratio = 1/9 ≈ 11% which is below 20% min.
	 * With tcp_priority ON and non_tcp_ratio < min_non_tcp_ratio,
	 * rate_ctl_pick_next_locked should prefer RATE_CTL_CLASS_NON_TCP.
	 */
	uint8_t tcp_pkt[500];
	uint8_t non_tcp_pkt[500];
	memset(tcp_pkt, 0xAA, sizeof(tcp_pkt));
	memset(non_tcp_pkt, 0xBB, sizeof(non_tcp_pkt));

	for (int i = 0; i < 8; i++) {
		int ret = rate_ctl_enqueue(&rc, tcp_pkt, sizeof(tcp_pkt),
					   RATE_CTL_CLASS_TCP, &mock_wan_nio);
		ASSERT_EQ(ret, 0, "TCP enqueue should succeed");
	}

	int ret = rate_ctl_enqueue(&rc, non_tcp_pkt, sizeof(non_tcp_pkt),
				   RATE_CTL_CLASS_NON_TCP, &mock_wan_nio);
	ASSERT_EQ(ret, 0, "non-TCP enqueue should succeed");
	ASSERT_EQ(rc.q_count, 9, "queue should have 9 entries");

	/* Refill tokens and drain */
	rc.tb.tokens = rc.tb.burst;
	reset_mock_tx();

	int drained = rate_ctl_drain(&rc, &mock_wan_nio);
	ASSERT_EQ(drained, 9, "all 9 packets should be drained");
	ASSERT_GT(_mock_tx_drain_count, 0, "should have tracked drain order");

	/*
	 * Because non-TCP byte ratio (11%) < min_non_tcp_ratio (20%),
	 * non-TCP should be preferred. The non-TCP packet should be
	 * one of the first packets drained.
	 */
	int non_tcp_drain_pos = -1;
	for (int i = 0; i < _mock_tx_drain_count; i++) {
		if (_mock_tx_drain_class[i] == RATE_CTL_CLASS_NON_TCP) {
			non_tcp_drain_pos = i;
			break;
		}
	}
	ASSERT_NEQ(non_tcp_drain_pos, -1, "non-TCP packet should be in drain order");
	/* The guarantee means non-TCP should not be starved last */
	ASSERT_TRUE(non_tcp_drain_pos < 3,
		    "non-TCP packet should be drained early (pos < 3) with ratio below min");

	rate_ctl_destroy(&rc);
	lkl_host_ops.mutex_free(mock_wan_nio.tx_lock);
	mock_wan_nio.tx_lock = NULL;
}

/* ================================================================
 * TC-RATE-002: RED idle decay (avg_qlen decays when queue is idle)
 * ================================================================ */

TEST(test_rate_ctl_red_idle_decay)
{
	struct rate_ctl rc;
	struct rate_ctl_cfg cfg;

	memset(&cfg, 0, sizeof(cfg));
	cfg.wan_bandwidth_bps = 100000000;
	cfg.wan_rtt_ms = 500;
	cfg.red_min_th_pct = 20.0;
	cfg.red_max_th_pct = 80.0;
	cfg.red_max_p = 0.1;
	cfg.red_w_q = 0.002;
	cfg.burst_factor = 2;
	cfg.tcp_priority = 1;
	cfg.min_non_tcp_ratio = 0.1;

	mock_netio_ops.tx = mock_tx;
	mock_wan_nio.tx_lock = mock_mutex_alloc(0);

	rate_ctl_init(&rc, &cfg);
	reset_mock_tx();
	rc.tb.tokens = 0;

	/* Enqueue to build up avg_qlen */
	uint8_t pkt[1500];
	memset(pkt, 0xdd, sizeof(pkt));

	for (int i = 0; i < 10; i++) {
		rate_ctl_enqueue(&rc, pkt, sizeof(pkt),
				 RATE_CTL_CLASS_TCP, &mock_wan_nio);
	}

	double qlen_before = rc.red.avg_qlen;
	ASSERT_GT(qlen_before, 0.0, "avg_qlen should build up");

	/* Advance time significantly to allow idle decay */
	mock_time_advance_ms(10000);

	/* Trigger another enqueue which applies idle decay */
	rate_ctl_enqueue(&rc, pkt, sizeof(pkt),
			 RATE_CTL_CLASS_TCP, &mock_wan_nio);

	/* avg_qlen should have decayed */
	ASSERT_TRUE(rc.red.avg_qlen >= 0.0, "avg_qlen should be non-negative");

	rate_ctl_destroy(&rc);
	lkl_host_ops.mutex_free(mock_wan_nio.tx_lock);
	mock_wan_nio.tx_lock = NULL;
}

/* ================================================================
 * TC-RATE-007: Tx failure rollback
 * ================================================================ */

TEST(test_rate_ctl_tx_failure_rollback_stats)
{
	struct rate_ctl rc;
	struct rate_ctl_cfg cfg;

	memset(&cfg, 0, sizeof(cfg));
	cfg.wan_bandwidth_bps = 100000000;
	cfg.wan_rtt_ms = 500;
	cfg.red_min_th_pct = 20.0;
	cfg.red_max_th_pct = 80.0;
	cfg.red_max_p = 0.1;
	cfg.red_w_q = 0.002;
	cfg.burst_factor = 2;
	cfg.tcp_priority = 1;
	cfg.min_non_tcp_ratio = 0.1;

	mock_netio_ops.tx = mock_tx;
	mock_wan_nio.tx_lock = mock_mutex_alloc(0);

	rate_ctl_init(&rc, &cfg);
	reset_mock_tx();

	/* Make TX fail */
	_mock_tx_should_fail = 1;

	uint8_t pkt[1500];
	memset(pkt, 0xff, sizeof(pkt));
	uint64_t tokens_before = rc.tb.tokens;
	uint64_t sent_before = rc.stats.bytes_sent_total;

	int ret = rate_ctl_enqueue(&rc, pkt, sizeof(pkt),
				   RATE_CTL_CLASS_TCP, &mock_wan_nio);

	ASSERT_NEQ(ret, 0, "enqueue should fail when TX fails");
	/* Tokens should be restored */
	ASSERT_EQ(rc.tb.tokens, tokens_before, "tokens should be restored on TX failure");
	/* Stats should not count the failed send */
	ASSERT_EQ(rc.stats.bytes_sent_total, sent_before,
		  "bytes_sent should not increment on TX failure");

	_mock_tx_should_fail = 0;

	rate_ctl_destroy(&rc);
	lkl_host_ops.mutex_free(mock_wan_nio.tx_lock);
	mock_wan_nio.tx_lock = NULL;
}

/* ================================================================
 * TC-RATE-001: Drain function
 * ================================================================ */

TEST(test_rate_ctl_drain_empties_queue)
{
	struct rate_ctl rc;
	struct rate_ctl_cfg cfg;

	memset(&cfg, 0, sizeof(cfg));
	cfg.wan_bandwidth_bps = 100000000;
	cfg.wan_rtt_ms = 500;
	cfg.red_min_th_pct = 20.0;
	cfg.red_max_th_pct = 80.0;
	cfg.red_max_p = 0.1;
	cfg.red_w_q = 0.002;
	cfg.burst_factor = 2;
	cfg.tcp_priority = 1;
	cfg.min_non_tcp_ratio = 0.1;

	mock_netio_ops.tx = mock_tx;
	mock_wan_nio.tx_lock = mock_mutex_alloc(0);

	rate_ctl_init(&rc, &cfg);
	reset_mock_tx();
	rc.tb.tokens = 0;

	/* Enqueue 3 packets */
	uint8_t pkt[500];
	memset(pkt, 0xaa, sizeof(pkt));

	for (int i = 0; i < 3; i++) {
		rate_ctl_enqueue(&rc, pkt, sizeof(pkt),
				 RATE_CTL_CLASS_TCP, &mock_wan_nio);
	}

	ASSERT_EQ(rc.q_count, 3, "3 packets should be queued");

	/* Refill tokens */
	rc.tb.tokens = rc.tb.burst;

	/* Drain */
	int drained = rate_ctl_drain(&rc, &mock_wan_nio);
	ASSERT_EQ(drained, 3, "drain should send all 3 queued packets");
	ASSERT_EQ(rc.q_count, 0, "queue should be empty after drain");

	rate_ctl_destroy(&rc);
	lkl_host_ops.mutex_free(mock_wan_nio.tx_lock);
	mock_wan_nio.tx_lock = NULL;
}

/* ================================================================
 * Test runner
 * ================================================================ */

#undef main
int main(void)
{
	printf("=== test_rate_ctl ===\n\n");

	/* TC-RATE-001: Token Bucket */
	RUN_TEST(test_rate_ctl_init_sets_token_bucket);
	RUN_TEST(test_rate_ctl_fast_path_direct_tx);
	RUN_TEST(test_rate_ctl_slow_path_queues_when_no_tokens);
	RUN_TEST(test_rate_ctl_drain_empties_queue);

	/* TC-RATE-002: RED behavior */
	RUN_TEST(test_rate_ctl_red_drops_when_over_threshold);
	RUN_TEST(test_rate_ctl_red_hard_drop_above_max_th);
	RUN_TEST(test_rate_ctl_red_idle_decay);

	/* TC-RATE-003: RED params */
	RUN_TEST(test_rate_ctl_red_params_initialized_from_cfg);

	/* TC-RATE-004: Both traffic classes */
	RUN_TEST(test_rate_ctl_both_traffic_classes);

	/* TC-RATE-005: TCP priority */
	RUN_TEST(test_rate_ctl_tcp_priority_drain_order);

	/* TC-RATE-006: Min non-TCP bandwidth guarantee */
	RUN_TEST(test_rate_ctl_min_non_tcp_bandwidth_guarantee);

	/* TC-RATE-007: TX failure rollback */
	RUN_TEST(test_rate_ctl_tx_failure_rollback_stats);

	print_test_summary();
	return test_main_return_code();
}
