#!/usr/bin/env python3
"""
Targeted perf test: 800ms RTT, 0% loss, 100Mbps, skip rate_ctl, max 2 sessions.
"""
import os, sys, json, re, time, signal, socket, shutil, argparse, subprocess, threading
from pathlib import Path

SCRIPT_DIR = Path(__file__).resolve().parent
TOOLS_LKL_DIR = SCRIPT_DIR.parent
IPACC_BIN = TOOLS_LKL_DIR / "ipacc-ng" / "ipacc-ng"
DELAY_RELAY = SCRIPT_DIR / "fixtures" / "delay_relay"

RED = '\033[0;31m'; GREEN = '\033[0;32m'; YELLOW = '\033[1;33m'
BLUE = '\033[0;34m'; CYAN = '\033[0;36m'; BOLD = '\033[1m'; NC = '\033[0m'

def _print(colour, label, msg):
    print(f"{colour}[{label}]{NC} {msg}")

info = lambda m: _print(GREEN, "INFO", m)
warn = lambda m: _print(YELLOW, "WARN", m)
err = lambda m: _print(RED, "ERROR", m)
step = lambda m: _print(BLUE, "STEP", m)
perf = lambda m: _print(CYAN, "PERF", m)
header = lambda m: print(f"\n{BOLD}{'='*60}{NC}\n  {m}\n{BOLD}{'='*60}{NC}\n")

def run(cmd, capture=False, timeout=None, **kwargs):
    kw = {}
    if capture:
        kw['stdout'] = subprocess.PIPE
        kw['stderr'] = subprocess.PIPE
    if timeout:
        kw['timeout'] = timeout
    kw['text'] = True
    kw.update(kwargs)
    return subprocess.run(cmd, **kw)


class ResourceMonitor:
    def __init__(self, pid):
        self.pid = pid
        self._prev_cpu_time = 0
        self._prev_sample_time = 0
        self._ncpus = os.cpu_count() or 1

    def sample(self):
        try:
            with open(f"/proc/{self.pid}/stat") as f:
                fields = f.read().split()
            utime = int(fields[13])
            stime = int(fields[14])
            rss_pages = int(fields[23])
        except (FileNotFoundError, IndexError, ValueError):
            return {"cpu_pct": 0.0, "rss_mb": 0.0}

        total_time = utime + stime
        now = time.monotonic()
        cpu_pct = 0.0
        if self._prev_sample_time > 0 and now > self._prev_sample_time:
            cpu_pct = (total_time - self._prev_cpu_time) / (now - self._prev_sample_time) / self._ncpus * 100.0
        self._prev_cpu_time = total_time
        self._prev_sample_time = now

        page_size = os.sysconf("SC_PAGE_SIZE")
        rss_mb = rss_pages * page_size / (1024 * 1024)
        return {"cpu_pct": max(0.0, min(cpu_pct, 100.0 * self._ncpus)), "rss_mb": rss_mb}


def cleanup_previous():
    ns_list = ["perf_client_ns", "perf_server_ns"]
    veth_list = ["perf-v0", "perf-v1", "perf-v0-peer", "perf-v1-peer"]
    for sig in ["TERM", "KILL"]:
        run(["pkill", f"-{sig}", "ipacc-ng"], capture=True); time.sleep(0.3)
        run(["pkill", f"-{sig}", "-f", "delay_relay"], capture=True); time.sleep(0.3)
    for ns in ns_list:
        run(["ip", "netns", "del", ns], capture=True)
    for dev in veth_list:
        run(["ip", "link", "del", dev], capture=True)
    time.sleep(0.5)


