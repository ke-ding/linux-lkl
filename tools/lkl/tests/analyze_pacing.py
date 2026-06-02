#!/usr/bin/env python3
"""
analyze_pacing.py — offline pcap analysis for pacing shaping validation.

Reads a pcap capture taken on the WAN egress of a forward-only gateway
and verifies three invariants against the configured pacing parameters.

Invariants:
  1. Credit upper bound:  Σlen(window) ≤ burst_bytes + window_s * bw_bytes
  2. Rate convergence:    100ms-window throughput → bw within ±5% after warmup
  3. No starvation:       any 100ms window throughput ≥ 90% bw after warmup

Usage:
  python3 analyze_pacing.py capture.pcap --bw 100 --burst 131072
  python3 analyze_pacing.py capture.pcap --bw 100 --burst 131072 --json
"""

import argparse
import json
import sys

try:
    from scapy.all import rdpcap
except ImportError:
    print("ERROR: scapy required.  pip install scapy", file=sys.stderr)
    sys.exit(1)


def load_pcap(path):
    """Load pcap, return list of (time_s, pkt_len) sorted by time."""
    pkts = rdpcap(path)
    records = []
    for p in pkts:
        ts_s = float(p.time)
        pkt_len = getattr(p, 'wirelen', None) or len(p)
        if pkt_len > 0:
            records.append((ts_s, pkt_len))
    return records


def check_credit_bound(records, bw_bytes, burst_bytes):
    """
    Invariant 1: For any window [t0, t1]:
        Σlen ≤ burst_bytes + (t1 - t0) * bw_bytes
    Sweep window sizes [1ms, 5ms, 10ms, 50ms, 100ms, 500ms, 1s].
    Returns (passed, max_excess_pct, violations).
    """
    window_sizes_s = [0.001, 0.005, 0.010, 0.050, 0.100, 0.500, 1.0]

    if not records:
        return True, 0.0, []

    max_excess_pct = 0.0
    violations = []

    for wsize in window_sizes_s:
        credit_limit = burst_bytes + wsize * bw_bytes

        # Sliding window: two-pointer over sorted records
        left = 0
        window_sum = 0

        for right in range(len(records)):
            t_right = records[right][0]
            window_sum += records[right][1]

            # Shrink from left until window fits in wsize
            while left <= right and t_right - records[left][0] > wsize:
                window_sum -= records[left][1]
                left += 1

            if window_sum > credit_limit:
                excess_pct = (window_sum - credit_limit) / credit_limit * 100
                if excess_pct > max_excess_pct:
                    max_excess_pct = excess_pct
                violations.append({
                    "window_s": wsize,
                    "t_start": round(records[left][0], 6),
                    "sum_bytes": window_sum,
                    "limit": round(credit_limit, 1),
                    "excess_pct": round(excess_pct, 2),
                })

    passed = max_excess_pct <= 2.0   # 2%: IPACC_MAX_FRAME tolerance + pcap noise
    return passed, round(max_excess_pct, 4), violations[:50]


def check_rate_convergence(records, bw_mbps, bw_bytes, warmup_s=0.5):
    """
    Invariant 2: After warmup, 100ms-window avg throughput → bw within ±5%.
    Returns (passed, steady_state_mbps, deviation_pct).
    """
    if len(records) < 2:
        return False, 0.0, 100.0

    window_s = 0.100  # 100ms
    t0 = records[0][0]
    t_end = records[-1][0]

    # Sample at 10ms steps
    step_s = 0.010
    windows = []

    for t_win_start_f in [t0 + i * step_s
                           for i in range(int((t_end - t0) / step_s) + 1)]:
        t_win_end = t_win_start_f + window_s

        # Count bytes in [t_win_start, t_win_end]
        cur_sum = 0
        for ts_s, pkt_len in records:
            if ts_s >= t_win_end:
                break
            if ts_s >= t_win_start_f:
                cur_sum += pkt_len

        win_mbps = cur_sum * 8.0 / window_s / 1e6
        windows.append((t_win_start_f - t0, win_mbps))

    # Only consider windows after warmup
    steady = [w for w in windows if w[0] >= warmup_s]
    if len(steady) < 10:
        return False, 0.0, 100.0

    avg_mbps = sum(w[1] for w in steady) / len(steady)
    deviation_pct = abs(avg_mbps - bw_mbps) / bw_mbps * 100
    passed = deviation_pct <= 5.0

    return passed, round(avg_mbps, 2), round(deviation_pct, 2)


