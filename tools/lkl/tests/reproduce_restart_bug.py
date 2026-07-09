#!/usr/bin/env python3
"""
Reproduce the bug: client/server repeatedly exit/restart while gateways stay up.

Creates a pair of ipacc-ng gateways once (using config files), then runs many
cycles of iperf3 client/server restart.

Usage:
  sudo python3 reproduce_restart_bug.py --bw 100 --rtt 100 --cycles 20 --duration 3
"""
import os, sys, re, time, argparse, subprocess, threading, tempfile
from pathlib import Path

SCRIPT_DIR = Path(__file__).resolve().parent
IPACC_BIN = SCRIPT_DIR.parent / "ipacc-ng" / "ipacc-ng"
WAN_SIM = SCRIPT_DIR / "fixtures" / "wan_sim.sh"

RED = '\033[0;31m'; GREEN = '\033[0;32m'; YELLOW = '\033[1;33m'
BLUE = '\033[0;34m'; NC = '\033[0m'

def _print(colour, label, msg):
    print(f"{colour}[{label}]{NC} {msg}")
info = lambda m: _print(GREEN, "INFO", m)
warn = lambda m: _print(YELLOW, "WARN", m)
err = lambda m: _print(RED, "ERROR", m)
step = lambda m: _print(BLUE, "STEP", m)
header = lambda m: print(f"\n{'='*60}\n  {m}\n{'='*60}\n")

def run(cmd, capture=False, timeout=None, **kwargs):
    kw = {}
    if capture:
        kw['stdout'] = subprocess.PIPE
        kw['stderr'] = subprocess.PIPE
    if timeout: kw['timeout'] = timeout
    kw['text'] = True
    kw.update(kwargs)
    return subprocess.run(cmd, **kw)


def cleanup_previous():
    ns_list = ["perf_client_ns", "perf_server_ns"]
    veth_list = ["perf-v0", "perf-v1", "perf-v0-peer", "perf-v1-peer",
                 "perf-wan0", "perf-wan1"]
    for sig in ["TERM", "KILL"]:
        run(["pkill", f"-{sig}", "ipacc-ng"], capture=True)
        run(["pkill", f"-{sig}", "-f", "iperf3"], capture=True)
    time.sleep(0.5)
    for ns in ns_list:
        run(["ip", "netns", "del", ns], capture=True)
    for dev in veth_list:
        run(["ip", "link", "del", dev], capture=True)


def setup_network(bw_mbps, rtt_ms, loss_pct=0.0, jitter_ms=0):
    client_ns = "perf_client_ns"; server_ns = "perf_server_ns"
    client_lan = "perf-v0"; server_lan = "perf-v1"
    client_peer = "perf-v0-peer"; server_peer = "perf-v1-peer"
    wan_gw1 = "perf-wan0"; wan_gw2 = "perf-wan1"
    client_ip = "10.210.0.1"; server_ip = "10.210.0.2"

    run(["ip", "netns", "add", client_ns], capture=True)
    run(["ip", "netns", "add", server_ns], capture=True)
    run(["ip", "netns", "exec", client_ns, "ip", "link", "set", "lo", "up"], capture=True)
    run(["ip", "netns", "exec", server_ns, "ip", "link", "set", "lo", "up"], capture=True)

    run(["ip", "link", "add", client_lan, "type", "veth", "peer", "name", client_peer], capture=True)
    run(["ip", "link", "add", server_lan, "type", "veth", "peer", "name", server_peer], capture=True)
    run(["ip", "link", "set", client_lan, "up"], capture=True)
    run(["ip", "link", "set", server_lan, "up"], capture=True)
    run(["ethtool", "-K", client_peer, "tx", "off"], capture=True)
    run(["ethtool", "-K", server_peer, "tx", "off"], capture=True)
    run(["ip", "link", "set", client_peer, "netns", client_ns], capture=True)
    run(["ip", "link", "set", server_peer, "netns", server_ns], capture=True)
    run(["ip", "netns", "exec", client_ns, "ip", "addr", "add", f"{client_ip}/24", "dev", client_peer], capture=True)
    run(["ip", "netns", "exec", client_ns, "ip", "link", "set", client_peer, "up"], capture=True)
    run(["ip", "netns", "exec", server_ns, "ip", "addr", "add", f"{server_ip}/24", "dev", server_peer], capture=True)
    run(["ip", "netns", "exec", server_ns, "ip", "link", "set", server_peer, "up"], capture=True)

    run(["ip", "link", "add", wan_gw1, "type", "veth", "peer", "name", wan_gw2], capture=True)
    run(["ip", "link", "set", wan_gw1, "up"], capture=True)
    run(["ip", "link", "set", wan_gw2, "up"], capture=True)
    run(["ethtool", "-K", wan_gw1, "tx", "off"], capture=True)
    run(["ethtool", "-K", wan_gw2, "tx", "off"], capture=True)

    step(f"WAN simulation: bw={bw_mbps}Mbps RTT={rtt_ms}ms loss={loss_pct}% jitter={jitter_ms}ms")
    for iface in (wan_gw1, wan_gw2):
        run([str(WAN_SIM), "setup", iface, str(bw_mbps), str(rtt_ms),
             str(loss_pct), str(jitter_ms)], capture=True)

    return (client_ns, server_ns, client_lan, server_lan, client_ip, server_ip, wan_gw1, wan_gw2)