def setup_network():
    client_ns = "perf_client_ns"
    server_ns = "perf_server_ns"
    client_veth = "perf-v0"
    server_veth = "perf-v1"
    client_peer = "perf-v0-peer"
    server_peer = "perf-v1-peer"
    client_ip = "10.210.0.1"
    server_ip = "10.210.0.2"

    run(["ip", "netns", "add", client_ns], capture=True)
    run(["ip", "netns", "add", server_ns], capture=True)
    run(["ip", "netns", "exec", client_ns, "ip", "link", "set", "lo", "up"], capture=True)
    run(["ip", "netns", "exec", server_ns, "ip", "link", "set", "lo", "up"], capture=True)
    run(["ip", "link", "add", client_veth, "type", "veth", "peer", "name", client_peer], capture=True)
    run(["ip", "link", "add", server_veth, "type", "veth", "peer", "name", server_peer], capture=True)
    run(["ip", "link", "set", client_veth, "up"], capture=True)
    run(["ip", "link", "set", server_veth, "up"], capture=True)
    run(["ethtool", "-K", client_peer, "tx", "off"], capture=True)
    run(["ethtool", "-K", server_peer, "tx", "off"], capture=True)
    run(["ip", "link", "set", client_peer, "netns", client_ns], capture=True)
    run(["ip", "link", "set", server_peer, "netns", server_ns], capture=True)
    run(["ip", "netns", "exec", client_ns, "ip", "addr", "add", f"{client_ip}/24", "dev", client_peer], capture=True)
    run(["ip", "netns", "exec", client_ns, "ip", "link", "set", client_peer, "up"], capture=True)
    run(["ip", "netns", "exec", server_ns, "ip", "addr", "add", f"{server_ip}/24", "dev", server_peer], capture=True)
    run(["ip", "netns", "exec", server_ns, "ip", "link", "set", server_peer, "up"], capture=True)

    info(f"Client: {client_ip} in ns {client_ns}")
    info(f"Server: {server_ip} in ns {server_ns}")
    return client_ns, server_ns, client_veth, server_veth, client_peer, server_peer, client_ip, server_ip


class WANRelay:
    def __init__(self, rtt_ms, jitter_ms=0, loss_pct=0.0):
        self.rtt_ms = rtt_ms
        self.jitter_ms = jitter_ms
        self.loss_pct = loss_pct
        self.sv_a = None
        self.sv_b = None
        self.relay_proc = None
        self.gw1_fd = None
        self.gw2_fd = None

    def setup(self):
        step(f"Creating WAN relay (RTT={self.rtt_ms}ms, loss={self.loss_pct}%, jitter={self.jitter_ms}ms)...")
        self.sv_a = socket.socketpair(socket.AF_UNIX, socket.SOCK_DGRAM)
        self.sv_b = socket.socketpair(socket.AF_UNIX, socket.SOCK_DGRAM)
        BUF_SZ = 8 * 1024 * 1024
        for s in (self.sv_a[0], self.sv_a[1], self.sv_b[0], self.sv_b[1]):
            s.setsockopt(socket.SOL_SOCKET, socket.SO_SNDBUF, BUF_SZ)
            s.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, BUF_SZ)
        gw1_sock, relay_a_sock = self.sv_a
        relay_b_sock, gw2_sock = self.sv_b
        self.gw1_fd = gw1_sock
        self.gw2_fd = gw2_sock
        if str(DELAY_RELAY).endswith('.py'):
            cmd = [sys.executable, str(DELAY_RELAY),
                   str(relay_a_sock.fileno()), str(relay_b_sock.fileno()),
                   str(self.rtt_ms),
                   "--jitter-ms", str(self.jitter_ms),
                   "--loss-pct", str(self.loss_pct)]
        else:
            cmd = [str(DELAY_RELAY),
                   str(relay_a_sock.fileno()), str(relay_b_sock.fileno()),
                   str(self.rtt_ms)]
        self.relay_proc = subprocess.Popen(
            cmd, pass_fds=(relay_a_sock.fileno(), relay_b_sock.fileno()),
            stderr=subprocess.PIPE, text=True)
        relay_a_sock.close()
        relay_b_sock.close()
        time.sleep(0.3)
        if self.relay_proc.poll() is not None:
            stderr_out = self.relay_proc.stderr.read()
            err(f"delay_relay failed: {stderr_out}")
            return False
        info(f"  delay_relay PID={self.relay_proc.pid}")
        return True

    def cleanup(self):
        if self.relay_proc:
            try: self.relay_proc.terminate()
            except (ProcessLookupError, OSError): pass
            try: self.relay_proc.wait(timeout=3)
            except subprocess.TimeoutExpired: self.relay_proc.kill(); self.relay_proc.wait()
        for sock in [self.gw1_fd, self.gw2_fd]:
            if sock:
                try: sock.close()
                except OSError: pass


