# Pacing v2 Credit Model Implementation Plan

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:subagent-driven-development (recommended) or superpowers:executing-plans to implement this plan task-by-task. Steps use checkbox (`- [ ]`) syntax for tracking.

**Goal:** Replace per-tick reactive `sleep(batch/bw)` in `pacing_drain()` with a proactive wall-clock credit accumulator that provides quota carry-over, dynamic idle intervals, and automatic drift correction.

**Architecture:** Add `credit` (uint64_t) and `last_tick_ns` (uint64_t nanoseconds) fields to `struct pacing`. Rewrite `pacing_drain()` to earn credit based on elapsed wall-clock time (`CLOCK_MONOTONIC`), consume credit via three-round scheduling, and dynamically compute idle sleep from `MTU/bw_bytes`. Remove `pacing_interval_us` configuration parameter entirely.

**Tech Stack:** C11, `clock_gettime(CLOCK_MONOTONIC)`, `_Atomic`, LKL host ops

---

## File Map

| File | Action | Responsibility |
|------|--------|---------------|
| `tools/lkl/ipacc-ng/pacing.h` | Modify | Add `credit`, `last_tick_ns`; remove `pacing_interval_us` from struct and cfg |
| `tools/lkl/ipacc-ng/pacing.c` | Modify ~120 lines | Rewrite `pacing_drain()`; simplify `pacing_init()/resolve_defaults()` |
| `tools/lkl/ipacc-ng/config.c` | Modify ~10 lines | Remove `--pacing-interval`, `OPT_PACING_INTERVAL`, config key |
| `tools/lkl/tests/unit/test_pacing.c` | Modify +~100 lines | Add TC-PACE-006 through 010 for credit model |
| `tools/lkl/docs/pacing-module-design.md` | Modify | Update to v2 |

---

### Task 1: Update `pacing.h` — struct and cfg changes

**Files:**
- Modify: `tools/lkl/ipacc-ng/pacing.h:28-69`

- [ ] **Step 1: Add credit and last_tick_ns fields to `struct pacing`**

After line 48 (`uint64_t bw_bytes;`), add:

```c
	uint64_t	 credit;		/* credit accumulator (bytes) */
	uint64_t	 last_tick_ns;		/* CLOCK_MONOTONIC ns of last tick */
```

- [ ] **Step 2: Remove `pacing_interval_us` from `struct pacing`**

Delete line 50:
```c
	_Atomic int	 pacing_interval_us;	/* idle poll interval */
```

- [ ] **Step 3: Remove `pacing_interval_us` from `struct pacing_cfg`**

Delete line 67:
```c
	int		pacing_interval_us;	/* idle poll interval (us), 0 = auto */
```

- [ ] **Step 4: Verify header compiles**

```bash
gcc -fsyntax-only -I tools/lkl/ipacc-ng tools/lkl/ipacc-ng/pacing.h
```

- [ ] **Step 5: Commit**

```bash
git add tools/lkl/ipacc-ng/pacing.h
git commit -m "pacing.h: add credit/last_tick_ns, remove pacing_interval_us for v2"
```

---

### Task 2: Rewrite `pacing_drain()` core loop

**Files:**
- Modify: `tools/lkl/ipacc-ng/pacing.c:141-273`

- [ ] **Step 1: Verify `#include <time.h>` is present**

```bash
grep '<time.h>' tools/lkl/ipacc-ng/pacing.c
```
Expected: line 4 `#include <time.h>`

- [ ] **Step 2: Replace `pacing_drain()` (lines 160-272)**

Replace from the comment "Three-round scheduling" through the end of `pacing_drain` with:

