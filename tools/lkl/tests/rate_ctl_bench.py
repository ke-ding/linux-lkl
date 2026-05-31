#!/usr/bin/env python3
"""
rate_ctl_bench.py — standalone rate_ctl performance benchmark.

Architecture:
  client_ns (iperf3 -c)
     ↕ veth
  gw (--forward-only --enable-rate-ctl)   ← single ipacc-ng instance
     ↕ veth + tc netem
  server_ns (iperf3 -s)

Uses tc-netem on the WAN veth peer to simulate delay/loss/jitter.
No second gateway, no socketpair relay, no TCP proxy overhead.

Usage:
  sudo python3 rate_ctl_bench.py --bw 100 --rtt 50
  sudo python3 rate_ctl_bench.py --bw 100 --rtt 300 --loss 1 --duration 30
  sudo python3 rate_ctl_bench.py --bw 50 --rtt 500 --pacing-burst 100000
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


def run(cmd, check=True, **kwargs):
    return subprocess.run(cmd, check=check, **kwargs)


def setup():
    """Create namespaces, veth pairs, and assign IPs."""
    # Cleanup any stale state
    for ns in [CLIENT_NS, SERVER_NS]:
        run(["ip", "netns", "del", ns], check=False)
    for link in [LAN_VETH, WAN_VETH]:
        run(["ip", "link", "del", link], check=False)

    run(["ip", "netns", "add", CLIENT_NS])
    run(["ip", "netns", "add", SERVER_NS])
    for ns in [CLIENT_NS, SERVER_NS]:
        run(["ip", "netns", "exec", ns, "ip", "link", "set", "lo", "up"])

    # LAN veth pair: gw LAN side in root ns, peer in client ns
    run(["ip", "link", "add", LAN_VETH, "type", "veth", "peer", "name", LAN_PEER])
    run(["ip", "link", "set", LAN_VETH, "up"])
    run(["ip", "link", "set", LAN_PEER, "netns", CLIENT_NS])
    run(["ip", "netns", "exec", CLIENT_NS, "ip", "addr", "add",
         f"{CLIENT_IP}/{IPREFIX}", "dev", LAN_PEER])
    run(["ip", "netns", "exec", CLIENT_NS, "ip", "link", "set", LAN_PEER, "up"])

    # WAN veth pair: gw WAN side in root ns, peer in server ns
    run(["ip", "link", "add", WAN_VETH, "type", "veth", "peer", "name", WAN_PEER])
    run(["ip", "link", "set", WAN_VETH, "up"])
    run(["ip", "link", "set", WAN_PEER, "netns", SERVER_NS])
    run(["ip", "netns", "exec", SERVER_NS, "ip", "addr", "add",
         f"{SERVER_IP}/{IPREFIX}", "dev", WAN_PEER])
    run(["ip", "netns", "exec", SERVER_NS, "ip", "link", "set", WAN_PEER, "up"])

    # Disable TSO/GSO/GRO on veth peers for accurate rate control
    for ns, peer in [(CLIENT_NS, LAN_PEER), (SERVER_NS, WAN_PEER)]:
        run(["ip", "netns", "exec", ns, "ethtool", "-K", peer,
             "tx", "off"], check=False)


def setup_wan_sim(args):
    """Apply tc-netem on both veth peers to simulate WAN delay/loss/jitter.
    Also apply htb on the root-ns WAN veth to shape bandwidth.

    Per the project spec, one-way delay = rtt_ms / 2.
    """
    bw_mbps = args.bw

    # Bandwidth shaping is handled by rate_ctl itself.
    burst_kb = int(bw_mbps * 125)
    if burst_kb < 10:
        burst_kb = 10

    if args.rtt > 0:
        one_way = f"{args.rtt / 2}ms"
        # Delay/loss/jitter on server-side peer (egress from server)
        netem_cmd = ["ip", "netns", "exec", SERVER_NS,
                     "tc", "qdisc", "replace", "dev", WAN_PEER, "root",
                     "netem", "delay", one_way]
        if args.loss > 0:
            netem_cmd += ["loss", f"{args.loss}%"]
        if args.jitter > 0:
            netem_cmd += [f"{args.jitter}ms"]
        run(netem_cmd)

        # Also add delay on client-side peer for symmetric RTT
        run(["ip", "netns", "exec", CLIENT_NS,
             "tc", "qdisc", "replace", "dev", LAN_PEER, "root",
             "netem", "delay", one_way])


def start_gateway(args):
    """Start ipacc-ng in forward-only mode with rate_ctl enabled."""
    log_path = "/tmp/rate_ctl_bench_gw.log"
    cmd = [
        str(IPACC_BIN),
        "--lan", LAN_VETH,
        "--wan", WAN_VETH,
        "--io-mode", "rawsock",
        "--log-level", "info",
        "--log-file", log_path,
        "--wan-bandwidth", str(args.bw),
        "--wan-rtt", str(max(args.rtt, 1)),
        "--enable-rate-ctl",
        "--pacing-burst", str(args.pacing_burst),
        "--forward-only",
    ]
    print(f"[GW] {' '.join(cmd)}")
    proc = subprocess.Popen(cmd, stdout=subprocess.DEVNULL,
                            stderr=subprocess.DEVNULL)

    # Wait for gateway to be ready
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
                    print("[GW] ready")
                    return proc, log_path
        time.sleep(0.3)

    proc.kill()
    raise RuntimeError("Gateway did not become ready in time")


def run_benchmark(args):
    """Run iperf3 and report throughput."""
    # Start iperf3 server in daemon mode
    log_file = "/tmp/iperf3-bench-server.log"
    subprocess.run(
        ["ip", "netns", "exec", SERVER_NS,
         "iperf3", "-s", "-p", "5201", "--daemon", "--logfile", log_file],
        check=True, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL
    )
    time.sleep(0.5)

    print(f"[iperf3] testing {args.duration}s...")
    result = subprocess.run(
        ["ip", "netns", "exec", CLIENT_NS,
         "iperf3", "-c", SERVER_IP, "-p", "5201",
         "-t", str(args.duration), "-J"],
        capture_output=True, text=True, timeout=args.duration + 15
    )

    try:
        data = json.loads(result.stdout)
        bps = data.get("end", {}).get("sum_received", {}).get("bits_per_second", 0)
        mbps = bps / 1e6
        retrans = data.get("end", {}).get("sum_sent", {}).get("retransmits", 0)
        sent_bytes = data.get("end", {}).get("sum_sent", {}).get("bytes", 0)
    except (json.JSONDecodeError, KeyError) as e:
        print(f"[iperf3] parse error: {e}")
        print(f"[iperf3] stdout (first 500 chars): {result.stdout[:500]}")
        return None

    return {
        "target_bw_mbps": args.bw,
        "rtt_ms": args.rtt,
        "loss_pct": args.loss,
        "mbps": mbps,
        "efficiency_pct": mbps / args.bw * 100,
        "retransmits": retrans,
        "sent_bytes": sent_bytes,
        "duration_s": args.duration,
        "pacing_burst": args.pacing_burst,
    }


def cleanup(gw_proc=None):
    """Kill gateway and clean up all test state."""
    if gw_proc:
        gw_proc.terminate()
        try:
            gw_proc.wait(timeout=10)
        except subprocess.TimeoutExpired:
            gw_proc.kill()
            gw_proc.wait()

    # Kill iperf3 daemons
    subprocess.run(["ip", "netns", "exec", SERVER_NS,
                    "pkill", "-f", "iperf3.*-s"], check=False)

    # Remove tc qdiscs
    for dev in [WAN_VETH, LAN_VETH]:
        subprocess.run(["tc", "qdisc", "del", "dev", dev, "root"],
                       check=False)
    for ns, dev in [(CLIENT_NS, LAN_PEER), (SERVER_NS, WAN_PEER)]:
        subprocess.run(["ip", "netns", "exec", ns,
                        "tc", "qdisc", "del", "dev", dev, "root"],
                       check=False)

    # Remove namespaces (this also removes veth peers inside them)
    for ns in [CLIENT_NS, SERVER_NS]:
        subprocess.run(["ip", "netns", "del", ns], check=False)

    # Remove root-ns veth ends
    for link in [LAN_VETH, WAN_VETH]:
        subprocess.run(["ip", "link", "del", link], check=False)

    # Remove temp logs
    for f in ["/tmp/rate_ctl_bench_gw.log", "/tmp/iperf3-bench-server.log"]:
        try:
            os.remove(f)
        except OSError:
            pass

    print("[cleanup] done")


def main():
    parser = argparse.ArgumentParser(
        description="rate_ctl standalone benchmark")
    parser.add_argument("--bw", type=int, default=100,
                        help="WAN bandwidth in Mbps (default: 100)")
    parser.add_argument("--rtt", type=int, default=50,
                        help="WAN RTT in ms (default: 50)")
    parser.add_argument("--loss", type=float, default=0,
                        help="Packet loss %% (default: 0)")
    parser.add_argument("--jitter", type=int, default=0,
                        help="Jitter in ms (default: 0)")
    parser.add_argument("--duration", type=int, default=10,
                        help="iperf3 test duration in seconds (default: 10)")
    parser.add_argument("--pacing-burst", type=int, default=50000,
                        help="rate_ctl pacing burst in bytes (default: 50000)")
    parser.add_argument("--burst-factor", type=int, default=2,
                        help="Token bucket burst factor (default: 2)")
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

    gw_proc = None
    try:
        setup()
        setup_wan_sim(args)
        gw_proc, _ = start_gateway(args)
        result = run_benchmark(args)

        if result:
            if args.json:
                print(json.dumps(result, indent=2))
            else:
                print(f"\n{'='*60}")
                print(f"  Target: {result['target_bw_mbps']} Mbps  "
                      f"RTT: {result['rtt_ms']} ms  Loss: {result['loss_pct']}%")
                print(f"  Actual: {result['mbps']:.1f} Mbps  "
                      f"Efficiency: {result['efficiency_pct']:.1f}%")
                print(f"  Retransmits: {result['retransmits']}  "
                      f"Sent: {result['sent_bytes']/1e6:.1f} MB")
                print(f"{'='*60}")

    except Exception as e:
        print(f"ERROR: {e}", file=sys.stderr)
        # Print gateway log if available
        log_path = "/tmp/rate_ctl_bench_gw.log"
        if os.path.exists(log_path):
            with open(log_path) as f:
                print(f.read()[-2000:], file=sys.stderr)
    finally:
        if not args.no_cleanup:
            cleanup(gw_proc)
        elif gw_proc:
            print(f"[gw] still running (PID {gw_proc.pid})")
            gw_proc.terminate()
            gw_proc.wait()


if __name__ == "__main__":
    main()