class Gateway:
    def __init__(self, name, log_path):
        self.name = name
        self.log_path = Path(log_path)
        self.process = None
        self.pid = None

    def start(self, lan_if, wan_fd, wan_bw, wan_rtt, max_sessions=128, extra_args=None):
        cmd = [str(IPACC_BIN), "--test-mode",
               "--lan", lan_if, "--wan-fd", str(wan_fd.fileno()),
               "--wan-bandwidth", str(wan_bw), "--wan-rtt", str(wan_rtt),
               "--log-level", "info", "--log-file", str(self.log_path),
               "--max-sessions", str(max_sessions)]
        if extra_args:
            cmd.extend(extra_args)
        self.process = subprocess.Popen(
            cmd, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
            pass_fds=(wan_fd.fileno(),))
        self.pid = self.process.pid
        return self._wait_ready()

    def _wait_ready(self, timeout=60):
        deadline = time.monotonic() + timeout
        while time.monotonic() < deadline:
            if self.process.poll() is not None:
                log = ""
                if self.log_path.exists():
                    log = self.log_path.read_text()[-2000:]
                err(f"{self.name} exited. Log tail:\n{log}")
                return False
            if self.log_path.exists() and "initialized successfully" in self.log_path.read_text():
                info(f"  {self.name} ready (PID={self.pid})")
                return True
            time.sleep(0.2)
        err(f"{self.name} init timeout")
        return False

    def stop(self, timeout=10):
        if not self.process: return
        try: self.process.terminate()
        except (ProcessLookupError, OSError): return
        try: self.process.wait(timeout=timeout)
        except subprocess.TimeoutExpired: self.process.kill(); self.process.wait()

    def is_running(self):
        return self.process is not None and self.process.poll() is None

    def read_log(self):
        if self.log_path.exists():
            return self.log_path.read_text()
        return ""


def iperf3_server_start(netns, port=5201):
    run(["ip", "netns", "exec", netns, "iperf3", "-s", "-p", str(port),
         "--daemon", "--logfile", f"/tmp/iperf3-perf-{port}.log"],
        capture=True, timeout=3)
    time.sleep(0.3)


def iperf3_client_run(server_ip, netns, port=5201, duration=10, parallel=1, timeout=30):
    """Run iperf3 client asynchronously and poll for completion.
    Returns (ok, result_dict) where result_dict has keys throughput_mbps,
    retransmits, and total_bytes parsed from the server's logfile.
    This avoids subprocess pipe deadlocks on long-running tests."""
    server_log = f"/tmp/iperf3-perf-{port}.log"
    # Truncate server log so we only see this test
    try: os.truncate(server_log, 0)
    except OSError: pass

    cmd = ["ip", "netns", "exec", netns, "iperf3", "-c", server_ip,
           "-p", str(port), "-t", str(duration), "-J", "-P", str(parallel)]
    proc = subprocess.Popen(cmd, stdout=subprocess.DEVNULL,
                           stderr=subprocess.DEVNULL)
    try:
        proc.wait(timeout=timeout)
    except subprocess.TimeoutExpired:
        proc.kill(); proc.wait()
        # Even if client timed out, server log may have partial results
    return _iperf3_parse_server_log(server_log)


def _iperf3_parse_server_log(logfile):
    """Parse iperf3 server log for receiver summary line.
    Returns (True, result_dict) or (False, error_dict)."""
    try:
        with open(logfile, "r") as f:
            lines = f.readlines()
    except OSError:
        return False, {"error": "cannot read server log"}
    # Find the last "receiver" summary line
    for line in reversed(lines):
        if "receiver" in line:
            # Parse the following fields: interval, transfer, bitrate
            pass
    # Fallback: find the last per-second line with non-zero bitrate
    total_bytes = 0
    total_seconds = 0
    last_nonzero_bps = 0
    for line in lines:
        m = re.search(
            r'\[.*\]\s+([\d.]+)-([\d.]+)\s+sec\s+([\d.]+)\s+(K|M|G)?Bytes\s+([\d.]+)\s+(K|M|G)?bits/sec',
            line)
        if m:
            t0 = float(m.group(1))
            t1 = float(m.group(2))
            transfer = float(m.group(3))
            unit = m.group(4) or ""
            bps = float(m.group(5))
            bps_unit = m.group(6) or ""
            if unit == "K": transfer *= 1024
            elif unit == "M": transfer *= 1024 * 1024
            elif unit == "G": transfer *= 1024 * 1024 * 1024
            if bps_unit == "K": bps *= 1000
            elif unit == "M": bps *= 1_000_000
            elif unit == "G": bps *= 1_000_000_000
            total_bytes += transfer
            total_seconds += (t1 - t0)
            if transfer > 0:
                last_nonzero_bps = bps
    if total_seconds == 0:
        return False, {"error": "no data in server log"}
    avg_bps = total_bytes * 8 / total_seconds if total_seconds > 0 else 0
    return True, {
        "throughput_mbps": avg_bps / 1_000_000,
        "total_bytes": int(total_bytes),
        "duration_s": total_seconds,
        "last_nonzero_mbps": last_nonzero_bps / 1_000_000,
    }