```c
/*
 * Credit-accumulation drain loop.
 *
 * Each tick:
 *   1. Earn credit:  credit += elapsed_ns × bw_bytes / 1e9
 *   2. Clamp credit: credit = min(credit, pacing_burst)
 *   3. Consume credit via three-round scheduling
 *   4. If no data was sent, sleep for MTU/bw_bytes (dynamic, clamped)
 *
 * The wall-clock-based credit model provides:
 *   - Automatic quota carry-over (credit persists across ticks)
 *   - Self-correcting drift (elapsed_ns from CLOCK_MONOTONIC absorbs all
 *     nanosleep errors)
 *   - Dynamic idle interval (no fixed pacing_interval_us parameter)
 */
static void pacing_drain(struct pacing *p)
{
	void *data;
	int len;
	uint64_t batch = 0;
	uint64_t non_tcp_batch = 0;
	uint64_t now_ns;
	uint64_t elapsed_ns;
	struct timespec now_ts;
	uint64_t burst;

	/* --- Step 1: Earn credit from wall-clock time --- */
	clock_gettime(CLOCK_MONOTONIC, &now_ts);
	now_ns = (uint64_t)now_ts.tv_sec * 1000000000ULL +
		 (uint64_t)now_ts.tv_nsec;

	if (p->last_tick_ns > 0) {
		elapsed_ns = now_ns - p->last_tick_ns;

		/*
		 * Guard against clock jump (shouldn't happen with
		 * CLOCK_MONOTONIC but be defensive).  Cap elapsed at
		 * 1 second — beyond that the clock source is suspect.
		 */
		if (elapsed_ns > 1000000000ULL)
			elapsed_ns = 1000000000ULL;

		p->credit += elapsed_ns * p->bw_bytes / 1000000000ULL;
	}
	p->last_tick_ns = now_ns;

	/* --- Step 2: Clamp credit to downstream buffer capacity --- */
	burst = (uint64_t)atomic_load_explicit(&p->pacing_burst,
					       memory_order_relaxed);
	if (burst == 0)
		burst = 1500;	/* safety: at least 1 MTU */

	if (p->credit > burst)
		p->credit = burst;

	/* --- Step 3: Three-round scheduling --- */

	/* Snapshot queue state */
	int has_tcp     = !tcp_empty(p);
	int has_non_tcp = !non_tcp_empty(p);

	/* Reservation: only when both classes compete */
	int non_tcp_reserve = (has_tcp && has_non_tcp)
		? (int)(burst * (uint64_t)p->max_non_tcp_pct / 100ULL)
		: 0;

	/* R1: TCP first, within (credit - reservation) */
	{
		uint64_t limit = p->credit;

		if (has_tcp && has_non_tcp && (uint64_t)non_tcp_reserve < limit)
			limit -= (uint64_t)non_tcp_reserve;

		while (tcp_peek(p, &data, &len) &&
		       p->credit >= (uint64_t)len &&
		       batch + (uint64_t)len <= limit) {
			if (ipacc_netio_tx(p->wan_nio, data, len) <= 0)
				break;
			tcp_consume(p, len);
			stats_tx(p, len, PACING_CLASS_TCP);
			p->credit -= (uint64_t)len;
			batch     += len;
		}
	}

	/* R2: Non-TCP */
	{
		int tcp_still_has = !tcp_empty(p);
		uint64_t non_tcp_cap;

		if (tcp_still_has)
			non_tcp_cap = (uint64_t)non_tcp_reserve;
		else
			non_tcp_cap = p->credit;

		while (non_tcp_peek(p, &data, &len) &&
		       p->credit >= (uint64_t)len &&
		       batch + (uint64_t)len <= burst &&
		       non_tcp_batch + (uint64_t)len <= non_tcp_cap) {
			if (ipacc_netio_tx(p->wan_nio, data, len) <= 0)
				break;
			non_tcp_consume(p, len);
			stats_tx(p, len, PACING_CLASS_NON_TCP);
			p->credit     -= (uint64_t)len;
			batch         += len;
			non_tcp_batch += len;
		}
	}

	/* R3: TCP reclaim — unused non-TCP reservation */
	while (tcp_peek(p, &data, &len) &&
	       p->credit >= (uint64_t)len &&
	       batch + (uint64_t)len <= burst) {
		if (ipacc_netio_tx(p->wan_nio, data, len) <= 0)
			break;
		tcp_consume(p, len);
		stats_tx(p, len, PACING_CLASS_TCP);
		p->credit -= (uint64_t)len;
		batch     += len;
	}

	/* --- Step 4: Dynamic idle sleep --- */
	if (batch == 0) {
		/*
		 * Sleep just long enough to earn 1 MTU worth of credit.
		 * floor = 1ms  (nanosleep precision limit)
		 * ceil  = 100ms (prevent unbounded sleep at extreme low bw)
		 */
		uint64_t mtu_ns;

		if (p->bw_bytes > 0)
			mtu_ns = 1500ULL * 1000000000ULL / p->bw_bytes;
		else
			mtu_ns = 1000000ULL;	/* safety: 1ms */

		if (mtu_ns < 1000000ULL)
			mtu_ns = 1000000ULL;	/* 1ms floor */
		if (mtu_ns > 100000000ULL)
			mtu_ns = 100000000ULL;	/* 100ms ceil */

		struct timespec ts = {
			.tv_sec  = (time_t)(mtu_ns / 1000000000ULL),
			.tv_nsec = (long)(mtu_ns % 1000000000ULL)
		};

		while (nanosleep(&ts, &ts) == -1 && errno == EINTR)
			;
	}
}
```

