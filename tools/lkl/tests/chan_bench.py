#!/usr/bin/env python3
"""
Channel bandwidth baseline benchmark.

Creates a veth pair with tc ingress police for bandwidth limiting
(no delay / no loss / no jitter) and runs iperf3 between the two
namespaces to measure actual constrained throughput.

Usage:
  sudo ./chan_bench.py --bw 100 --trials 10 --duration 30
"""
import subprocess as sp
import time, json, sys, argparse, statistics
from pathlib import Path

RESULTS_DIR = Path(__file__).resolve().parent / "baselines"
RESULTS_DIR.mkdir(parents=True, exist_ok=True)


def run(cmd):
    return sp.run(cmd, shell=True, capture_output=True, text=True)


def cleanup():
    for ns in ["cb0", "cb1"]:
        run(f"ip netns del {ns} 2>/dev/null")
    for d in ["cb-v0", "cb-v1"]:
        run(f"ip link del {d} 2>/dev/null")
    time.sleep(0.3)


def setup(bw_mbps):
    """Create a veth pair with tc police for bandwidth constraint."""
    cleanup()

    run("ip netns add cb0")
    run("ip netns add cb1")
    run("ip link add cb-v0 type veth peer name cb-v1")
    run("ip link set cb-v0 netns cb0")
    run("ip link set cb-v1 netns cb1")
    run("ip netns exec cb0 ip addr add 10.100.0.1/24 dev cb-v0")
    run("ip netns exec cb1 ip addr add 10.100.0.2/24 dev cb-v1")
    run("ip netns exec cb0 ip link set cb-v0 up")
    run("ip netns exec cb1 ip link set cb-v1 up")
    run("ip netns exec cb0 ip link set lo up")
    run("ip netns exec cb1 ip link set lo up")
    # Disable TSO/GSO which amplify drops on police
    for ns_if in ("cb0 cb-v0", "cb1 cb-v1"):
        run(f"ip netns exec {ns_if.replace(' ', ' ')} ethtool -K {ns_if.split()[1]} tso off gso off gro off 2>/dev/null")

    # Ingress police: the only rate limiter that works on veth
    # Use kbit for rate (supports fractional Mbps) and bytes for burst
    rate_kbit = int(bw_mbps * 1000)
    # burst = bw_mbps * 125 KB, with a floor of 8 KB (enough for a few MTU)
    burst_bytes = max(int(bw_mbps * 125 * 1024), 8192)
    run(f"ip netns exec cb1 tc qdisc add dev cb-v1 handle ffff: ingress")
    run(f"ip netns exec cb1 tc filter add dev cb-v1 parent ffff: protocol ip prio 1 u32 "
        f"match u32 0 0 police rate {rate_kbit}kbit burst {burst_bytes}b drop flowid :1")

    # Verify
    r = run("ip netns exec cb1 tc filter show dev cb-v1 ingress")
    if "police" not in r.stdout:
        print(f"WARN: police filter not found on cb-v1")


def single_trial(bw_mbps, duration, port):
    """Run one iperf3 test. Returns throughput_mbps or None on failure."""
    run(f"ip netns exec cb1 iperf3 -s -p {port} --daemon --logfile /tmp/cb_bench_{port}.log")
    time.sleep(0.3)

    r = run(f"timeout {duration + 30} ip netns exec cb0 iperf3 -c 10.100.0.2 -p {port} -t {duration} -J")
    time.sleep(0.5)

    try:
        d = json.loads(r.stdout)
        mbps = d["end"]["sum_received"]["bits_per_second"] / 1e6
        return mbps
    except (json.JSONDecodeError, KeyError, TypeError):
        # Try server log
        try:
            with open(f"/tmp/cb_bench_{port}.log") as f:
                for line in f:
                    if "receiver" in line:
                        import re
                        m = re.search(r'(\d+\.?\d*)\s+Mbits/sec', line)
                        if m:
                            return float(m.group(1))
        except (OSError, ValueError):
            pass
        return None


def main():
    parser = argparse.ArgumentParser(description="Channel bandwidth baseline benchmark")
    parser.add_argument("--bw", type=float, default=100, help="Target bandwidth (Mbps)")
    parser.add_argument("--trials", type=int, default=3, help="Number of trials")
    parser.add_argument("--duration", type=int, default=300, help="iperf3 duration per trial (s)")
    args = parser.parse_args()

    print(f"=== Channel Baseline: {args.bw} Mbps, {args.trials} trials x {args.duration}s ===")
    print()

    setup(args.bw)

    # Quick connectivity check
    r = run("ip netns exec cb0 ping -c 1 -W 2 10.100.0.2")
    if r.returncode != 0:
        print("ERROR: no connectivity")
        cleanup()
        return 1
    print("Connectivity: OK")

    results = []
    port = 5201

    for t in range(args.trials):
        port += 1
        print(f"  Trial {t+1}/{args.trials}...", end=" ", flush=True)
        mbps = single_trial(args.bw, args.duration, port)
        if mbps is not None:
            results.append(mbps)
            print(f"{mbps:.2f} Mbps")
        else:
            print("FAILED")

        # Kill leftover iperf3
        run("pkill -f 'iperf3 -s' 2>/dev/null")
        time.sleep(0.5)

    cleanup()

    if len(results) < args.trials // 2:
        print(f"\nERROR: Too few successful trials ({len(results)}/{args.trials})")
        return 1

    avg = statistics.mean(results)
    stdev = statistics.stdev(results) if len(results) > 1 else 0.0
    efficiency = avg / args.bw * 100

    print(f"\n{'='*50}")
    print(f"  Bandwidth:  {args.bw} Mbps")
    print(f"  Trials:     {len(results)}/{args.trials} successful")
    print(f"  Avg:        {avg:.2f} Mbps")
    print(f"  StdDev:     {stdev:.2f} Mbps ({stdev/avg*100:.1f}%)" if avg > 0 else "")
    print(f"  Efficiency: {efficiency:.1f}%")
    print(f"{'='*50}")

    # Save baseline
    baseline = {
        "target_bw_mbps": args.bw,
        "avg_mbps": round(avg, 2),
        "stdev_mbps": round(stdev, 2),
        "efficiency_pct": round(efficiency, 1),
        "num_trials": len(results),
        "duration_s": args.duration,
        "individual_results": [round(r, 2) for r in results],
    }
    bw_str = f"{args.bw:.4f}".rstrip('0').rstrip('.')
    outfile = RESULTS_DIR / f"baseline_{bw_str}mbps.json"
    json.dump(baseline, open(outfile, "w"), indent=2)
    print(f"\nBaseline saved to {outfile}")

    return 0


if __name__ == "__main__":
    sys.exit(main())
