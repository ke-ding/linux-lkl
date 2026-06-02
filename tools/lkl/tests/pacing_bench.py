#!/usr/bin/env python3
"""
pacing_bench.py — standalone pacing performance benchmark.

Architecture:
  client_ns (iperf3 -c)
     ↕ veth
  gw (--forward-only (pacing on by default))   ← single ipacc-ng instance
     ↕ veth + tc netem (minimal RTT)
  server_ns (iperf3 -s)

Wire-level efficiency: accounts for Eth(14) + IP(20) + TCP(20) + CRC(4)
+ IFG(12) + Preamble(8) = 78 bytes per-frame overhead on top of TCP MSS.

Usage:
  sudo python3 pacing_bench.py --bw 100
  sudo python3 pacing_bench.py --bw-list 10,50,100,155,622
  sudo python3 pacing_bench.py --bw-list all --duration 15 --json
"""

import argparse
import json
import os
import subprocess
import sys
import time
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parent.parent.parent.parent
IPACC_BIN = REPO_ROOT / "tools" / "lkl" / "ipacc-ng" / "ipacc-ng"

CLIENT_NS = "rtb_client"
SERVER_NS = "rtb_server"
LAN_VETH = "rtb-l0"
LAN_PEER = "rtb-l0-peer"
WAN_VETH = "rtb-w0"
WAN_PEER = "rtb-w0-peer"
CLIENT_IP = "10.210.0.1"
SERVER_IP = "10.210.0.2"
IPREFIX = 24

# Full bandwidth test matrix (Mbps) per project spec
ALL_BANDWIDTHS_MBPS = [
    0.0096, 0.032, 0.064, 0.128, 0.256, 0.512,
    1, 2, 8, 26, 35, 50, 100, 155, 622,
]

# Wire-level per-frame overhead (bytes), excluding payload
# Eth header(14) + IP header(20) + TCP header(20)
#   + Eth CRC(4) + Inter-Frame Gap(12) + Preamble(8)
FRAME_OVERHEAD = 78

# TCP MSS for wire efficiency calculation (1500 MTU - 20 IP - 20 TCP)
DEFAULT_MSS = 1460


def run(cmd, check=True, **kwargs):
    return subprocess.run(cmd, check=check, **kwargs)


# ---------------------------------------------------------------------------
# Topology setup / teardown
# ---------------------------------------------------------------------------

def setup():
    """Create namespaces, veth pairs, and assign IPs."""
    for ns in [CLIENT_NS, SERVER_NS]:
        run(["ip", "netns", "del", ns], check=False)
    for link in [LAN_VETH, WAN_VETH]:
        run(["ip", "link", "del", link], check=False)

    run(["ip", "netns", "add", CLIENT_NS])
    run(["ip", "netns", "add", SERVER_NS])
    for ns in [CLIENT_NS, SERVER_NS]:
        run(["ip", "netns", "exec", ns, "ip", "link", "set", "lo", "up"])

    # LAN veth pair
    run(["ip", "link", "add", LAN_VETH, "type", "veth", "peer", "name", LAN_PEER])
    run(["ip", "link", "set", LAN_VETH, "up"])
    run(["ip", "link", "set", LAN_PEER, "netns", CLIENT_NS])
    run(["ip", "netns", "exec", CLIENT_NS, "ip", "addr", "add",
         f"{CLIENT_IP}/{IPREFIX}", "dev", LAN_PEER])
    run(["ip", "netns", "exec", CLIENT_NS, "ip", "link", "set", LAN_PEER, "up"])

    # WAN veth pair
    run(["ip", "link", "add", WAN_VETH, "type", "veth", "peer", "name", WAN_PEER])
    run(["ip", "link", "set", WAN_VETH, "up"])
    run(["ip", "link", "set", WAN_PEER, "netns", SERVER_NS])
    run(["ip", "netns", "exec", SERVER_NS, "ip", "addr", "add",
         f"{SERVER_IP}/{IPREFIX}", "dev", WAN_PEER])
    run(["ip", "netns", "exec", SERVER_NS, "ip", "link", "set", WAN_PEER, "up"])

    # Disable TSO/GSO/GRO
    for ns, peer in [(CLIENT_NS, LAN_PEER), (SERVER_NS, WAN_PEER)]:
        run(["ip", "netns", "exec", ns, "ethtool", "-K", peer,
             "tx", "off"], check=False)


