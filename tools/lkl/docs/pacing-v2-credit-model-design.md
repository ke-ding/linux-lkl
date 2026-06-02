# Pacing v2: Credit-Accumulation Rate Control

## Motivation

The current pacing module (v1) enforces rate by sleeping for `batch / BW_bytes`
after each drain tick.  While mathematically correct in isolation, this design
has structural limitations that cause efficiency loss at extreme bandwidths:

- **No quota carry-over**: unused capacity in one tick is discarded, so TCP
  cannot catch up after brief pauses (e.g., waiting for ACKs).
- **Fixed idle-poll interval (1ms)**: suboptimal at both extremes — wastes CPU
  at low bandwidths, adds latency at high bandwidths.
- **No long-term error correction**: `nanosleep()` drift accumulates
  tick-by-tick with no feedback mechanism.

The v2 credit model replaces per-tick reactive sleep with a proactive
wall-clock-based credit accumulator, providing carry-over, dynamic idle
intervals, and automatic drift correction.

---

## Algorithm

```
/* Per-tick loop in drain thread */

now        = monotonic_ns();
elapsed_ns = now - last_tick;
last_tick  = now;

/* Step 1: Earn credit based on real wall-clock time.
 * This absorbs ALL timing errors (nanosleep drift, scheduler jitter, etc.):
 *   - If previous nanosleep overslept → elapsed ↑ → more credit → compensate
 *   - If previous nanosleep underslept → elapsed ↓ → less credit → self-correct
 */
credit += (uint64_t)elapsed_ns * bw_bytes / 1_000_000_000ULL;

/* Step 2: Clamp to downstream buffer capacity.
 * Credit beyond pacing_burst would overflow the downstream device's buffer —
 * sending more in one tick gains nothing but drops at the next hop.
 */
if (credit > pacing_burst)
    credit = pacing_burst;

/* Step 3: Consume credit — three-round scheduling.
 * Each round can only consume as much credit as is available.
 * A packet is sent only when there is enough credit for the ENTIRE frame. */

batch = 0;

/* R1: TCP first */
while (credit > 0 && tcp_peek(&data, &len)) {
    if ((uint64_t)len > credit)
        break;                              /* partial credit → leave for next tick */
    if (ipacc_netio_tx(wan_nio, data, len) <= 0)
        break;                              /* EAGAIN → retry next tick */
    tcp_consume(p, len);
    credit -= (uint64_t)len;
    batch  += len;
}

/* R2: Non-TCP */
{
    uint64_t non_tcp_cap;
    if (!tcp_empty(p)) {
        /* TCP still pending — cap non-TCP at its configured share */
        non_tcp_cap = credit * max_non_tcp_pct / 100ULL;
    } else {
        /* TCP empty — non-TCP gets the full credit */
        non_tcp_cap = credit;
    }

    uint64_t non_tcp_batch = 0;
    while (credit > 0 && non_tcp_peek(&data, &len)) {
        if ((uint64_t)len > non_tcp_cap)
            break;
        if (ipacc_netio_tx(wan_nio, data, len) <= 0)
            break;
        non_tcp_consume(p, len);
        credit       -= (uint64_t)len;
        batch        += len;
        non_tcp_batch += len;
    }
}

/* R3: TCP reclaim — unused non-TCP credit goes back to TCP */
while (credit > 0 && tcp_peek(&data, &len)) {
    if ((uint64_t)len > credit)
        break;
    if (ipacc_netio_tx(wan_nio, data, len) <= 0)
        break;
    tcp_consume(p, len);
    credit -= (uint64_t)len;
    batch  += len;
}

/* Step 4: Dynamic idle sleep.
 * When the queue is empty, sleep just long enough to earn 1 MTU of credit.
 * Clamped to [1ms, 100ms]:
 *   - Floor 1ms: below this nanosleep() is imprecise and wastes CPU.
 *   - Ceil 100ms: prevents unbounded sleep at extremely low bandwidths
 *     (a new packet arriving from TCP waits at most 100ms).
 */
if (batch == 0) {
    uint64_t mtu_ns = 1500ULL * 1_000_000_000ULL / bw_bytes;

    if (mtu_ns < 1_000_000ULL)      mtu_ns  = 1_000_000ULL;      /* 1ms floor */
    if (mtu_ns > 100_000_000ULL)    mtu_ns  = 100_000_000ULL;    /* 100ms ceil */

    struct timespec ts = {
        .tv_sec  = (time_t)(mtu_ns / 1_000_000_000ULL),
        .tv_nsec = (long)(mtu_ns % 1_000_000_000ULL)
    };
    while (nanosleep(&ts, &ts) == -1 && errno == EINTR)
        ;
}
```

---

## Parameters