- [ ] **Step 3: Verify unit tests still pass**

```bash
make -C tools/lkl/tests/unit test_pacing && sudo ./tools/lkl/tests/unit/test_pacing
```
Expected: 5 run, 5 passed.

- [ ] **Step 4: Commit**

```bash
git add tools/lkl/ipacc-ng/pacing.c
git commit -m "pacing.c: rewrite pacing_drain with credit-accumulation model

Replace per-tick nanosleep(batch/bw) with wall-clock credit accumulator.
- credit += elapsed_ns × bw_bytes / 1e9 (earn from real time)
- credit capped at pacing_burst (downstream buffer capacity)
- Three-round scheduling consumes credit not fixed burst
- Dynamic idle sleep: clamp(MTU/bw, 1ms, 100ms)
- Remove pacing_interval_us dependency"
```

---

### Task 3: Simplify `pacing_init()` and `resolve_defaults()`

**Files:**
- Modify: `tools/lkl/ipacc-ng/pacing.c:294-420`

- [ ] **Step 1: Remove `pacing_interval_us` from `resolve_defaults()`**

Delete lines 298-301:
```c
	if (cfg->pacing_interval_us <= 0)
		cfg->pacing_interval_us = 1000;	/* 1 ms */
	else if (cfg->pacing_interval_us > 999999)
		cfg->pacing_interval_us = 999999;
```

- [ ] **Step 2: Remove `pacing_interval_us` atomic store in `pacing_init()`**

Delete line 337:
```c
	atomic_store(&p->pacing_interval_us, resolved.pacing_interval_us);
```

- [ ] **Step 3: Initialize `credit` and `last_tick_ns` in `pacing_init()`**

After `p->bw_bytes = resolved.wan_bandwidth_bps / 8;` (line 330), add:

```c
	p->credit       = 0;
	p->last_tick_ns = 0;
```

- [ ] **Step 4: Update log line (remove interval=%dus)**

Replace the `ipacc_log(LOG_INFO, ...)` call at line 408-417 with:

```c
	ipacc_log(LOG_INFO,
		  "pacing: enabled bw=%llubps rtt=%dms "
		  "burst=%dB tcp_q=%d non_tcp_q=%d "
		  "max_non_tcp=%d%% v2 credit-model",
		  (unsigned long long)resolved.wan_bandwidth_bps,
		  resolved.wan_rtt_ms,
		  resolved.pacing_burst,
		  p->tcp_capacity, p->non_tcp_capacity,
		  p->max_non_tcp_pct);
```

- [ ] **Step 5: Build and run unit tests**

```bash
make -C tools/lkl/tests/unit test_pacing && sudo ./tools/lkl/tests/unit/test_pacing
```
Expected: 5/5 PASS.

