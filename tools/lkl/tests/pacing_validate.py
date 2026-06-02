#!/usr/bin/env python3
"""
pacing_validate.py — UDP-based pacing shaping validation harness.

Creates a test topology with bidirectional tc police, runs a Poisson
UDP sender through a forward-only pacing gateway, and captures the
WAN-egress traffic with tcpdump for offline invariant analysis.

Topology:
  client_ns (udp_sender) ←→ LAN veth ←→ [gw forward-only+pacing]
      ←→ WAN veth (tc police bidirectional + netem) ←→ server_ns

Usage:
  sudo python3 pacing_validate.py --bw 100 --rtt 2 --duration 10 \
      --sender-rate 150 --out-dir /tmp/pacing_val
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
UDP_SENDER = Path(__file__).resolve().parent / "udp_sender"

CLIENT_NS = "pv_client"
SERVER_NS = "pv_server"
LAN_VETH = "pv-l0"
LAN_PEER = "pv-l0-peer"
WAN_VETH = "pv-w0"
WAN_PEER = "pv-w0-peer"
CLIENT_IP = "10.211.0.1"
SERVER_IP = "10.211.0.2"
IPREFIX = 24
UDP_PORT = 9999


def run(cmd, check=True, **kwargs):
    return subprocess.run(cmd, check=check, **kwargs)


def get_burst_kb(bw_mbps):
    """Return police burst in KB for a given bandwidth (Mbps)."""
    if bw_mbps <= 0.032:
        return 8
    elif bw_mbps <= 100:
        return 64
    else:
        return 512


def setup(bw_mbps, rtt_ms):
    """Create netns, veth pairs, tc police, and netem."""
    # Cleanup first
    for ns in [CLIENT_NS, SERVER_NS]:
        run(["ip", "netns", "del", ns], check=False)
    for link in [LAN_VETH, WAN_VETH]:
        run(["ip", "link", "del", link], check=False)
    time.sleep(0.2)

    run(["ip", "netns", "add", CLIENT_NS])
    run(["ip", "netns", "add", SERVER_NS])
    for ns in [CLIENT_NS, SERVER_NS]:
        run(["ip", "netns", "exec", ns, "ip", "link", "set", "lo", "up"])

    # LAN veth
    run(["ip", "link", "add", LAN_VETH, "type", "veth", "peer", "name", LAN_PEER])
    run(["ip", "link", "set", LAN_VETH, "up"])
    run(["ip", "link", "set", LAN_PEER, "netns", CLIENT_NS])
    run(["ip", "netns", "exec", CLIENT_NS, "ip", "addr", "add",
         f"{CLIENT_IP}/{IPREFIX}", "dev", LAN_PEER])
    run(["ip", "netns", "exec", CLIENT_NS, "ip", "link", "set", LAN_PEER, "up"])

    # WAN veth
    run(["ip", "link", "add", WAN_VETH, "type", "veth", "peer", "name", WAN_PEER])
    run(["ip", "link", "set", WAN_VETH, "up"])
    run(["ip", "link", "set", WAN_PEER, "netns", SERVER_NS])
    run(["ip", "netns", "exec", SERVER_NS, "ip", "addr", "add",
         f"{SERVER_IP}/{IPREFIX}", "dev", WAN_PEER])
    run(["ip", "netns", "exec", SERVER_NS, "ip", "link", "set", WAN_PEER, "up"])

    # Disable TSO/GSO/GRO on WAN veth
    for dev in [WAN_VETH, WAN_PEER]:
        run(["ethtool", "-K", dev, "tso", "off", "gso", "off", "gro", "off"],
            check=False)
    run(["ip", "netns", "exec", SERVER_NS, "ethtool", "-K", WAN_PEER,
         "tso", "off", "gso", "off", "gro", "off"], check=False)

    # --- Bidirectional tc ingress police ---
    burst_kb = get_burst_kb(bw_mbps)
    burst_bytes = burst_kb * 1024
    one_way_ms = rtt_ms / 2.0

    # WAN_VETH (host): police server->client direction
    run(["tc", "qdisc", "add", "dev", WAN_VETH, "handle", "ffff:", "ingress"])
    run(["tc", "filter", "add", "dev", WAN_VETH, "parent", "ffff:",
         "protocol", "ip", "prio", "1", "u32", "match", "u32", "0", "0",
         "police", "rate", f"{bw_mbps}mbit", "burst", f"{burst_bytes}b",
         "drop", "flowid", ":1"])

    # WAN_PEER (server_ns): police client->server direction
    run(["ip", "netns", "exec", SERVER_NS,
         "tc", "qdisc", "add", "dev", WAN_PEER, "handle", "ffff:", "ingress"])
    run(["ip", "netns", "exec", SERVER_NS,
         "tc", "filter", "add", "dev", WAN_PEER, "parent", "ffff:",
         "protocol", "ip", "prio", "1", "u32", "match", "u32", "0", "0",
         "police", "rate", f"{bw_mbps}mbit", "burst", f"{burst_bytes}b",
         "drop", "flowid", ":1"])

    # --- Egress netem: propagation delay ---
    if rtt_ms > 0:
        one_way = f"{one_way_ms}ms"
        run(["tc", "qdisc", "replace", "dev", WAN_VETH, "root",
             "netem", "delay", one_way])
        run(["ip", "netns", "exec", SERVER_NS,
             "tc", "qdisc", "replace", "dev", WAN_PEER, "root",
             "netem", "delay", one_way])


def cleanup():
    """Remove all test resources."""
    for ns in [CLIENT_NS, SERVER_NS]:
        subprocess.run(["ip", "netns", "del", ns], check=False)
    for link in [LAN_VETH, WAN_VETH]:
        subprocess.run(["ip", "link", "del", link], check=False)
    for dev in [WAN_VETH, WAN_PEER]:
        subprocess.run(["tc", "qdisc", "del", "dev", dev, "ingress"],
                       check=False)
        subprocess.run(["tc", "qdisc", "del", "dev", dev, "root"],
                       check=False)


def start_gateway(bw_mbps, rtt_ms, pacing_burst):
    """Start ipacc-ng in forward-only mode with pacing."""
    log_path = "/tmp/pacing_validate_gw.log"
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
                    return proc
        time.sleep(0.3)

    proc.kill()
    raise RuntimeError("Gateway did not become ready in time")


def main():
    parser = argparse.ArgumentParser(
        description="UDP pacing shaping validation harness")
    parser.add_argument("--bw", type=float, required=True,
                        help="WAN bandwidth (Mbps)")
    parser.add_argument("--rtt", type=int, default=2,
                        help="WAN RTT in ms (default: 2)")
    parser.add_argument("--duration", type=int, default=10,
                        help="Test duration in seconds (default: 10)")
    parser.add_argument("--sender-rate", type=float, default=None,
                        help="UDP sender avg rate in Mbps (default: bw * 1.5)")
    parser.add_argument("--pacing-burst", type=int, default=131072,
                        help="Pacing burst in bytes (default: 128KB)")
    parser.add_argument("--out-dir", type=str, default="/tmp/pacing_val",
                        help="Output directory (default: /tmp/pacing_val)")
    args = parser.parse_args()

    if os.geteuid() != 0:
        print("ERROR: must run as root", file=sys.stderr)
        sys.exit(1)

    if not IPACC_BIN.is_file():
        print(f"ERROR: {IPACC_BIN} not found — build first", file=sys.stderr)
        sys.exit(1)

    if not UDP_SENDER.is_file():
        print(f"ERROR: {UDP_SENDER} not found — build first", file=sys.stderr)
        sys.exit(1)

    sender_rate = args.sender_rate or args.bw * 1.5

    out_dir = Path(args.out_dir)
    out_dir.mkdir(parents=True, exist_ok=True)

    pcap_path = out_dir / "capture.pcap"
    params_path = out_dir / "params.json"

    # Save params
    params = {
        "bw_mbps": args.bw,
        "rtt_ms": args.rtt,
        "duration_s": args.duration,
        "sender_rate_mbps": sender_rate,
        "pacing_burst": args.pacing_burst,
    }
    with open(params_path, "w") as f:
        json.dump(params, f, indent=2)

    # --- Setup topology ---
    print(f"Setting up topology: bw={args.bw}Mbps rtt={args.rtt}ms ...")
    setup(args.bw, args.rtt)

    # --- Start gateway ---
    print("Starting gateway ...")
    gw_proc = start_gateway(args.bw, args.rtt, args.pacing_burst)
    print(f"  Gateway ready (PID={gw_proc.pid})")

    # --- Start tcpdump ---
    print(f"Starting tcpdump on {WAN_VETH} ...")
    tcpdump_proc = subprocess.Popen(
        ["tcpdump", "-i", WAN_VETH, "-w", str(pcap_path),
         "--time-stamp-precision", "nano", "-U"],
        stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    time.sleep(0.5)

    # --- Run UDP sender ---
    print(f"Running UDP sender: rate={sender_rate:.1f}Mbps "
          f"duration={args.duration}s ...")
    sender_cmd = [
        str(UDP_SENDER),
        "--dst-ip", SERVER_IP,
        "--dst-port", str(UDP_PORT),
        "--rate-mbps", str(sender_rate),
        "--duration", str(args.duration),
    ]
    sender_result = subprocess.run(
        ["ip", "netns", "exec", CLIENT_NS] + sender_cmd,
        timeout=args.duration + 30)

    # --- Stop tcpdump ---
    print("Stopping tcpdump ...")
    tcpdump_proc.terminate()
    try:
        tcpdump_proc.wait(timeout=5)
    except subprocess.TimeoutExpired:
        tcpdump_proc.kill()
        tcpdump_proc.wait()

    # --- Stop gateway ---
    print("Stopping gateway ...")
    gw_proc.terminate()
    try:
        gw_proc.wait(timeout=10)
    except subprocess.TimeoutExpired:
        gw_proc.kill()
        gw_proc.wait()

    # --- Cleanup ---
    cleanup()

    # --- Report ---
    pcap_size = pcap_path.stat().st_size if pcap_path.exists() else 0
    print(f"\nDone.")
    print(f"  Pcap:  {pcap_path} ({pcap_size} bytes)")
    print(f"  Params: {params_path}")
    print(f"\nAnalyze with:")
    print(f"  python3 tools/lkl/tests/analyze_pacing.py {pcap_path} "
          f"--bw {args.bw} --burst {args.pacing_burst}")


if __name__ == "__main__":
    main()