def setup_netem(rtt_ms):
    """Apply symmetric tc-netem delay (rtt_ms/2 each side)."""
    if rtt_ms <= 0:
        return
    one_way = f"{rtt_ms / 2}ms"
    run(["ip", "netns", "exec", SERVER_NS,
         "tc", "qdisc", "replace", "dev", WAN_PEER, "root",
         "netem", "delay", one_way])
    run(["ip", "netns", "exec", CLIENT_NS,
         "tc", "qdisc", "replace", "dev", LAN_PEER, "root",
         "netem", "delay", one_way])


def teardown_netem():
    """Remove tc qdiscs from veth peers."""
    for ns, dev in [(CLIENT_NS, LAN_PEER), (SERVER_NS, WAN_PEER)]:
        run(["ip", "netns", "exec", ns, "tc", "qdisc", "del",
             "dev", dev, "root"], check=False)
    for dev in [WAN_VETH, LAN_VETH]:
        run(["tc", "qdisc", "del", "dev", dev, "root"], check=False)


def cleanup(gw_proc=None, no_cleanup=False):
    """Kill gateway and clean up all test state."""
    if gw_proc:
        gw_proc.terminate()
        try:
            gw_proc.wait(timeout=10)
        except subprocess.TimeoutExpired:
            gw_proc.kill()
            gw_proc.wait()

    if no_cleanup:
        subprocess.run(["ip", "netns", "exec", SERVER_NS,
                        "pkill", "-f", "iperf3.*-s"], check=False)
        return

    subprocess.run(["ip", "netns", "exec", SERVER_NS,
                    "pkill", "-f", "iperf3.*-s"], check=False)

    teardown_netem()

    for ns in [CLIENT_NS, SERVER_NS]:
        subprocess.run(["ip", "netns", "del", ns], check=False)
    for link in [LAN_VETH, WAN_VETH]:
        subprocess.run(["ip", "link", "del", link], check=False)

    for f in ["/tmp/pacing_bench_gw.log", "/tmp/iperf3-bench-server.log"]:
        try:
            os.remove(f)
        except OSError:
            pass


# ---------------------------------------------------------------------------
# Gateway lifecycle
# ---------------------------------------------------------------------------

def start_gateway(bw_mbps, rtt_ms, pacing_burst):
    """Start ipacc-ng in forward-only mode with pacing."""
    log_path = "/tmp/pacing_bench_gw.log"
    cmd = [
        str(IPACC_BIN),
        "--lan", LAN_VETH,
        "--wan", WAN_VETH,
        "--io-mode", "rawsock",
        "--log-level", "info",
        "--log-file", log_path,
        "--wan-bandwidth", str(bw_mbps),
        "--wan-rtt", str(max(rtt_ms, 1)),
        "--pacing-burst", str(pacing_burst),
        "--forward-only",
    ]
    proc = subprocess.Popen(cmd, stdout=subprocess.DEVNULL,
                            stderr=subprocess.DEVNULL)

    deadline = time.monotonic() + 15
    while time.monotonic() < deadline:
        if proc.poll() is not None:
            log_content = ""
            if os.path.exists(log_path):
                with open(log_path) as f:
                    log_content = f.read()[-2000:]
            raise RuntimeError(
                f"Gateway exited early (code {proc.returncode}):\n{log_content}"
            )
        if os.path.exists(log_path):
            with open(log_path) as f:
                if "initialized successfully" in f.read():
                    return proc, log_path
        time.sleep(0.3)

    proc.kill()
    raise RuntimeError("Gateway did not become ready in time")


# ---------------------------------------------------------------------------
# Benchmark
# ---------------------------------------------------------------------------

def compute_wire_mbps(iperf3_data, mss, frame_overhead):
    """
    Compute wire-level throughput (Mbps) from iperf3 JSON output.

    Uses sum_received.bits_per_second (actual end-to-end throughput
    measured at the receiver) and applies wire overhead factor.
    This avoids counting retransmitted bytes that were dropped by
    the pacing queue before reaching the wire.

    wire_mbps = payload_mbps * (mss + frame_overhead) / mss
    """
    rx_bps = iperf3_data.get("end", {}).get("sum_received", {}).get("bits_per_second", 0)
    if rx_bps == 0:
        return 0.0, 0

    wire_factor = (mss + frame_overhead) / mss
    wire_mbps = (rx_bps / 1e6) * wire_factor
    return wire_mbps, rx_bps


