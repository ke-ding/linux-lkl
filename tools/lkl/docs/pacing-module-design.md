> **DEPRECATED** (2026-06). The pacing module has been replaced by kernel-side
> HTB+FQ qdisc scheduling. See `docs/superpowers/specs/2026-06-05-kernel-qdisc-htb-fq-pacing-design.md`
> for the new architecture.

# Pacing Module Design

> **Current version: v2 (credit-accumulation model)** — implemented 2026-06.
> See also: `pacing-v2-credit-model-design.md` for detailed algorithm spec.

## Overview

Replace the `rate_ctl` module (RED-based rate limiting) with a pure `pacing`
module that controls WAN egress rate by time-interval batching.  The module
sends packets through a dedicated drain thread at a rate matching the
configured WAN bandwidth, preventing line-rate bursts from overflowing
downstream shaper buffers.

Key differences from the old `rate_ctl`:
- No RED — pacing controls rate by sleep intervals, not queue occupancy
- No token bucket — batch sleep time directly enforces the rate
- Dual SPSC queues — TCP and non-TCP traffic separated for priority scheduling
- Pacing enabled by default; `--disable-pacing` to turn off

## Architecture

```
LKL TCP stack
    │
    ↓ adapter_tx()
    │
pacing_enqueue(pkt, len, class):
    │
    ├─ [pacing disabled?] → direct netio_tx() → WAN NIC
    │
    └─ [pacing enabled]:
        │
        ├─ class queue full? → tail drop
        └─ enqueue into per-class SPSC ring
                │
                ↓
        drain thread (dedicated host thread):
            loop:
                batch = 0
                non_tcp_batch = 0

                // Snapshot queue state at tick start
                has_tcp     = !tcp_empty()
                has_non_tcp = !non_tcp_empty()

                // Reserve space for non-TCP only when both compete
                non_tcp_reserve = (has_tcp && has_non_tcp)
                    ? pacing_burst × max_non_tcp_pct / 100
                    : 0

                // Round 1: TCP first, within reserved limit
                limit = pacing_burst - non_tcp_reserve
                while tcp_peek() && batch + len ≤ limit:
                    netio_tx(pkt)
                    tcp_consume()
                    batch += len

                // Round 2: Non-TCP, dynamic cap
                //   If TCP still has data → capped at reserve
                //   If TCP emptied    → gets full remaining budget
                non_tcp_cap = tcp_peek() ? non_tcp_reserve
                                         : pacing_burst - batch
                while non_tcp_peek()
                      && batch + len ≤ pacing_burst
                      && non_tcp_batch + len ≤ non_tcp_cap:
                    netio_tx(pkt)
                    non_tcp_consume()
                    batch += len
                    non_tcp_batch += len

                // Round 3: TCP reclaims unused reservation
                while tcp_peek() && batch + len ≤ pacing_burst:
                    netio_tx(pkt)
                    tcp_consume()
                    batch += len

                if batch > 0:
                    nanosleep(batch / BW_bytes)  // rate enforcement
                else:
                    nanosleep(pacing_interval)   // idle polling
```

## Parameters

| Parameter | Type | Default | Description |
|-----------|------|---------|-------------|
| `wan_bandwidth_bps` | uint64 | required | WAN bandwidth (bps) |
| `wan_rtt_ms` | int | required | WAN RTT (ms, for BDP derivation outside pacing) |
| `enabled` | int | 1 | 0 = disable pacing |
| `pacing_burst` | int | 32768 | Max bytes per tick AND credit cap (downstream buffer capacity, typ. 32KB) |
| `queue_factor` | int | 8 | TCP queue = max(pacing_burst × factor, BDP/4) |
| `tcp_priority` | int | 1 | Always drain TCP first before non-TCP |
| `max_non_tcp_pct` | int | 10 | Max non-TCP bandwidth share (%) |

## Queue Sizing

### TCP Queue

```
tcp_capacity_bytes = max(
    pacing_burst × queue_factor,   // cover pacing jitter + multiplexing
    BDP / 4                        // absorb non-pacing-CC window bursts
)
tcp_capacity_pkts = clamp(tcp_capacity_bytes / 1500, 128, 16384)
```