def iperf3_get_throughput(result):
    if not result or "throughput_mbps" not in result:
        return 0.0
    return float(result["throughput_mbps"])


def iperf3_get_retransmits(result):
    if not result or "end" not in result:
        return 0
    return result["end"].get("sum_sent", {}).get("retransmits", 0)


def verify_connectivity(client_ns, client_peer, server_ip):
    step("Verifying connectivity...")
    r = run(["ip", "netns", "exec", client_ns, "ping", "-c", "3", "-W", "5",
             server_ip], capture=True)
    if r.returncode == 0:
        for line in r.stdout.splitlines():
            if "rtt min/avg/max" in line:
                avg = line.split("=")[1].strip().split("/")[1]
                info(f"  ICMP: OK (avg RTT={avg}ms)")
                return True
    warn("  ICMP: FAILED")
    return False


def run_single_test(label, rtt, loss, wan_bw, duration, parallel, max_sessions,
                    client_veth, server_veth, client_ns, server_ns,
                    client_peer, server_ip, tmpdir, extra_gw_args=None):
    """Run a single iperf3 transfer and return results dict."""
    relay = WANRelay(rtt, 0, loss)
    if not relay.setup():
        return {"success": False, "error": "relay setup failed"}

    safe_label = label.replace(' ', '_').replace('/', '_')
    gw1_log = tmpdir / f"gw1_{safe_label}.log"
    gw2_log = tmpdir / f"gw2_{safe_label}.log"
    gw1 = Gateway("gw1", str(gw1_log))
    gw2 = Gateway("gw2", str(gw2_log))

    if not gw1.start(client_veth, relay.gw1_fd, wan_bw, rtt, max_sessions, extra_gw_args):
        relay.cleanup(); return {"success": False, "error": "gw1 start failed"}
    if not gw2.start(server_veth, relay.gw2_fd, wan_bw, rtt, max_sessions, extra_gw_args):
        gw1.stop(); relay.cleanup(); return {"success": False, "error": "gw2 start failed"}
    time.sleep(0.5)

    port = 5201
    iperf3_server_start(server_ns, port)

    mon_gw1 = ResourceMonitor(gw1.pid)
    mon_gw2 = ResourceMonitor(gw2.pid)
    cpu_samples = []
    rss_samples = []
    stop_sampling = threading.Event()

    def sample_loop():
        while not stop_sampling.is_set():
            s1 = mon_gw1.sample()
            s2 = mon_gw2.sample()
            cpu_samples.append((s1["cpu_pct"] + s2["cpu_pct"]) / 2)
            rss_samples.append(max(s1["rss_mb"], s2["rss_mb"]))
            stop_sampling.wait(1.0)

    sampler = threading.Thread(target=sample_loop, daemon=True)
    sampler.start()

    ok, result = iperf3_client_run(server_ip, client_ns, port=port,
                                   duration=duration, parallel=parallel,
                                   timeout=duration + 180)

    stop_sampling.set()
    sampler.join(timeout=2)

    throughput = iperf3_get_throughput(result) if ok else 0.0
    retransmits = iperf3_get_retransmits(result) if ok else 0
    avg_cpu = round(sum(cpu_samples) / len(cpu_samples), 2) if cpu_samples else 0.0
    avg_rss = round(sum(rss_samples) / len(rss_samples), 2) if rss_samples else 0.0
    peak_rss = round(max(rss_samples), 2) if rss_samples else 0.0

    gw1.stop(); gw2.stop(); relay.cleanup()
    time.sleep(0.5)

    # Collect gateway logs for debugging
    gw1_log_text = gw1.read_log() if gw1_log.exists() else ""
    gw2_log_text = gw2.read_log() if gw2_log.exists() else ""

    return {
        "success": ok and throughput > 0,
        "throughput_mbps": throughput,
        "retransmits": retransmits,
        "avg_cpu_pct": avg_cpu,
        "avg_rss_mb": avg_rss,
        "peak_rss_mb": peak_rss,
        "error": result.get("error", "") if not ok else "",
        "gw1_log": gw1_log_text,
        "gw2_log": gw2_log_text,
    }