| Parameter | Source | Default | Description |
|-----------|--------|---------|-------------|
| `bw_bytes` | `wan_bandwidth_bps / 8` | required | WAN bandwidth in bytes/sec |
| `pacing_burst` | user/config | 32768 | Downstream buffer capacity (bytes, typ. 32KB). Also used as `credit_max`. |
| `queue_factor` | user/config | 8 | TCP queue = `max(pacing_burst × factor, BDP/4)` |
| `max_non_tcp_pct` | user/config | 10 | Non-TCP max credit share when TCP competes (%) |

Removed from v1:

- `pacing_interval_us` — replaced by dynamic `MTU/bw_bytes` computation

---

## Dynamic Idle Interval

```
idle_ns = clamp(1500 × 1e9 / bw_bytes,  1_000_000,  100_000_000)
```

| Bandwidth | bw_bytes | 1500/bw (raw) | Floor 1ms | Ceil 100ms | **Effective** |
|-----------|----------|--------------|-----------|-----------|-------------|
| 9.6 kbps | 1.2 KB/s | 1.25 s | 1 ms | 100 ms | **100 ms** |
| 128 kbps | 16 KB/s | 93.8 ms | 1 ms | 100 ms | **93.8 ms** |
| 1 Mbps | 125 KB/s | 12.0 ms | 1 ms | 100 ms | **12.0 ms** |
| 8 Mbps | 1 MB/s | 1.5 ms | 1 ms | 100 ms | **1.5 ms** |
| ≥50 Mbps | ≥6.3 MB/s | ≤240 μs | 1 ms | 100 ms | **1 ms** |

At sub-Mbps rates, the idle sleep is long enough to accumulate meaningful
credit before waking, avoiding CPU waste.  At high rates, the floor prevents
nanosleep precision issues.

---

## Behavior Examples

### 1 Mbps, pacing_burst=50000

```
t=0ms:   credit=0 → batch=0 → sleep(12ms)

t=12ms:  queue has 10 packets (15,140 bytes)
         elapsed=12ms → credit=1500 → send 1 pkt (1514B) → credit→0
         batch > 0 → loop immediately

t=12ms+: elapsed≈0 → credit≈0 → batch=0 → sleep(12ms)
         ... 1 packet every 12ms = 1514×8/0.012 = 1.009 Mbps ✓
```

TCP pause (wait for ACKs) 100ms, then queue bursts:

```
t=X+100ms: elapsed=100ms → credit=12,500 → send 8 pkts (12,112B) → credit→0
           rate naturally averaged over the 100ms wall-clock interval ✓
```

### 100 Mbps, pacing_burst=50000

```
t=0ms:   credit=0 → batch=0 → sleep(1ms)  (MTU/12.5MB < 1ms → floor)

t=1ms:   queue has 40 packets (60,560 bytes)
         elapsed=1ms → credit=12,500 → send 8 pkts → credit→0
         credit=0 → no sleep, loop immediately

t=1ms+:  elapsed≈0 → credit≈0 → batch=0 → sleep(1ms)
         ... ~8 packets per ms = ~12 MB/s = 96 Mbps (≈100 Mbps with overhead)
```

Continuous TCP flow:

```
With data always queued, credit is continuously earn→consume→earn,
rate always tracks bw_bytes ✓
```

---

## v1 vs v2 Summary

| Dimension | v1 (current) | v2 (credit) |
|-----------|-------------|------------|
| Rate model | `sleep(batch/bw)` *after* TX | `credit += Δt × bw` *before* TX |
| Time base | Relative (per-tick) | Absolute (`CLOCK_MONOTONIC`) |
| Quota carry-over | ❌ Discarded | ✅ Automatic via credit accumulation |
| Error correction | ❌ None | ✅ Wall-clock automatically absorbs all drift |
| Idle interval | Fixed `pacing_interval_us` (1ms) | Dynamic `clamp(MTU/bw, 1ms, 100ms)` |
| Burst limit | Fixed `burst` per tick | Credit naturally capped at `pacing_burst` |
| TCP scheduling | 3-round fixed burst allocation | 3-round dynamic credit allocation |
| Configuration | `pacing_burst` + `pacing_interval_us` (coupled) | `pacing_burst` (single, clear semantics) |

---

## Files to Modify

| File | Change |
|------|--------|
| `tools/lkl/ipacc-ng/pacing.h` | `struct pacing`: add `credit` field, remove `pacing_interval_us` |
| `tools/lkl/ipacc-ng/pacing.c` | Rewrite `pacing_drain()` core loop; adjust `pacing_init()`; simplify `resolve_defaults()` |
| `tools/lkl/ipacc-ng/config.c` | Remove `--pacing-interval` option and config key |
| `tools/lkl/ipacc-ng/main.h` | Remove `OPT_PACING_INTERVAL` if any |
| `tools/lkl/ipacc-ng/main.c` | Remove `--pacing-interval` CLI |
| `tools/lkl/docs/pacing-module-design.md` | Update to reflect v2 |
| `tools/lkl/tests/unit/test_pacing.c` | Extend tests: credit boundary conditions, dynamic idle, wall-clock drift |