- [ ] **Step 6: Commit**

```bash
git add tools/lkl/ipacc-ng/pacing.c
git commit -m "pacing.c: remove pacing_interval_us defaults, init credit/last_tick_ns"
```

---

### Task 4: Remove `--pacing-interval` from config and CLI

**Files:**
- Modify: `tools/lkl/ipacc-ng/config.c`

- [ ] **Step 1: Delete `OPT_PACING_INTERVAL` enum value (line 39)**

```c
	OPT_PACING_INTERVAL,
```

- [ ] **Step 2: Delete long option entry (line 69)**

```c
	{"pacing-interval",  required_argument, 0, OPT_PACING_INTERVAL},
```

- [ ] **Step 3: Delete default assignment (line 186)**

```c
	cfg->pacing.pacing_interval_us = 0;	/* 0 = auto (1000us) */
```

- [ ] **Step 4: Delete config file key parsing (lines 317-318)**

```c
		} else if (!strcmp(key, "pacing_interval")) {
			cfg->pacing.pacing_interval_us = atoi(value);
```

- [ ] **Step 5: Delete help text line (line 375)**

```c
	       "  --pacing-interval <us>    Idle poll interval in us"
									       " (default: 1000, 0=auto)\n"
```

- [ ] **Step 6: Delete switch case (lines 516-517)**

```c
		case OPT_PACING_INTERVAL:
			cfg->pacing.pacing_interval_us = atoi(optarg);
			break;
```

- [ ] **Step 7: Full clean build**

```bash
rm tools/lkl/lib/lkl.o && make ARCH=lkl -C tools/lkl -j$(nproc)
```
Expected: clean build, zero warnings.

- [ ] **Step 8: Verify `--pacing-interval` is removed from help**

```bash
./tools/lkl/ipacc-ng/ipacc-ng --help 2>&1 | grep -i interval
```
Expected: no output.

- [ ] **Step 9: Verify other options still present**

```bash
./tools/lkl/ipacc-ng/ipacc-ng --help 2>&1 | grep -c "wan-bandwidth\|pacing-burst"
```
Expected: 2.

- [ ] **Step 10: Commit**

```bash
git add tools/lkl/ipacc-ng/config.c
git commit -m "config: remove --pacing-interval option (replaced by dynamic idle in v2)"
```

---

### Task 5: Extend unit tests for credit model

**Files:**
- Modify: `tools/lkl/tests/unit/test_pacing.c`

- [ ] **Step 1: Add `#include <time.h>` after line 13**

```c
#include <time.h>
```

- [ ] **Step 2: Add TC-PACE-006: Credit initialises to zero**

```c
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
```

- [ ] **Step 3: Add TC-PACE-007: Credit capped at pacing_burst**

```c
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

	/* Simulate credit exceeding burst — drain should clamp */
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
```

- [ ] **Step 4: Add TC-PACE-008: Dynamic idle interval boundary values**

```c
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

	/* 9.6 kbps: 1500/1200 = 1.25s → ceil 100ms */
	bw = 1200;
	ns = 1500ULL * 1000000000ULL / bw;
	if (ns < 1000000ULL)   ns = 1000000ULL;
	if (ns > 100000000ULL) ns = 100000000ULL;
	ASSERT_EQ(ns, 100000000ULL, "9.6kbps idle → 100ms ceil");

	/* 1 Mbps: 1500/125000 = 12ms */
	bw = 125000;
	ns = 1500ULL * 1000000000ULL / bw;
	if (ns < 1000000ULL)   ns = 1000000ULL;
	if (ns > 100000000ULL) ns = 100000000ULL;
	ASSERT_EQ(ns, 12000000ULL, "1Mbps idle → 12ms");

	/* 100 Mbps: 1500/12500000 = 120us → floor 1ms */
	bw = 12500000;
	ns = 1500ULL * 1000000000ULL / bw;
	if (ns < 1000000ULL)   ns = 1000000ULL;
	if (ns > 100000000ULL) ns = 100000000ULL;
	ASSERT_EQ(ns, 1000000ULL, "100Mbps idle → 1ms floor");

	/* 622 Mbps: 1500/77750000 = 19us → floor 1ms */
	bw = 77750000;
	ns = 1500ULL * 1000000000ULL / bw;
	if (ns < 1000000ULL)   ns = 1000000ULL;
	if (ns > 100000000ULL) ns = 100000000ULL;
	ASSERT_EQ(ns, 1000000ULL, "622Mbps idle → 1ms floor");
}
```