def check_no_starvation(records, bw_bytes, warmup_s=0.5):
    """
    Invariant 3: After warmup, any 100ms window throughput >= 90% of bw.
    Returns (passed, min_window_pct).
    """
    if len(records) < 2:
        return False, 0.0

    window_s = 0.100
    expected_bytes = bw_bytes * window_s
    threshold = expected_bytes * 0.90

    t0 = records[0][0]
    t_end = records[-1][0]

    # Slide 100ms windows at 50ms steps
    step_s = 0.050
    min_pct = 100.0

    for t_win_start_f in [t0 + i * step_s
                           for i in range(int((t_end - t0 - window_s) / step_s) + 1)]:
        if t_win_start_f - t0 < warmup_s:
            continue

        t_win_end = t_win_start_f + window_s

        # Count bytes in window
        cur_sum = 0
        for ts_s, pkt_len in records:
            if ts_s >= t_win_end:
                break
            if ts_s >= t_win_start_f:
                cur_sum += pkt_len

        win_pct = cur_sum / expected_bytes * 100
        if win_pct < min_pct:
            min_pct = win_pct

    passed = min_pct >= 90.0
    return passed, round(min_pct, 2)


def main():
    parser = argparse.ArgumentParser(
        description="Offline pacing shaping invariant checker")
    parser.add_argument("pcap", help="Path to pcap file (WAN egress capture)")
    parser.add_argument("--bw", type=float, required=True,
                        help="Configured WAN bandwidth (Mbps)")
    parser.add_argument("--burst", type=int, default=131072,
                        help="Configured pacing burst (bytes, default 128KB)")
    parser.add_argument("--json", action="store_true",
                        help="Output JSON report")
    args = parser.parse_args()

    bw_bytes = args.bw * 1e6 / 8.0
    burst_bytes = args.burst

    records = load_pcap(args.pcap)
    if not records:
        print("ERROR: no packets found in pcap", file=sys.stderr)
        sys.exit(1)

    num_pkts = len(records)
    duration_s = records[-1][0] - records[0][0]
    total_bytes = sum(r[1] for r in records)
    avg_mbps = total_bytes * 8.0 / duration_s / 1e6 if duration_s > 0 else 0

    # Run invariants
    bound_ok, max_excess, violations = check_credit_bound(
        records, bw_bytes, burst_bytes)
    conv_ok, steady_mbps, dev_pct = check_rate_convergence(
        records, args.bw, bw_bytes)
    starv_ok, min_pct = check_no_starvation(records, bw_bytes)

    all_pass = bound_ok and conv_ok and starv_ok

    if args.json:
        report = {
            "params": {
                "bw_mbps": args.bw,
                "bw_bytes": bw_bytes,
                "burst_bytes": burst_bytes,
            },
            "capture": {
                "num_packets": num_pkts,
                "duration_s": round(duration_s, 3),
                "total_bytes": total_bytes,
                "avg_mbps": round(avg_mbps, 2),
            },
            "invariants": {
                "credit_bound": {
                    "passed": bound_ok,
                    "max_excess_pct": max_excess,
                    "num_violations": len(violations),
                },
                "rate_convergence": {
                    "passed": conv_ok,
                    "steady_state_mbps": steady_mbps,
                    "deviation_pct": dev_pct,
                },
                "no_starvation": {
                    "passed": starv_ok,
                    "min_window_pct": min_pct,
                },
            },
            "all_pass": all_pass,
        }
        print(json.dumps(report, indent=2))
    else:
        print(f"Pacing Validation Report")
        print(f"{'='*50}")
        print(f"  Packets:  {num_pkts}")
        print(f"  Duration: {duration_s:.2f}s")
        print(f"  Avg rate: {avg_mbps:.2f} Mbps (target: {args.bw} Mbps)")
        print()
        print(f"  Invariant 1 — Credit bound:")
        print(f"    {'PASS' if bound_ok else 'FAIL'}: max excess "
              f"{max_excess:.4f}% ({len(violations)} violations)")
        print(f"  Invariant 2 — Rate convergence:")
        print(f"    {'PASS' if conv_ok else 'FAIL'}: steady={steady_mbps:.2f} "
              f"Mbps, dev={dev_pct:.2f}%")
        print(f"  Invariant 3 — No starvation:")
        print(f"    {'PASS' if starv_ok else 'FAIL'}: min window "
              f"{min_pct:.1f}% of bw")
        print()
        print(f"  Overall: {'ALL PASS' if all_pass else 'SOME FAILED'}")

    return 0 if all_pass else 1


if __name__ == "__main__":
    sys.exit(main())