def iperf3_payload_mbps(iperf3_data):
    """Extract application-level received throughput from iperf3 JSON."""
    bps = iperf3_data.get("end", {}).get("sum_received", {}).get("bits_per_second", 0)
    return bps / 1e6


def run_benchmark(bw_mbps, rtt_ms, duration, pacing_burst, mss, frame_overhead):
    """Run a single iperf3 transfer and return results dict."""
    log_file = "/tmp/iperf3-bench-server.log"
    subprocess.run(
        ["ip", "netns", "exec", SERVER_NS,
         "iperf3", "-s", "-p", "5201", "--daemon", "--logfile", log_file],
        check=True, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL
    )
    time.sleep(0.5)

    result = subprocess.run(
        ["ip", "netns", "exec", CLIENT_NS,
         "iperf3", "-c", SERVER_IP, "-p", "5201",
         "-t", str(duration), "-J"],
        capture_output=True, text=True, timeout=duration + 15
    )

    try:
        data = json.loads(result.stdout)
    except (json.JSONDecodeError, KeyError):
        return {"success": False, "error": "iperf3 JSON parse failed"}

    payload_mbps = iperf3_payload_mbps(data)
    wire_mbps, rx_bps = compute_wire_mbps(data, mss, frame_overhead)
    sent_bytes = data.get("end", {}).get("sum_sent", {}).get("bytes", 0)
    retrans = data.get("end", {}).get("sum_sent", {}).get("retransmits", 0)

    return {
        "success": True,
        "target_bw_mbps": bw_mbps,
        "rtt_ms": rtt_ms,
        "payload_mbps": round(payload_mbps, 2),
        "wire_mbps": round(wire_mbps, 2),
        "wire_efficiency_pct": round(wire_mbps / bw_mbps * 100, 2) if bw_mbps > 0 else 0,
        "retransmits": retrans,
        "rx_bps": rx_bps,
        "sent_bytes": sent_bytes,
        "duration_s": duration,
        "pacing_burst": pacing_burst,
        "mss": mss,
        "frame_overhead": frame_overhead,
    }


# ---------------------------------------------------------------------------
# Single-test runner (setup → test → cleanup)
# ---------------------------------------------------------------------------

def run_single_test(bw_mbps, rtt_ms, duration, pacing_burst, mss, frame_overhead, no_cleanup=False):
    """Full lifecycle for a single bandwidth test."""
    setup()
    setup_netem(rtt_ms)

    gw_proc = None
    try:
        gw_proc, _ = start_gateway(bw_mbps, rtt_ms, pacing_burst)
        result = run_benchmark(bw_mbps, rtt_ms, duration, pacing_burst,
                               mss, frame_overhead)
    finally:
        cleanup(gw_proc, no_cleanup)

    return result


# ---------------------------------------------------------------------------
# Output formatting
# ---------------------------------------------------------------------------

def print_result(result):
    """Pretty-print a single result."""
    if not result.get("success"):
        print(f"  FAIL: {result.get('error', 'unknown')}")
        return

    eff = result["wire_efficiency_pct"]
    if eff >= 95:
        tag = "OK"
    elif eff >= 85:
        tag = "OK*"
    elif eff >= 70:
        tag = "LOW"
    else:
        tag = "FAIL"

    print(f"  target={result['target_bw_mbps']:>8} Mbps  "
          f"payload={result['payload_mbps']:>8.2f} Mbps  "
          f"wire={result['wire_mbps']:>8.2f} Mbps  "
          f"eff={eff:>6.1f}%  "
          f"retr={result['retransmits']:>5}  [{tag}]")


def print_batch_header():
    print(f"{'Target(Mbps)':>12} {'Payload':>10} {'Wire':>10} "
          f"{'Efficiency':>11} {'Retr':>6}  Status")
    print("-" * 65)


def print_batch_summary(results):
    """Print summary statistics for batch run."""
    ok = [r for r in results if r.get("success")]
    if not ok:
        print("\nAll tests failed.")
        return

    effs = [r["wire_efficiency_pct"] for r in ok]
    avg_eff = sum(effs) / len(effs)
    min_eff = min(effs)
    max_eff = max(effs)
    n_ok = sum(1 for e in effs if e >= 95)
    n_okstar = sum(1 for e in effs if 85 <= e < 95)
    n_low = sum(1 for e in effs if 70 <= e < 85)
    n_fail = sum(1 for e in effs if e < 70)

    print(f"\n{'='*65}")
    print(f"  Tests: {len(results)} run, {len(ok)} successful")
    print(f"  Wire efficiency: avg={avg_eff:.1f}%  min={min_eff:.1f}%  max={max_eff:.1f}%")
    print(f"  >=95%: {n_ok}   85-95%: {n_okstar}   70-85%: {n_low}   <70%: {n_fail}")
    print(f"{'='*65}")


