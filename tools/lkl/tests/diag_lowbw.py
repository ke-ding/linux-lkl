#!/usr/bin/env python3
"""Diagnose why ultra-low-bandwidth tests (9.6kbps) fail with 'no data in server log'.

Usage:
  sudo python3 tools/lkl/tests/diag_lowbw.py
"""

import os, sys, time, subprocess, re, threading
from pathlib import Path

SCRIPT_DIR = Path(__file__).resolve().parent
sys.path.insert(0, str(SCRIPT_DIR))

from perf_test import (
    cleanup_previous, setup_network, Gateway,
    iperf3_server_start, iperf3_client_run, iperf3_get_throughput,
    run, info, warn, err, step, perf, header,
)

IPACC_BIN = SCRIPT_DIR.parent / "ipacc-ng" / "ipacc-ng"


def diagnose_low_bw(bw_mbps, rtt_ms, loss_pct, duration_s):
    """Run a single test case with extensive diagnostics."""

    header(f"Diagnosing: BW={bw_mbps}Mbps ({bw_mbps*1000:.1f}kbps) "
           f"RTT={rtt_ms}ms loss={loss_pct}%")

    cleanup_previous()

    # Setup network
    (client_ns, server_ns, client_lan, server_lan,
     client_peer, server_peer, client_ip, server_ip,
     wan_gw1, wan_gw2) = setup_network(bw_mbps, rtt_ms, loss_pct)

    # Verify TC configuration
    step("Verifying TC configuration...")
    for iface in (wan_gw1, wan_gw2):
        r = run(["tc", "qdisc", "show", "dev", iface], capture=True)
        print(f"  {iface} qdisc: {r.stdout.strip()}")
        r = run(["tc", "filter", "show", "dev", iface, "ingress"], capture=True)
        # Extract police rate from output
        for line in r.stdout.splitlines():
            if 'police' in line or 'rate' in line:
                print(f"  {iface}: {line.strip()}")

    # Verify basic connectivity (without gateways)
    step("Verifying connectivity (no gateways running)...")
    r = run(["ip", "netns", "exec", client_ns, "ping", "-c", "3", "-W", "2", server_ip],
            capture=True, timeout=10)
    if r.returncode == 0:
        info("Direct ping OK (veth pairs up, routing works)")
    else:
        warn(f"Direct ping failed: {r.stderr.strip()[:200]}")
        # Diagnostic: check routes
        r = run(["ip", "netns", "exec", client_ns, "ip", "route"], capture=True)
        print(f"  Client routes: {r.stdout.strip()}")
        r = run(["ip", "netns", "exec", server_ns, "ip", "route"], capture=True)
        print(f"  Server routes: {r.stdout.strip()}")

    tmpdir = Path(f"/tmp/diag_lowbw_{os.getpid()}")
    tmpdir.mkdir(parents=True, exist_ok=True)

    # Start gateways
    step("Starting gateways...")
    gw1_log = tmpdir / "gw1.log"
    gw2_log = tmpdir / "gw2.log"
    gw1 = Gateway("gw1", str(gw1_log))
    gw2 = Gateway("gw2", str(gw2_log))

    start_results = {}

    def _start_gw1():
        start_results["gw1"] = gw1.start(
            client_lan, wan_gw1, bw_mbps, rtt_ms,
            2, None, keepalive_timeout=duration_s*1000+30000)

    def _start_gw2():
        start_results["gw2"] = gw2.start(
            server_lan, wan_gw2, bw_mbps, rtt_ms,
            2, None, keepalive_timeout=duration_s*1000+30000)

    t1 = threading.Thread(target=_start_gw1, name="gw1-start")
    t2 = threading.Thread(target=_start_gw2, name="gw2-start")
    t1.start(); t2.start()
    t1.join(); t2.join()

    if not start_results.get("gw1") or not start_results.get("gw2"):
        err("Gateway startup failed!")
        print(f"gw1 log:\n{gw1.read_log()[-2000:]}")
        print(f"gw2 log:\n{gw2.read_log()[-2000:]}")
        gw1.stop(); gw2.stop()
        cleanup_previous()
        return

    # Test connectivity through gateways
    step("Testing connectivity through gateways...")
    r = run(["ip", "netns", "exec", client_ns, "ping", "-c", "5", "-W", "5", server_ip],
            capture=True, timeout=30)
    ping_ok = r.returncode == 0
    print(f"  Ping through gateways: {'OK' if ping_ok else 'FAILED'}")
    for line in r.stdout.strip().splitlines()[-5:]:
        print(f"    {line}")

    # Start iperf3 server
    port = 5201
    server_log = f"/tmp/iperf3-diag-{port}.log"
    try: os.remove(server_log)
    except OSError: pass
    iperf3_server_start(server_ns, port)
    time.sleep(0.5)

    # Run iperf3 client
    step(f"Running iperf3 client ({duration_s}s)...")
    cmd = ["ip", "netns", "exec", client_ns, "iperf3", "-c", server_ip,
           "-p", str(port), "-t", str(duration_s), "-J", "-P", "1"]
    info(f"Cmd: {' '.join(cmd)}")
    t0 = time.monotonic()
    proc = subprocess.Popen(cmd, stdout=subprocess.PIPE, stderr=subprocess.PIPE)
    try:
        stdout, stderr = proc.communicate(timeout=duration_s + 60)
        elapsed = time.monotonic() - t0
        info(f"iperf3 exited in {elapsed:.1f}s (rc={proc.returncode})")
    except subprocess.TimeoutExpired:
        proc.kill()
        stdout, stderr = proc.communicate()
        warn(f"iperf3 timed out after {duration_s + 60}s")

    # Parse server log
    step("Server log content:")
    try:
        with open(server_log, "r") as f:
            server_text = f.read()
        if server_text.strip():
            print(f"  ({len(server_text)} bytes)")
            for line in server_text.splitlines():
                print(f"  |{line}")
        else:
            err("SERVER LOG IS EMPTY!")
    except OSError:
        err(f"Cannot read server log: {server_log}")

    # Show gateway log diagnostics
    step("Gateway log snippets:")
    for name, g in [("gw1", gw1), ("gw2", gw2)]:
        text = g.read_log()
        err_lines = [l for l in text.splitlines()
                     if any(w in l.lower() for w in ('error', 'warn', 'fail', 'drop'))]
        print(f"  {name}: {len(err_lines)} suspicious lines")
        for l in err_lines[:10]:
            print(f"    {l[:200]}")

    # TC police stats
    step("TC police drop counters:")
    for iface in (wan_gw1, wan_gw2):
        r = run(["tc", "-s", "filter", "show", "dev", iface, "ingress"], capture=True)
        for line in r.stdout.splitlines():
            if 'Sent' in line:
                print(f"  {iface}: {line.strip()}")

    gw1.stop(); gw2.stop()
    cleanup_previous()


if __name__ == "__main__":
    if os.geteuid() != 0:
        print("Must run as root!", file=sys.stderr)
        sys.exit(1)
    diagnose_low_bw(bw_mbps=0.0096, rtt_ms=10, loss_pct=0.0, duration_s=30)