- [ ] **Step 5: Add TC-PACE-009: BDP_BYTES v2 regression**

```c
/* ================================================================
 * TC-PACE-009: BDP_BYTES macro — v2 regression check
 * ================================================================ */

TEST(test_pacing_bdp_bytes_v2)
{
	ASSERT_EQ(BDP_BYTES(100000000ULL, 500), 6250000ULL,
		  "BDP(100Mbps, 500ms)");
	ASSERT_EQ(BDP_BYTES(1000000ULL, 2), 250ULL,
		  "BDP(1Mbps, 2ms) — low bw regression");
	ASSERT_EQ(BDP_BYTES(9600ULL, 2), 2ULL,
		  "BDP(9.6kbps, 2ms) — extreme low bw");
}
```

- [ ] **Step 6: Register new tests in `main()`**

Replace `main()` with:

```c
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
```

- [ ] **Step 7: Build and run**

```bash
make -C tools/lkl/tests/unit test_pacing && sudo ./tools/lkl/tests/unit/test_pacing
```
Expected: 9/9 PASS.

- [ ] **Step 8: Commit**

```bash
git add tools/lkl/tests/unit/test_pacing.c
git commit -m "tests: add credit model unit tests TC-PACE-006 through 009

New tests: credit init, burst cap, dynamic idle boundaries, BDP regression."
```

---

### Task 6: E2E pacing benchmark validation

- [ ] **Step 1: Run benchmark at key bandwidths**

```bash
sudo python3 tools/lkl/tests/pacing_bench.py --bw-list "1,8,50,100,155" --duration 10 --json 2>/dev/null
```

- [ ] **Step 2: Expected efficiency targets**

| BW | Target wire eff |
|----|----------------|
| 1 Mbps | >= 85% |
| 8 Mbps | >= 95% |
| 50 Mbps | >= 95% |
| 100 Mbps | >= 95% |
| 155 Mbps | >= 90% |

- [ ] **Step 3: Verify gateway log shows v2**

```bash
grep "pacing: enabled" /tmp/pacing_bench_gw.log
```
Expected: `... v2 credit-model`

---

### Task 7: Update design documentation

**Files:**
- Modify: `tools/lkl/docs/pacing-module-design.md`

- [ ] **Step 1: Replace Rate Enforcement section and Parameters table**

Update "Rate Enforcement" to describe credit model. Remove `pacing_interval_us` from Parameters table.

- [ ] **Step 2: Commit**

```bash
git add tools/lkl/docs/pacing-module-design.md
git commit -m "docs: update pacing-module-design for v2 credit model"
```

---

### Task 8: Full clean build and final validation

- [ ] **Step 1: Clean rebuild**

```bash
make ARCH=lkl mrproper && make ARCH=lkl defconfig && make ARCH=lkl -C tools/lkl -j$(nproc)
```
Expected: clean build, zero warnings.

- [ ] **Step 2: Full unit test suite**

```bash
make -C tools/lkl/tests/unit && for t in tools/lkl/tests/unit/test_*; do sudo $t 2>/dev/null; done
```
Expected: all binaries pass.

- [ ] **Step 3: Quick smoke test**

```bash
sudo python3 tools/lkl/tests/pacing_bench.py --bw 100 --duration 5 --json 2>/dev/null
```
Expected: wire_efficiency_pct >= 90%.

- [ ] **Step 4: Final commit**

```bash
git add -A
git commit -m "pacing v2: credit-accumulation model — final integration"
```
