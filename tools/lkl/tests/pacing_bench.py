#!/usr/bin/env python3
"""
pacing_bench.py — standalone pacing shaping effectiveness benchmark.

Architecture:
  client_ns (iperf3 -c)
     ↕ LAN veth (no tc)
  gw (--forward-only, pacing on)              ← single ipacc-ng instance
     ↕ WAN veth (bidirectional tc police + netem delay)
  server_ns (iperf3 -s)

Pacing shapes traffic; tc ingress police on both WAN veth ends provides
the bandwidth constraint and ACK-path throttling.  The benchmark compares
paced throughput against a pure-tc-police baseline (chan_bench.py) —
pacing should not reduce throughput.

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


def get_burst_kb(bw_mbps):
	"""Return police burst in KB for a given bandwidth (Mbps)."""
	if bw_mbps <= 0.032:       # 9.6kbps, 32kbps
		return 8
	elif bw_mbps <= 100:       # 64kbps ~ 100mbps
		return 64
	else:                      # 155mbps, 622mbps
		return 512


BASELINE_DIR = REPO_ROOT / "tools" / "lkl" / "tests" / "baselines"


def load_baseline(bw_mbps):
	"""Load baseline JSON for a given bandwidth.  Returns None if missing."""
	# Round to match filename convention: baseline_100mbps.json, baseline_0.0096mbps.json
	bw_str = f"{bw_mbps:.4f}".rstrip('0').rstrip('.')
	path = BASELINE_DIR / f"baseline_{bw_str}mbps.json"
	if not path.exists():
		return None
	try:
		with open(path) as f:
			return json.load(f)
	except (json.JSONDecodeError, OSError):
		return None


def setup_wan(rtt_ms, bw_mbps):
    """Apply bidirectional tc police + netem delay on WAN veth pair.

    WAN veth: rtb-w0 (host) <-> rtb-w0-peer (server_ns)
    - rtb-w0:       ingress police constrains server->client (ACK) direction
    - rtb-w0-peer:  ingress police constrains client->server (data) direction
    - Both ends:    egress netem for propagation delay (one_way = rtt/2)
    """
    burst_kb = get_burst_kb(bw_mbps)
    burst_bytes = burst_kb * 1024
    one_way_ms = rtt_ms / 2.0

    # --- Disable TSO/GSO/GRO on WAN veth to prevent segment offload ---
    for dev in [WAN_VETH, WAN_PEER]:
        run(["ethtool", "-K", dev, "tso", "off", "gso", "off", "gro", "off"],
            check=False)
    run(["ip", "netns", "exec", SERVER_NS, "ethtool", "-K", WAN_PEER,
         "tso", "off", "gso", "off", "gro", "off"], check=False)

    # --- Ingress police: rtb-w0 (host side, constrains server->client) ---
    run(["tc", "qdisc", "add", "dev", WAN_VETH, "handle", "ffff:", "ingress"])
    run(["tc", "filter", "add", "dev", WAN_VETH, "parent", "ffff:",
         "protocol", "ip", "prio", "1", "u32", "match", "u32", "0", "0",
         "police", "rate", f"{bw_mbps}mbit", "burst", f"{burst_bytes}b",
         "drop", "flowid", ":1"])

    # --- Ingress police: rtb-w0-peer (server_ns, constrains client->server) ---
    run(["ip", "netns", "exec", SERVER_NS,
         "tc", "qdisc", "add", "dev", WAN_PEER, "handle", "ffff:", "ingress"])
    run(["ip", "netns", "exec", SERVER_NS,
         "tc", "filter", "add", "dev", WAN_PEER, "parent", "ffff:",
         "protocol", "ip", "prio", "1", "u32", "match", "u32", "0", "0",
         "police", "rate", f"{bw_mbps}mbit", "burst", f"{burst_bytes}b",
         "drop", "flowid", ":1"])

    # --- Egress netem: propagation delay (one_way = rtt/2) each side ---
    if rtt_ms > 0:
        one_way = f"{one_way_ms}ms"
        run(["tc", "qdisc", "replace", "dev", WAN_VETH, "root",
             "netem", "delay", one_way])
        run(["ip", "netns", "exec", SERVER_NS,
             "tc", "qdisc", "replace", "dev", WAN_PEER, "root",
             "netem", "delay", one_way])


def teardown_wan():
    """Remove tc qdiscs (ingress + egress) from WAN veth pair."""
    for dev in [WAN_VETH, WAN_PEER]:
        # ingress
        run(["tc", "qdisc", "del", "dev", dev, "ingress"], check=False)
        # egress (netem)
        run(["tc", "qdisc", "del", "dev", dev, "root"], check=False)
    run(["ip", "netns", "exec", SERVER_NS,
         "tc", "qdisc", "del", "dev", WAN_PEER, "ingress"], check=False)
    run(["ip", "netns", "exec", SERVER_NS,
         "tc", "qdisc", "del", "dev", WAN_PEER, "root"], check=False)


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

    teardown_wan()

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

    # Sub-Mbps links need generous timeout: TCP handshake at 9.6kbps takes ~5s
    bw_timeout = duration + (120 if bw_mbps < 1 else 30)
    result = subprocess.run(
        ["ip", "netns", "exec", CLIENT_NS,
         "iperf3", "-c", SERVER_IP, "-p", "5201",
         "-t", str(duration), "-J"],
        capture_output=True, text=True, timeout=bw_timeout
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
    setup_wan(rtt_ms, bw_mbps)

    gw_proc = None
    try:
        gw_proc, _ = start_gateway(bw_mbps, rtt_ms, pacing_burst)
        result = run_benchmark(bw_mbps, rtt_ms, duration, pacing_burst,
                               mss, frame_overhead)
    finally:
        cleanup(gw_proc, no_cleanup)

    # Attach baseline comparison
    baseline = load_baseline(bw_mbps)
    if baseline and result.get("success") and baseline.get("avg_mbps", 0) > 0:
        result["baseline_mbps"] = baseline["avg_mbps"]
        result["pacing_efficiency_pct"] = round(
            result["payload_mbps"] / baseline["avg_mbps"] * 100, 2)
    else:
        result["baseline_mbps"] = None
        result["pacing_efficiency_pct"] = None

    return result


# ---------------------------------------------------------------------------
# Output formatting
# ---------------------------------------------------------------------------

def print_result(result):
    """Pretty-print a single result."""
    if not result.get("success"):
        print(f"  FAIL: {result.get('error', 'unknown')}")
        return

    pacing_eff = result.get("pacing_efficiency_pct")
    baseline = result.get("baseline_mbps")

    if pacing_eff is not None and pacing_eff >= 95:
        tag = "OK"
    elif pacing_eff is not None and pacing_eff >= 90:
        tag = "OK*"
    elif pacing_eff is not None and pacing_eff >= 80:
        tag = "LOW"
    else:
        tag = "FAIL"

    line = (f"  target={result['target_bw_mbps']:>8} Mbps  "
            f"payload={result['payload_mbps']:>8.2f} Mbps  "
            f"retr={result['retransmits']:>5}")
    if baseline is not None:
        line += f"  baseline={baseline:>8.2f} Mbps  pacing_eff={pacing_eff:>6.1f}%"
    else:
        line += "  (no baseline)"
    line += f"  [{tag}]"
    print(line)


def print_batch_header():
    print(f"{'Target(Mbps)':>12} {'Payload':>10} {'Wire':>10} "
          f"{'Base(Mbps)':>10} {'PacEff%':>8} {'Retr':>6}  Status")
    print("-" * 75)


def print_batch_summary(results):
    """Print summary statistics for batch run."""
    ok = [r for r in results if r.get("success")]

    if not ok:
        print("\nAll tests failed.")
        return

    effs = [r["pacing_efficiency_pct"] for r in ok
            if r.get("pacing_efficiency_pct") is not None]
    if not effs:
        print("\nNo baselines available for comparison.")
        return

    avg_eff = sum(effs) / len(effs)
    min_eff = min(effs)
    max_eff = max(effs)
    n_ok = sum(1 for e in effs if e >= 95)
    n_okstar = sum(1 for e in effs if 90 <= e < 95)
    n_low = sum(1 for e in effs if 80 <= e < 90)
    n_fail = sum(1 for e in effs if e < 80)

    print(f"\n{'='*75}")
    print(f"  Tests: {len(results)} run, {len(ok)} successful, {len(effs)} with baseline")
    print(f"  Pacing efficiency (vs baseline): avg={avg_eff:.1f}%  min={min_eff:.1f}%  max={max_eff:.1f}%")
    print(f"  >=95%: {n_ok}   90-95%: {n_okstar}   80-90%: {n_low}   <80%: {n_fail}")
    print(f"{'='*75}")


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
          f"MSS={args.mss}, duration={args.duration}s")
    print(f"Topology: client_ns ←→ [gw forward-only+pacing] ←→ server_ns")
    print(f"WAN: bidirectional tc ingress police + netem delay\n")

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
                baseline_str = (f"{result['baseline_mbps']:.2f} Mbps"
                                if result.get("baseline_mbps") else "N/A")
                pacing_eff_str = (f"{result['pacing_efficiency_pct']:.1f}%"
                                  if result.get("pacing_efficiency_pct") else "N/A")
                print(f"\n{'='*60}")
                print(f"  Target:       {result['target_bw_mbps']} Mbps")
                print(f"  Payload TP:   {result['payload_mbps']:.2f} Mbps")
                print(f"  Baseline TP:  {baseline_str}")
                print(f"  Pacing Eff:   {pacing_eff_str}")
                print(f"  Retransmits:  {result['retransmits']}")
                print(f"{'='*60}")
            else:
                print(f"FAIL: {result.get('error')}")

    if len(bw_list) > 1:
        print_batch_summary(all_results)


if __name__ == "__main__":
    main()