# ---------------------------------------------------------------------------
# Main
# ---------------------------------------------------------------------------

def main():
    parser = argparse.ArgumentParser(
        description="pacing standalone benchmark — wire-level efficiency")
    parser.add_argument("--bw", type=float, default=None,
                        help="Single bandwidth in Mbps")
    parser.add_argument("--bw-list", type=str, default=None,
                        help="Comma-separated bandwidths (Mbps), or 'all' for full matrix")
    parser.add_argument("--rtt", type=int, default=2,
                        help="WAN RTT in ms (default: 2, keep minimal for pacing test)")
    parser.add_argument("--duration", type=int, default=10,
                        help="iperf3 test duration in seconds (default: 10)")
    parser.add_argument("--pacing-burst", type=int, default=50000,
                        help="pacing burst in bytes (default: 50000)")
    parser.add_argument("--mss", type=int, default=DEFAULT_MSS,
                        help=f"TCP MSS for wire calc (default: {DEFAULT_MSS})")
    parser.add_argument("--frame-overhead", type=int, default=FRAME_OVERHEAD,
                        help=f"Per-frame L2-L4 overhead bytes (default: {FRAME_OVERHEAD})")
    parser.add_argument("--json", action="store_true",
                        help="Output results as JSON")
    parser.add_argument("--no-cleanup", action="store_true",
                        help="Leave netns/veth after test for debugging")
    args = parser.parse_args()

    if os.geteuid() != 0:
        print("ERROR: must run as root", file=sys.stderr)
        sys.exit(1)

    if not IPACC_BIN.is_file():
        print(f"ERROR: {IPACC_BIN} not found — build first", file=sys.stderr)
        sys.exit(1)

    # Check forward-only support
    help_out = subprocess.run([str(IPACC_BIN), "--help"],
                              capture_output=True, text=True)
    if "--forward-only" not in help_out.stdout:
        print("ERROR: ipacc-ng does not support --forward-only", file=sys.stderr)
        sys.exit(1)

    # Resolve bandwidth list
    bw_list = []
    if args.bw_list:
        if args.bw_list == "all":
            bw_list = ALL_BANDWIDTHS_MBPS
        else:
            bw_list = [float(x.strip()) for x in args.bw_list.split(",")]
    elif args.bw is not None:
        bw_list = [args.bw]
    else:
        bw_list = [100]  # default

    if args.json:
        # Single JSON output mode
        all_results = []
        for bw in bw_list:
            result = run_single_test(bw, args.rtt, args.duration,
                                     args.pacing_burst, args.mss, args.frame_overhead,
                                     args.no_cleanup)
            all_results.append(result)
        print(json.dumps(all_results, indent=2))
        return

    # Human-readable output
    print(f"\nPacing Benchmark: RTT={args.rtt}ms, burst={args.pacing_burst}B, "
          f"MSS={args.mss}, overhead={args.frame_overhead}B, "
          f"duration={args.duration}s")
    print(f"Topology: client_ns ←→ [gw forward-only+pacing] ←→ server_ns\n")

    all_results = []
    if len(bw_list) > 1:
        print_batch_header()

    for i, bw in enumerate(bw_list):
        if len(bw_list) > 1:
            print(f"[{i+1}/{len(bw_list)}] bw={bw} Mbps ...")

        result = run_single_test(bw, args.rtt, args.duration,
                                 args.pacing_burst, args.mss, args.frame_overhead,
                                 args.no_cleanup)
        all_results.append(result)

        if len(bw_list) > 1:
            print_result(result)
        else:
            if result.get("success"):
                print(f"\n{'='*60}")
                print(f"  Target:      {result['target_bw_mbps']} Mbps")
                print(f"  Payload TP:  {result['payload_mbps']:.2f} Mbps")
                print(f"  Wire TP:     {result['wire_mbps']:.2f} Mbps")
                print(f"  Wire Eff:    {result['wire_efficiency_pct']:.1f}%")
                print(f"  Retransmits: {result['retransmits']}")
                print(f"{'='*60}")
            else:
                print(f"FAIL: {result.get('error')}")

    if len(bw_list) > 1:
        print_batch_summary(all_results)


if __name__ == "__main__":
    main()