def teardown_wan():
    for iface in ("perf-wan0", "perf-wan1"):
        run([str(WAN_SIM), "teardown", iface], capture=True)


def write_config(path, lan, wan, wan_bw, wan_rtt, log_file, max_sessions):
    with open(path, 'w') as f:
        f.write(f"lan = {lan}\n")
        f.write(f"wan = {wan}\n")
        f.write(f"io_mode = rawsock\n")
        f.write(f"wan_bandwidth = {wan_bw}\n")
        f.write(f"wan_rtt = {wan_rtt}\n")
        f.write(f"log_level = info\n")
        f.write(f"log_file = {log_file}\n")
        f.write(f"max_tcp_connections = {max_sessions}\n")


class Gateway:
    def __init__(self, config_path):
        self.config_path = config_path
        self.process = None

    def start(self):
        self.process = subprocess.Popen(
            [str(IPACC_BIN), "-f", self.config_path],
            stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        return self._wait_ready()

    def _wait_ready(self, timeout=60):
        deadline = time.monotonic() + timeout
        # wait for log file to show "initialized successfully"
        # find log_file from config
        log_file = None
        with open(self.config_path) as f:
            for line in f:
                if line.startswith("log_file"):
                    log_file = line.split("=")[1].strip()
        if not log_file:
            return True  # can't check, assume OK
        while time.monotonic() < deadline:
            if self.process.poll() is not None:
                err(f"Gateway (cfg={self.config_path}) exited early")
                return False
            try:
                if "initialized successfully" in Path(log_file).read_text():
                    info(f"Gateway ready (PID={self.process.pid})")
                    return True
            except OSError:
                pass
            time.sleep(0.2)
        err(f"Gateway init timeout")
        return False

    def stop(self):
        if self.process:
            try: self.process.terminate()
            except (ProcessLookupError, OSError): pass
            try: self.process.wait(timeout=3)
            except subprocess.TimeoutExpired: self.process.kill(); self.process.wait()


def iperf3_server_start(netns, port=5201):
    run(["ip", "netns", "exec", netns, "iperf3", "-s", "-p", str(port),
         "--daemon", "--logfile", f"/tmp/iperf3-rb-{port}.log"],
        capture=True, timeout=3)


def kill_iperf3_all():
    for sig in ["TERM", "KILL"]:
        run(["pkill", f"-{sig}", "-f", "iperf3"], capture=True)


def iperf3_client_run(server_ip, netns, port=5201, duration=3, timeout=30):
    server_log = f"/tmp/iperf3-rb-{port}.log"
    try: os.truncate(server_log, 0)
    except OSError: pass

    cmd = ["ip", "netns", "exec", netns, "iperf3", "-c", server_ip,
           "-p", str(port), "-t", str(duration), "-J"]
    proc = subprocess.Popen(cmd, stdout=subprocess.DEVNULL,
                           stderr=subprocess.DEVNULL)
    try:
        proc.wait(timeout=timeout)
    except subprocess.TimeoutExpired:
        proc.kill(); proc.wait()

    try:
        with open(server_log) as f:
            lines = f.readlines()
    except OSError:
        return False, {"error": "cannot read server log"}
    total_bytes = 0; total_seconds = 0
    for line in lines:
        m = re.search(r'\[.*\]\s+([\d.]+)-([\d.]+)\s+sec\s+([\d.]+)\s+(K|M|G)?Bytes\s+([\d.]+)\s+(K|M|G)?bits/sec', line)
        if m:
            t0 = float(m.group(1)); t1 = float(m.group(2))
            transfer = float(m.group(3))
            unit = m.group(4) or ""
            if unit == "K": transfer *= 1024
            elif unit == "M": transfer *= 1024*1024
            elif unit == "G": transfer *= 1024*1024*1024
            total_bytes += transfer; total_seconds += (t1 - t0)
    if total_seconds == 0:
        return False, {"error": "no data in server log"}
    avg_bps = total_bytes * 8 / total_seconds
    return True, {"throughput_mbps": avg_bps / 1_000_000}


def main():
    parser = argparse.ArgumentParser(description="Reproduce client/server restart bug")
    parser.add_argument("--bw", type=int, default=100)
    parser.add_argument("--rtt", type=int, default=100)
    parser.add_argument("--loss", type=float, default=0)
    parser.add_argument("--jitter", type=int, default=0)
    parser.add_argument("--cycles", type=int, default=30)
    parser.add_argument("--duration", type=int, default=3)
    parser.add_argument("--pause", type=float, default=1.0)
    args = parser.parse_args()

    header(f"Restart Bug Repro: RTT={args.rtt}ms BW={args.bw}Mbps Cycles={args.cycles}")

    cleanup_previous()
    (client_ns, server_ns, client_lan, server_lan,
     client_ip, server_ip, wan_gw1, wan_gw2) = \
        setup_network(args.bw, args.rtt, args.loss, args.jitter)

    tmpdir = tempfile.mkdtemp(prefix="rb_")
    cfg1 = os.path.join(tmpdir, "gw1.conf")
    cfg2 = os.path.join(tmpdir, "gw2.conf")
    log1 = os.path.join(tmpdir, "gw1.log")
    log2 = os.path.join(tmpdir, "gw2.log")

    write_config(cfg1, client_lan, wan_gw1, args.bw, args.rtt, log1, 128)
    write_config(cfg2, server_lan, wan_gw2, args.bw, args.rtt, log2, 128)

    gw1 = Gateway(cfg1); gw2 = Gateway(cfg2)

    step("Starting gateways (once, will remain up)...")
    start_ok = {"gw1": False, "gw2": False}
    def _start1():
        start_ok["gw1"] = gw1.start()
    def _start2():
        start_ok["gw2"] = gw2.start()
    t1 = threading.Thread(target=_start1)
    t2 = threading.Thread(target=_start2)
    t1.start(); t2.start()
    t1.join(); t2.join()

    if not start_ok["gw1"]:
        err("gw1 start failed"); gw2.stop(); return 1
    if not start_ok["gw2"]:
        err("gw2 start failed"); gw1.stop(); return 1

    info("Gateways running. Starting restart cycles...")

    port = 5201
    success = 0; fail = 0; consec = 0

    for cycle in range(1, args.cycles + 1):
        header(f"Cycle {cycle}/{args.cycles}")

        kill_iperf3_all(); time.sleep(0.2)
        iperf3_server_start(server_ns, port)
        time.sleep(0.3)

        ok, result = iperf3_client_run(server_ip, client_ns, port=port,
                                       duration=args.duration,
                                       timeout=args.duration + 30)

        kill_iperf3_all()

        if ok and result.get("throughput_mbps", 0) > 0:
            success += 1; consec = 0
            info(f"Cycle {cycle}: OK - {result['throughput_mbps']:.2f} Mbps")
        else:
            fail += 1; consec += 1
            warn(f"Cycle {cycle}: FAIL (consecutive={consec})")
            # Check gateway logs
            for gw_log in [log1, log2]:
                try:
                    text = Path(gw_log).read_text()
                    for line in text.splitlines()[-20:]:
                        if any(k in line for k in ["ERROR","WARN","failed","Active"]):
                            print(f"  [LOG] {line.strip()[:150]}")
                except: pass

        if gw1.process.poll() is not None or gw2.process.poll() is not None:
            err("Gateway died!"); break

        if consec >= 5:
            warn("5+ consecutive failures - bug reproduced!")

        time.sleep(args.pause)

    header(f"Summary: {success}/{args.cycles} OK, {fail} failed")

    gw1.stop(); gw2.stop()
    teardown_wan(); cleanup_previous()
    return 0 if fail == 0 else 1


if __name__ == "__main__":
    sys.exit(main())