def main():
    parser = argparse.ArgumentParser(description="Targeted perf test for 800ms RTT")
    parser.add_argument("--duration", type=int, default=30, help="iperf3 duration (s)")
    parser.add_argument("--parallel", type=int, default=1, help="iperf3 parallel streams")
    parser.add_argument("--max-sessions", type=int, default=2, help="max gateway sessions")
    parser.add_argument("--bw", type=int, default=100, help="WAN bandwidth (Mbps)")
    parser.add_argument("--rtt", type=int, default=800, help="WAN RTT (ms)")
    args = parser.parse_args()

    if os.geteuid() != 0:
        print("ERROR: must run as root", file=sys.stderr)
        sys.exit(1)

    if not IPACC_BIN.is_file():
        print(f"ERROR: {IPACC_BIN} not found", file=sys.stderr)
        sys.exit(1)

    header(f"Performance Test: RTT={args.rtt}ms, BW={args.bw}Mbps, "
           f"P={args.parallel}, max_sessions={args.max_sessions}, rate_ctl=OFF")

    cleanup_previous()
    client_ns, server_ns, client_veth, server_veth, client_peer, server_peer, \
        client_ip, server_ip = setup_network()

    verify_connectivity(client_ns, client_peer, server_ip)

    tmpdir = Path(f"/tmp/perf_test_{os.getpid()}")
    tmpdir.mkdir(parents=True, exist_ok=True)

    label = f"RTT{args.rtt}-BW{args.bw}-P{args.parallel}"
    step(f"Running test: {label} (duration={args.duration}s)...")

    result = run_single_test(
        label=label,
        rtt=args.rtt,
        loss=0.0,
        wan_bw=args.bw,
        duration=args.duration,
        parallel=args.parallel,
        max_sessions=args.max_sessions,
        client_veth=client_veth,
        server_veth=server_veth,
        client_ns=client_ns,
        server_ns=server_ns,
        client_peer=client_peer,
        server_ip=server_ip,
        tmpdir=tmpdir,
    )

    header("Results")
    efficiency = result["throughput_mbps"] / args.bw * 100 if result["success"] else 0

    print(f"  {'Status:':<20} {GREEN}PASS{NC}" if result["success"] else f"  {'Status:':<20} {RED}FAIL{NC}")
    print(f"  {'Throughput:':<20} {result['throughput_mbps']:.2f} Mbps  ({efficiency:.1f}% of {args.bw}Mbps)")
    print(f"  {'Retransmits:':<20} {result['retransmits']}")
    print(f"  {'CPU (avg):':<20} {result['avg_cpu_pct']:.1f}%")
    print(f"  {'RSS (avg/peak):':<20} {result['avg_rss_mb']:.1f}MB / {result['peak_rss_mb']:.1f}MB")

    if result["error"]:
        warn(f"Error: {result['error']}")

    # Show gateway stats from logs
    for gw_name, gw_log in [("gw1", result["gw1_log"]), ("gw2", result["gw2_log"])]:
        if gw_log:
            # Extract key BDP/tuning info
            for line in gw_log.splitlines():
                if any(kw in line for kw in ["BDP", "buffer", "rmem", "wmem", "initcwnd", "sessions",
                                              "throughput", "bytes", "error", "ERROR", "WARN"]):
                    print(f"  [{gw_name}] {line.strip()[:120]}")

    if efficiency < 70:
        print(f"\n{BOLD}{RED}*** Performance significantly below target! ***{NC}")
        print(f"  Expected near {args.bw} Mbps, got {result['throughput_mbps']:.1f} Mbps")
        print(f"  Efficiency: {efficiency:.1f}%")
        print(f"\n  Writing full gateway logs to {tmpdir}/ for analysis...")
        for gw_name, gw_log in [("gw1", result["gw1_log"]), ("gw2", result["gw2_log"])]:
            log_file = tmpdir / f"{gw_name}_full.log"
            log_file.write_text(gw_log)
            print(f"    {log_file}")

    cleanup_previous()
    return 0 if efficiency >= 70 else 1


if __name__ == "__main__":
    sys.exit(main())