### Non-TCP Queue

```
non_tcp_capacity_pkts = 128   // fixed: non-TCP has no congestion control,
                              // no large bursts; 128 pkts ≈ 192KB @ 1500B
```

Non-TCP traffic (ARP, ICMP, DNS, small UDP) has fundamentally different
characteristics from TCP:
- No congestion control → no large window bursts
- Packet rates are orders of magnitude lower
- Loss is acceptable (UDP makes no delivery guarantees)

A fixed 128-packet buffer for non-TCP is generous and eliminates the need for
a second BDP-scaled queue allocation.

## TCP Priority Scheduling

Three-round drain logic per pacing tick:

```
// Snapshot: is each queue non-empty?
has_tcp     = !tcp_empty()
has_non_tcp = !non_tcp_empty()

// Reserve: only when both classes compete
non_tcp_reserve = (has_tcp && has_non_tcp)
    ? pacing_burst × max_non_tcp_pct / 100
    : 0

Round 1 — TCP first (within limit = pacing_burst - reservation)
Round 2 — Non-TCP (dynamic cap: TCP-still-has → capped at reserve,
                    TCP-emptied  → gets full remaining budget)
Round 3 — TCP reclaim (takes any unused reservation)
```

This guarantees:
- **TCP always has priority**: drained first every tick (Round 1)
- **Non-TCP never starves**: at least `pacing_burst × max_non_tcp_pct / 100` bytes reserved per tick when both classes are active (Round 2)
- **No bandwidth waste**: when TCP is idle, non-TCP gets full `pacing_burst`; when non-TCP is idle, TCP gets full `pacing_burst` (Round 2 dynamic cap)
- **TCP reclaim**: if non-TCP uses less than its reservation, TCP takes the remainder (Round 3)
- Non-TCP bandwidth ≤ configured percentage of WAN bandwidth when competing with TCP

## Rate Enforcement (v2 Credit Model)

The drain thread earns *credit* based on elapsed wall-clock time
(`CLOCK_MONOTONIC`), consumes it by sending packets, and dynamically sleeps
when the queue is empty:

```
/* Each tick */
credit += elapsed_ns × BW_bytes / 1e9    // earn from real time
credit  = min(credit, pacing_burst)      // cap to downstream buffer

/* Three-round scheduling consumes credit */
R1: TCP first (within credit - non_tcp_reserve)
R2: Non-TCP (dynamic cap based on TCP queue state)
R3: TCP reclaim (unused non-TCP credit)

if no data sent:
    sleep(MTU / BW_bytes, clamped to [1ms, 100ms])
```

Key properties:
- **Quota carry-over**: unused credit persists across ticks (no waste)
- **Self-correcting**: wall-clock base absorbs all `nanosleep()` drift
- **Dynamic idle**: sleep adapts to bandwidth (12ms at 1Mbps, 1ms at 622Mbps)
- **Credit cap**: `pacing_burst` is the downstream device buffer capacity

## Extreme Case Analysis

### 9.6 kbps, 500ms RTT

```
BW_bytes = 1200 B/s
BDP = 600 B
pacing_burst = 1500 B (effectively 1 MTU)
TCP queue = max(1500×8, 600/4) = max(12KB, 150B) = 12KB → 128 pkts (min)
Non-TCP queue = 128 pkts

Drain: 1 packet every 1.25s (serialization-limited)
       TCP always gets it; non-TCP gets 150B/tick
```
Serialization delay (1.25s/MTU) dominates propagation delay (250ms one-way).

### 622 Mbps, 1500ms RTT

```
BW_bytes = 77.75 MB/s
BDP = 116.6 MB
pacing_burst = 32 KB
TCP queue = max(800KB, 29.2MB) = 29.2MB → 16384 pkts (max)

Drain: 1.29ms sleep between 100KB batches
       TCP queue absorbs ~29MB of BBR probe_bw surge
       Non-TCP gets 10KB per tick = ~7.75 Mbps
```

