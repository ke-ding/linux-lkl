# UDP Pacing Shaping Validator

> **Status:** Design approved, implementing

## Goal

Verify pacing shaping correctness using UDP Poisson traffic + pcap timestamp recording + offline analysis. Eliminates TCP cwnd/ACK interference entirely.

## Architecture

```
                    tc ingress police (bw cap)
                          ↓
[udp_sender] → LAN veth → [gw forward-only+pacing] → WAN veth → [udp_sink]
                    ↑                                     ↓
              Poisson arrival                      tcpdump -w .pcap
               rate > bw                                   ↓
                                                     analyze_pacing.py
```

Pacing acts as a **buffer fill-level maintainer**: initial burst fills downstream buffer; each tick refills exactly what the downstream serialiser drained since the last tick. Too fast → buffer overflow; too slow → buffer starvation (under-utilisation).

## Components

### 1. `udp_sender.c` — UDP Poisson traffic generator

- **Poisson arrival**: inter-arrival time ~ Exp(1/λ), where λ = avg_rate_bps / (8 * avg_pkt_size)
- **Mixed packet sizes**: uniform random [64, 1500] bytes
- **Target**: specified IP:port (usually server_ns side)
- **Parameters**: `--dst-ip`, `--dst-port`, `--rate-mbps` (average send rate, > bw to keep queue non-empty)
- **Duration**: `--duration` seconds
- **Implementation**: single-threaded, `nanosleep` between sends with exponential-distributed intervals

### 2. `pacing_validate.py` — test harness

- Setup: netns + veth pairs + tc ingress police (bidirectional) + start gw (forward-only+pacing)
- Run: start tcpdump on WAN_VETH → start udp_sender → wait duration → stop
- Teardown: cleanup
- Output: `--out-dir` with pcap + params.json

### 3. `analyze_pacing.py` — offline pcap analysis

Reads pcap (scapy), extracts (timestamp_ns, pkt_len) sequence, verifies:

#### Invariant 1: Credit upper bound

For any time window [t0, t1], total bytes sent must not exceed the maximum credit:
```
Σ len(pkt_i)  ≤  burst_bytes  +  (t1 - t0) * bw_bytes_per_sec
```

Verification: sliding window sweep over window sizes [1ms, 5ms, 10ms, 50ms, 100ms, 500ms, 1s].
For each size, slide across the entire trace, compute max Σlen in window, check against bound.

#### Invariant 2: Long-term rate convergence

100ms-window smoothed throughput converges to bw within ±5% after a 500ms warmup.

#### Invariant 3: No starvation

After warmup, any 100ms window throughput ≥ 90% of bw (buffer never runs completely dry for extended periods).

### Output

JSON report:
```json
{
  "params": {"bw_mbps": 100, "burst_bytes": 131072, "sender_rate_mbps": 150},
  "num_packets": 12345,
  "duration_s": 10.0,
  "invariants": {
    "credit_bound": {"passed": true, "max_excess_pct": 0.0},
    "rate_convergence": {"passed": true, "steady_state_mbps": 99.2, "deviation_pct": 0.8},
    "no_starvation": {"passed": true, "min_window_pct": 93.5}
  }
}
```

## Files

| File | Action | Description |
|------|--------|-------------|
| `tools/lkl/tests/udp_sender.c` | New | Poisson UDP traffic generator |
| `tools/lkl/tests/pacing_validate.py` | New | Test harness: setup, run, teardown |
| `tools/lkl/tests/analyze_pacing.py` | New | Offline pcap analysis with invariants |

## Build

```bash
gcc -O2 -o tools/lkl/tests/udp_sender tools/lkl/tests/udp_sender.c -lm -lpthread
```

## Usage

```bash
# Run validation
sudo python3 tools/lkl/tests/pacing_validate.py --bw 100 --rtt 2 --duration 10 \
    --sender-rate 150 --out-dir /tmp/pacing_val

# Analyze
python3 tools/lkl/tests/analyze_pacing.py /tmp/pacing_val/capture.pcap \
    --bw 100 --burst 131072
```