### 622 Mbps, 1ms RTT

```
BDP = 77.8 KB (very small pipe)
TCP queue = max(800KB, 77.8KB/4) = 800KB → 533 pkts
```
Small BDP → queue dominated by pacing_burst × factor.

## CLI / Config Interface

```
--wan-bandwidth 100     # Mbps (required)
--wan-rtt 500           # ms (required)
--disable-pacing        # turn off pacing (default: enabled)
--pacing-burst 200000   # override auto 32KB
--queue-factor 16       # override auto 8
--tcp-priority 0        # disable TCP priority
--max-non-tcp-pct 20    # non-TCP max 20% (default 10)
```

Config file keys:
```
wan_bandwidth=100
wan_rtt=500
disable_pacing=0
pacing_burst=200000
queue_factor=16
tcp_priority=1
max_non_tcp_pct=20
```

## C API

```c
// pacing.h

#define PACING_CLASS_TCP     0
#define PACING_CLASS_NON_TCP 1

struct pacing_cfg {
    int      enabled;            // 1 = on (default), 0 = off
    uint64_t wan_bandwidth_bps;  // WAN bandwidth (bps)
    int      wan_rtt_ms;         // WAN RTT (ms)
    int      pacing_burst;       // max bytes per tick, 0 = auto (32KB)
    int      pacing_interval_us; // idle poll interval (µs), 0 = auto (1000)
    int      queue_factor;       // TCP queue multiplier, 0 = auto (8)
    int      tcp_priority;       // 1 = drain TCP first (default)
    int      max_non_tcp_pct;    // non-TCP bandwidth cap (%), default 10
};

struct pacing {
    // Per-class SPSC queues
    struct pacing_entry *tcp_queue;
    _Atomic int          tcp_head;
    _Atomic int          tcp_tail;
    _Atomic uint64_t     tcp_bytes;
    int                  tcp_capacity;

    struct pacing_entry *non_tcp_queue;
    _Atomic int          non_tcp_head;
    _Atomic int          non_tcp_tail;
    _Atomic uint64_t     non_tcp_bytes;
    int                  non_tcp_capacity;

    // Pacing parameters
    uint64_t     bw_bytes;
    _Atomic int  pacing_burst;
    _Atomic int  pacing_interval_us;

    // TCP priority
    int          tcp_priority;
    int          max_non_tcp_pct;

    // Drain thread
    lkl_thread_t drain_tid;
    _Atomic int  drain_running;
    struct ipacc_netio *wan_nio;

    // Statistics
    struct pacing_stats stats;
};

int  pacing_init(struct pacing *p, const struct pacing_cfg *cfg,
                 struct ipacc_netio *wan_nio);
void pacing_destroy(struct pacing *p);
int  pacing_enqueue(struct pacing *p, void *pkt, int len, int class);
```

## File Changes

| Action | File |
|--------|------|
| Rename + rewrite | `rate_ctl.h` → `pacing.h` |
| Rename + rewrite | `rate_ctl.c` → `pacing.c` |
| Modify | `config.h`, `config.c` |
| Modify | `main.h`, `main.c` |
| Modify | `netio.c` |
| Modify | `session.h`, `session.c` |
| Modify | `stats.c` |
| Modify | `lkl_proxy.c` |
| Rewrite | `tests/unit/test_rate_ctl.c` → `tests/unit/test_pacing.c` |
| Modify | `tests/unit/Makefile`, `tests/integration/Makefile` |
| Modify | `tests/integration/test_session_rate.c` |
| Modify | `tests/integration/test_classify_adapter.c` |
| Modify | `tests/integration/test_data_path.c` |
| Modify | `tests/integration/test_classify_session.c` |
| Modify | `tests/unit/test_stats.c` |
| Modify | `tests/unit/test_scps.c` |
| Modify | `ipacc-ng/Build` |
| Rename + modify | `tests/rate_ctl_bench.py` → `tests/pacing_bench.py` |
| Remove | `tests/test_rate_ctl.py` (old E2E RED tests) |
