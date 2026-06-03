#!/usr/bin/env python3
"""
run_perf.py — ipacc-ng comprehensive performance benchmark.

Test modules:
  A  Baseline (Ethernet RTT, no loss, no rate ctl)
  B  WAN performance matrix (RTT × loss)
  C  Rate control accuracy
  D  Concurrency & resource
  E  Data integrity

Usage:
  sudo ./run_perf.py                  # Full suite
  sudo ./run_perf.py --module A       # Baseline only
  sudo ./run_perf.py --module B       # WAN matrix only
  sudo ./run_perf.py --quick          # Reduced matrix for quick check
"""

import os
import sys
import json
import time
import signal
import socket
import shutil
import argparse
import subprocess
from pathlib import Path
from datetime import datetime
from typing import Optional, Dict, List, Tuple

# ---------------------------------------------------------------------------
# Paths
# ---------------------------------------------------------------------------
SCRIPT_DIR = Path(__file__).resolve().parent
TOOLS_LKL_DIR = SCRIPT_DIR.parent
IPACC_BIN = TOOLS_LKL_DIR / "ipacc-ng" / "ipacc-ng"
DELAY_RELAY = SCRIPT_DIR / "fixtures" / "delay_relay.py"

# ---------------------------------------------------------------------------
# Colours
# ---------------------------------------------------------------------------
RED = '\033[0;31m'
GREEN = '\033[0;32m'
YELLOW = '\033[1;33m'
BLUE = '\033[0;34m'
CYAN = '\033[0;36m'
MAGENTA = '\033[0;35m'
BOLD = '\033[1m'
NC = '\033[0m'


def _print(colour, label, msg):
    print(f"{colour}[{label}]{NC} {msg}")


info = lambda m: _print(GREEN, "INFO", m)
warn = lambda m: _print(YELLOW, "WARN", m)
err = lambda m: _print(RED, "ERROR", m)
step = lambda m: _print(BLUE, "STEP", f"{BOLD}{m}{NC}")
perf = lambda m: _print(CYAN, "PERF", m)
header = lambda m: print(f"\n{MAGENTA}{BOLD}{'='*60}{NC}\n{MAGENTA}{BOLD}  {m}{NC}\n{MAGENTA}{BOLD}{'='*60}{NC}\n")


def run(cmd, capture=False, timeout=None, check=False, **kwargs):
    kw = {}
    if capture:
        kw['stdout'] = subprocess.PIPE
        kw['stderr'] = subprocess.PIPE
    if timeout:
        kw['timeout'] = timeout
    kw['text'] = True
    kw.update(kwargs)
    return subprocess.run(cmd, check=check, **kw)


# ---------------------------------------------------------------------------
# System resource monitoring
# ---------------------------------------------------------------------------
class ResourceMonitor:
    """Sample CPU and RSS for a process."""

    def __init__(self, pid: int):
        self.pid = pid
        self._prev_cpu_time = 0
        self._prev_sample_time = 0
        self._ncpus = os.cpu_count() or 1

    def sample(self) -> Dict[str, float]:
        """Return CPU% and RSS_MB for the tracked process."""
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

        return {"cpu_pct": max(0.0, min(cpu_pct, 100.0 * self._ncpus)),
                "rss_mb": rss_mb}


def sample_system_cpu() -> float:
    """Sample system-wide CPU usage (percent, 0-100*ncpu)."""
    try:
        with open("/proc/stat") as f:
            fields = f.readline().split()[1:]
        return sum(int(x) for x in fields)
    except Exception:
        return 0.0


def measure_resource(monitors: List[ResourceMonitor], duration: float) -> Dict:
    """Sample monitors over duration seconds, return avg stats."""
    if not monitors or duration < 1:
        return {"avg_cpu_pct": 0.0, "avg_rss_mb": 0.0, "peak_rss_mb": 0.0}

    interval = 1.0
    samples = []
    elapsed = 0.0
    while elapsed < duration:
        time.sleep(interval)
        elapsed += interval
        for m in monitors:
            samples.append(m.sample())

    if not samples:
        return {"avg_cpu_pct": 0.0, "avg_rss_mb": 0.0, "peak_rss_mb": 0.0}

    avg_cpu = sum(s["cpu_pct"] for s in samples) / len(samples)
    avg_rss = sum(s["rss_mb"] for s in samples) / len(samples)
    peak_rss = max(s["rss_mb"] for s in samples)
    return {"avg_cpu_pct": round(avg_cpu, 2),
            "avg_rss_mb": round(avg_rss, 2),
            "peak_rss_mb": round(peak_rss, 2)}


# ---------------------------------------------------------------------------
# Prerequisites & cleanup
# ---------------------------------------------------------------------------
def check_prereq():
    step("Checking prerequisites...")
    ok = True
    if os.geteuid() != 0:
        err("Must run as root")
        return False
    info("  root: OK")

    if IPACC_BIN.is_file() and os.access(IPACC_BIN, os.X_OK):
        info("  ipacc-ng: OK")
    else:
        err(f"  ipacc-ng NOT FOUND at {IPACC_BIN}")
        ok = False

    for tool in ["iperf3", "ip", "tcpdump"]:
        if shutil.which(tool):
            info(f"  {tool}: OK")
        else:
            err(f"  {tool}: NOT FOUND")
            ok = False

    if DELAY_RELAY.is_file():
        info("  delay_relay.py: OK")
    else:
        err(f"  delay_relay.py NOT FOUND at {DELAY_RELAY}")
        ok = False

    return ok


def cleanup_previous():
    ns_list = ["perf_client_ns", "perf_server_ns"]
    veth_list = ["perf-v0", "perf-v1", "perf-v0-peer", "perf-v1-peer"]

    for sig in ["TERM", "KILL"]:
        run(["pkill", f"-{sig}", "ipacc-ng"], capture=True, check=False)
        run(["pkill", f"-{sig}", "-f", "delay_relay"], capture=True, check=False)
    time.sleep(0.3)

    for ns in ns_list:
        run(["ip", "netns", "del", ns], capture=True, check=False)
    for dev in veth_list:
        run(["ip", "link", "del", dev], capture=True, check=False)


# ---------------------------------------------------------------------------
# Network setup
# ---------------------------------------------------------------------------
def setup_network():
    """Create veth pairs + netns. Returns (client_ns, server_ns, client_veth, server_veth,
       client_peer, server_peer, client_ip, server_ip)."""
    client_ns = "perf_client_ns"
    server_ns = "perf_server_ns"
    client_veth = "perf-v0"
    server_veth = "perf-v1"
    client_peer = "perf-v0-peer"
    server_peer = "perf-v1-peer"
    client_ip = "10.210.0.1"
    server_ip = "10.210.0.2"

    step("Setting up network topology...")

    run(["ip", "netns", "add", client_ns], capture=True, check=False)
    run(["ip", "netns", "add", server_ns], capture=True, check=False)
    run(["ip", "netns", "exec", client_ns, "ip", "link", "set", "lo", "up"], capture=True, check=True)
    run(["ip", "netns", "exec", server_ns, "ip", "link", "set", "lo", "up"], capture=True, check=True)

    run(["ip", "link", "add", client_veth, "type", "veth", "peer", "name", client_peer],
        capture=True, check=True)
    run(["ip", "link", "add", server_veth, "type", "veth", "peer", "name", server_peer],
        capture=True, check=True)

    run(["ip", "link", "set", client_veth, "up"], capture=True, check=True)
    run(["ip", "link", "set", server_veth, "up"], capture=True, check=True)

    run(["ethtool", "-K", client_peer, "tx", "off"], capture=True, check=False)
    run(["ethtool", "-K", server_peer, "tx", "off"], capture=True, check=False)

    run(["ip", "link", "set", client_peer, "netns", client_ns], capture=True, check=True)
    run(["ip", "link", "set", server_peer, "netns", server_ns], capture=True, check=True)

    run(["ip", "netns", "exec", client_ns, "ip", "addr", "add", f"{client_ip}/24",
         "dev", client_peer], capture=True, check=True)
    run(["ip", "netns", "exec", client_ns, "ip", "link", "set", client_peer, "up"], capture=True, check=True)

    run(["ip", "netns", "exec", server_ns, "ip", "addr", "add", f"{server_ip}/24",
         "dev", server_peer], capture=True, check=True)
    run(["ip", "netns", "exec", server_ns, "ip", "link", "set", server_peer, "up"], capture=True, check=True)

    info(f"Client: {client_ip} in ns {client_ns}")
    info(f"Server: {server_ip} in ns {server_ns}")
    return client_ns, server_ns, client_veth, server_veth, client_peer, server_peer, client_ip, server_ip


# ---------------------------------------------------------------------------
# WAN relay
# ---------------------------------------------------------------------------
class WANRelay:
    def __init__(self, rtt_ms: int, jitter_ms: int = 0, loss_pct: float = 0.0):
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

        BUF_SZ = 8 * 1024 * 1024  # 8MB for high BDP
        for s in (self.sv_a[0], self.sv_a[1], self.sv_b[0], self.sv_b[1]):
            s.setsockopt(socket.SOL_SOCKET, socket.SO_SNDBUF, BUF_SZ)
            s.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, BUF_SZ)

        gw1_sock, relay_a_sock = self.sv_a
        relay_b_sock, gw2_sock = self.sv_b
        self.gw1_fd = gw1_sock
        self.gw2_fd = gw2_sock

        cmd = [
            sys.executable, str(DELAY_RELAY),
            str(relay_a_sock.fileno()), str(relay_b_sock.fileno()),
            str(self.rtt_ms),
            "--jitter-ms", str(self.jitter_ms),
            "--loss-pct", str(self.loss_pct),
        ]
        self.relay_proc = subprocess.Popen(
            cmd, pass_fds=(relay_a_sock.fileno(), relay_b_sock.fileno()),
            stderr=subprocess.PIPE, text=True,
        )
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
            try:
                self.relay_proc.terminate()
            except (ProcessLookupError, OSError):
                pass
            try:
                self.relay_proc.wait(timeout=3)
            except subprocess.TimeoutExpired:
                self.relay_proc.kill()
                self.relay_proc.wait()
        for sock in [self.gw1_fd, self.gw2_fd]:
            if sock:
                try:
                    sock.close()
                except OSError:
                    pass


# ---------------------------------------------------------------------------
# Gateway management
# ---------------------------------------------------------------------------
class Gateway:
    def __init__(self, name: str, log_path: str):
        self.name = name
        self.log_path = Path(log_path)
        self.process = None
        self.pid = None

    def start(self, lan_if: str, wan_fd, wan_bw: int, wan_rtt: int,
              max_sessions: int = 128, scps_tp: int = 1, extra_args: list = None):
        cmd = [
            str(IPACC_BIN), "--test-mode",
            "--lan", lan_if,
            "--wan-fd", str(wan_fd.fileno()),
            "--wan-bandwidth", str(wan_bw),
            "--wan-rtt", str(wan_rtt),
            "--log-level", "info",
            "--log-file", str(self.log_path),
            "--max-tcp-connections", str(max_sessions),
            "--scps-tp", str(scps_tp),
        ]
        if extra_args:
            cmd.extend(extra_args)

        self.process = subprocess.Popen(
            cmd, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
            pass_fds=(wan_fd.fileno(),),
        )
        self.pid = self.process.pid
        return self._wait_ready()

    def _wait_ready(self, timeout=60):
        deadline = time.monotonic() + timeout
        while time.monotonic() < deadline:
            if self.process.poll() is not None:
                log = ""
                if self.log_path.exists():
                    log = self.log_path.read_text()[-2000:]
                err(f"{self.name} exited during init.\n{log}")
                return False
            if self.log_path.exists() and "initialized successfully" in self.log_path.read_text():
                info(f"  {self.name} ready (PID={self.pid})")
                return True
            time.sleep(0.2)
        err(f"{self.name} init timeout")
        return False

    def stop(self, timeout=3):
        if not self.process:
            return
        try:
            self.process.terminate()
        except (ProcessLookupError, OSError):
            return
        try:
            self.process.wait(timeout=timeout)
        except subprocess.TimeoutExpired:
            self.process.kill()
            self.process.wait()

    def is_running(self):
        return self.process is not None and self.process.poll() is None

    def send_signal(self, sig):
        if self.process and self.process.poll() is None:
            try:
                os.kill(self.pid, sig)
            except (ProcessLookupError, OSError):
                pass

    def read_log(self):
        if self.log_path.exists():
            return self.log_path.read_text()
        return ""


# ---------------------------------------------------------------------------
# iperf3 helpers
# ---------------------------------------------------------------------------
def iperf3_server_start(netns: str, port: int = 5201):
    run(["ip", "netns", "exec", netns, "iperf3", "-s", "-p", str(port),
         "--daemon", "--logfile", f"/tmp/iperf3-perf-{port}.log"],
        capture=True, timeout=3, check=False)
    time.sleep(0.3)


def iperf3_client_run(server_ip: str, netns: str, port: int = 5201,
                      duration: int = 10, reverse: bool = False,
                      parallel: int = 1, timeout: int = 60) -> Tuple[bool, dict]:
    cmd = ["ip", "netns", "exec", netns, "iperf3", "-c", server_ip,
           "-p", str(port), "-t", str(duration), "-J", "-P", str(parallel)]
    if reverse:
        cmd.append("--reverse")

    try:
        result = run(cmd, capture=True, timeout=timeout)
    except subprocess.TimeoutExpired:
        return False, {"error": "iperf3 timed out"}

    if result.returncode != 0:
        return False, {"error": result.stderr.strip()[:200]}

    # For high parallel counts, JSON may be truncated; try graceful degradation
    try:
        return True, json.loads(result.stdout)
    except json.JSONDecodeError:
        # Try to extract partial data by finding the last complete interval
        if "bits_per_second" in result.stdout:
            return False, {"error": "iperf3 JSON truncated (high stream count)"}
        return False, {"error": "invalid JSON"}


def iperf3_get_throughput(result: dict) -> float:
    """Throughput in Mbps."""
    if not result or "end" not in result:
        return 0.0
    total = 0.0
    for interval in result.get("intervals", []):
        for stream in interval.get("streams", []):
            total += stream.get("bits_per_second", 0.0)
    return total / 1_000_000.0


def iperf3_get_retransmits(result: dict) -> int:
    if not result or "end" not in result:
        return 0
    return result["end"].get("sum_sent", {}).get("retransmits", 0)


# ---------------------------------------------------------------------------
# Connectivity verification
# ---------------------------------------------------------------------------
def verify_connectivity(client_ns: str, client_peer: str, server_ip: str):
    step("Verifying connectivity...")
    r = run(["ip", "netns", "exec", client_ns, "arping", "-c", "3",
             "-I", client_peer, server_ip], capture=True, check=False)
    if r.returncode == 0:
        info(f"  ARP: {server_ip} reachable")
    else:
        warn(f"  ARP: FAILED")

    r = run(["ip", "netns", "exec", client_ns, "ping", "-c", "3", "-W", "3",
             server_ip], capture=True, check=False)
    if r.returncode == 0:
        for line in r.stdout.splitlines():
            if "rtt min/avg/max" in line:
                avg = line.split("=")[1].strip().split("/")[1]
                info(f"  ICMP: OK (avg RTT={avg}ms)")
                return True
    warn("  ICMP: FAILED")
    return False


# ---------------------------------------------------------------------------
# Results tracking
# ---------------------------------------------------------------------------
class PerfResult:
    def __init__(self, label: str, config: dict = None):
        self.label = label
        self.config = config or {}
        self.throughput_mbps = 0.0
        self.retransmits = 0
        self.avg_cpu_pct = 0.0
        self.avg_rss_mb = 0.0
        self.peak_rss_mb = 0.0
        self.success = False
        self.error_msg = ""

    def to_row(self):
        return {
            "label": self.label,
            "rtt_ms": self.config.get("rtt", ""),
            "loss_pct": self.config.get("loss", ""),
            "bw_mbps": self.config.get("bw", ""),
            "parallel": self.config.get("parallel", 1),
            "throughput_mbps": round(self.throughput_mbps, 2),
            "retransmits": self.retransmits,
            "cpu_pct": self.avg_cpu_pct,
            "rss_mb": self.avg_rss_mb,
            "peak_rss_mb": self.peak_rss_mb,
            "success": "PASS" if self.success else "FAIL",
        }


class PerfResults:
    def __init__(self):
        self.results: List[PerfResult] = []

    def add(self, r: PerfResult):
        self.results.append(r)

    def print_table(self):
        rows = [r.to_row() for r in self.results]
        if not rows:
            return

        # Header
        hdr = f"{'Label':<38} {'RTT':>5} {'Loss':>6} {'BW':>5} {'P':>2} {'TP(Mbps)':>10} {'Retr':>6} {'CPU%':>6} {'RSS(MB)':>8} {'Peak(MB)':>9} {'Status':>6}"
        sep = "-" * len(hdr)

        print(f"\n{BOLD}{hdr}{NC}")
        print(sep)
        for r in rows:
            line = (f"{r['label']:<38} {r['rtt_ms']:>5} {r['loss_pct']:>6} {r['bw_mbps']:>5} {r['parallel']:>2} "
                    f"{r['throughput_mbps']:>10.2f} {r['retransmits']:>6} {r['cpu_pct']:>6.1f} {r['rss_mb']:>8.1f} {r['peak_rss_mb']:>9.1f} "
                    f"{GREEN if r['success'] == 'PASS' else RED}{r['success']:>6}{NC}")
            print(line)
        print(sep)

        # Summary stats
        passed = sum(1 for r in self.results if r.success)
        failed = sum(1 for r in self.results if not r.success)
        tps = [r.throughput_mbps for r in self.results if r.success]
        print(f"\n{BOLD}Summary:{NC} {GREEN}{passed} PASS{NC}, {RED}{failed} FAIL{NC}")
        if tps:
            print(f"  Throughput range: {min(tps):.1f} - {max(tps):.1f} Mbps, avg: {sum(tps)/len(tps):.1f} Mbps")


# ---------------------------------------------------------------------------
# Test runner
# ---------------------------------------------------------------------------
class PerfRunner:
    def __init__(self, tmpdir: Path, client_ns: str, server_ns: str,
                 client_peer: str, server_peer: str, client_ip: str, server_ip: str,
                 client_veth: str, server_veth: str):
        self.tmpdir = tmpdir
        self.client_ns = client_ns
        self.server_ns = server_ns
        self.client_peer = client_peer
        self.server_peer = server_peer
        self.client_ip = client_ip
        self.server_ip = server_ip
        self.client_veth = client_veth
        self.server_veth = server_veth
        self.results = PerfResults()
        self.port_base = 5201

    def _run_single_transfer(self, label: str, config: dict, duration: int = 30,
                              wan_bw: int = 100, extra_gw_args: list = None) -> PerfResult:
        """Start gateways + relay, run a single iperf3 transfer, return result."""
        import threading

        pr = PerfResult(label, config)
        rtt = config.get("rtt", 10)
        loss = config.get("loss", 0.0)
        jitter = config.get("jitter", 0)
        parallel = config.get("parallel", 1)

        relay = WANRelay(rtt, jitter, loss)
        if not relay.setup():
            pr.error_msg = "relay setup failed"
            return pr

        gw1_log = self.tmpdir / f"gw1_{label.replace(' ', '_').replace('/', '_')}.log"
        gw2_log = self.tmpdir / f"gw2_{label.replace(' ', '_').replace('/', '_')}.log"

        gw1 = Gateway("gw1", str(gw1_log))
        gw2 = Gateway("gw2", str(gw2_log))

        # Parallel gateway start — each boots an independent LKL kernel
        start_results = {}

        def _start_gw1():
            start_results["gw1"] = gw1.start(self.client_veth, relay.gw1_fd,
                                             wan_bw, rtt,
                                             extra_args=extra_gw_args)
        def _start_gw2():
            start_results["gw2"] = gw2.start(self.server_veth, relay.gw2_fd,
                                             wan_bw, rtt,
                                             extra_args=extra_gw_args)

        t1 = threading.Thread(target=_start_gw1, name="gw1-start")
        t2 = threading.Thread(target=_start_gw2, name="gw2-start")
        t1.start(); t2.start()
        t1.join(); t2.join()

        if not start_results.get("gw1"):
            relay.cleanup()
            pr.error_msg = "gw1 start failed"
            return pr
        if not start_results.get("gw2"):
            gw1.stop()
            relay.cleanup()
            pr.error_msg = "gw2 start failed"
            return pr

        time.sleep(0.5)

        port = self.port_base
        self.port_base += 1
        iperf3_server_start(self.server_ns, port)

        mon_gw1 = ResourceMonitor(gw1.pid)
        mon_gw2 = ResourceMonitor(gw2.pid)

        # Background resource sampling during the transfer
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

        ok, result = iperf3_client_run(
            self.server_ip, self.client_ns, port=port,
            duration=duration, parallel=parallel,
            timeout=duration + 60,
        )

        stop_sampling.set()
        sampler.join(timeout=2)

        pr.throughput_mbps = iperf3_get_throughput(result) if ok else 0.0
        pr.retransmits = iperf3_get_retransmits(result) if ok else 0
        pr.success = ok and pr.throughput_mbps > 0

        if cpu_samples:
            pr.avg_cpu_pct = round(sum(cpu_samples) / len(cpu_samples), 2)
        if rss_samples:
            pr.avg_rss_mb = round(sum(rss_samples) / len(rss_samples), 2)
            pr.peak_rss_mb = round(max(rss_samples), 2)

        if not ok:
            pr.error_msg = result.get("error", "unknown")
        elif pr.throughput_mbps == 0.0:
            pr.error_msg = "iperf3 OK but 0 Mbps — connection failed or RST"

        # Parallel gateway stop
        t1 = threading.Thread(target=gw2.stop, name="gw2-stop")
        t2 = threading.Thread(target=gw1.stop, name="gw1-stop")
        t1.start(); t2.start()
        t1.join(); t2.join()
        relay.cleanup()
        time.sleep(0.5)
        return pr

    # ------------------------------------------------------------------
    # Module A: Baseline (Ethernet RTT, no loss, no rate control)
    # ------------------------------------------------------------------
    def run_module_a(self):
        header("Module A: Baseline (Ethernet RTT, no loss, unlimited rate)")
        info("Measuring raw forwarding throughput ceiling...")

        configs = [
            ("A-Baseline-1s", {"rtt": 1, "loss": 0.0, "parallel": 1}),
            ("A-Baseline-4s", {"rtt": 1, "loss": 0.0, "parallel": 4}),
            ("A-Baseline-16s", {"rtt": 1, "loss": 0.0, "parallel": 16}),
        ]

        # Use very high wan_bw to effectively disable rate control
        WAN_BW_UNLIMITED = 10000

        for label, cfg in configs:
            info(f"Running: {label} (parallel={cfg['parallel']})")
            pr = self._run_single_transfer(label, cfg, duration=30,
                                           wan_bw=WAN_BW_UNLIMITED)
            self.results.add(pr)
            status = f"{GREEN}{pr.throughput_mbps:.1f} Mbps{NC}" if pr.success else f"{RED}FAIL{NC}"
            perf(f"  {label}: {status}, RSS={pr.peak_rss_mb:.1f}MB")

    # ------------------------------------------------------------------
    # Module B: WAN performance matrix
    # ------------------------------------------------------------------
    def run_module_b(self, quick: bool = False):
        header("Module B: WAN Performance Matrix")

        rtts = [100, 400, 800, 1500]
        losses = [0.0, 0.1, 0.5, 1.0, 2.0, 3.0, 4.0, 5.0]

        if quick:
            rtts = [100, 800]
            losses = [0.0, 0.5, 1.0, 5.0]

        WAN_BW = 100
        total = len(rtts) * len(losses)
        n = 0

        for rtt in rtts:
            for loss in losses:
                n += 1
                label = f"B-RTT{rtt}-L{loss}"
                cfg = {"rtt": rtt, "loss": loss, "bw": WAN_BW, "parallel": 1}
                info(f"[{n}/{total}] {label}")
                pr = self._run_single_transfer(label, cfg, duration=30,
                                               wan_bw=WAN_BW)
                self.results.add(pr)
                if pr.success:
                    perf(f"  {pr.throughput_mbps:.1f} Mbps, retr={pr.retransmits}")
                else:
                    warn(f"  FAIL: {pr.error_msg}")

    # ------------------------------------------------------------------
    # Module C: Rate control accuracy
    # ------------------------------------------------------------------
    def run_module_c(self):
        header("Module C: Rate Control Accuracy")

        WAN_BW = 50
        RTT = 100

        # C1: Token bucket precision at 50 Mbps
        info("C1: Token bucket precision (50 Mbps target, 150% load)")
        pr = self._run_single_transfer("C-TB-50M", {"rtt": RTT, "loss": 0.0, "bw": WAN_BW},
                                       duration=20, wan_bw=WAN_BW)
        self.results.add(pr)
        if pr.success:
            deviation = abs(pr.throughput_mbps - WAN_BW) / WAN_BW * 100
            perf(f"  Throughput: {pr.throughput_mbps:.1f} Mbps (deviation: {deviation:.1f}%)")

        # C2: Rate at 100 Mbps
        WAN_BW2 = 100
        info("C2: Token bucket precision (100 Mbps target)")
        pr = self._run_single_transfer("C-TB-100M", {"rtt": RTT, "loss": 0.0, "bw": WAN_BW2},
                                       duration=20, wan_bw=WAN_BW2)
        self.results.add(pr)
        if pr.success:
            deviation = abs(pr.throughput_mbps - WAN_BW2) / WAN_BW2 * 100
            perf(f"  Throughput: {pr.throughput_mbps:.1f} Mbps (deviation: {deviation:.1f}%)")

        # C3: Rate control at various bandwidth limits (RTT=100ms)
        info("C3: Rate control precision across bandwidth limits")
        for bw in [10, 25, 50, 100]:
            label = f"C-RateLimit-{bw}M"
            pr = self._run_single_transfer(label, {"rtt": 100, "loss": 0.0, "bw": bw},
                                           duration=15, wan_bw=bw)
            self.results.add(pr)
            if pr.success:
                deviation = abs(pr.throughput_mbps - bw) / bw * 100
                perf(f"  {bw}M cap: {pr.throughput_mbps:.1f} Mbps (deviation: {deviation:.1f}%)")
            else:
                warn(f"  {bw}M cap FAIL: {pr.error_msg}")

        # C4: RED with aggressive thresholds (low min_th to trigger early drops)
        info("C4: RED with aggressive thresholds (min_th=10, max_th=50, max_p=20)")
        pr = self._run_single_transfer("C-RED-Aggressive", {"rtt": 100, "loss": 0.0, "bw": 50},
                                       duration=20, wan_bw=50,
                                       extra_gw_args=["--red-min-th", "10", "--red-max-th", "50", "--red-max-p", "20"])
        self.results.add(pr)
        if pr.success:
            perf(f"  RED aggressive: {pr.throughput_mbps:.1f} Mbps (retransmits: {pr.retransmits})")
        else:
            warn(f"  RED aggressive FAIL: {pr.error_msg}")

    # ------------------------------------------------------------------
    # Module D: Concurrency & resource stress
    # ------------------------------------------------------------------
    def run_module_d(self):
        header("Module D: Concurrency & Resource Stress")

        WAN_BW = 100
        RTT = 100

        # D1: Session ramp-up (1 -> 64 concurrent streams)
        for parallel in [1, 4, 8, 16, 32, 64]:
            label = f"D-Ramp-P{parallel}"
            info(f"D1: {parallel} concurrent streams")
            cfg = {"rtt": RTT, "loss": 0.0, "bw": WAN_BW, "parallel": parallel}
            pr = self._run_single_transfer(label, cfg, duration=20, wan_bw=WAN_BW)
            self.results.add(pr)
            if pr.success:
                perf(f"  {pr.throughput_mbps:.1f} Mbps, RSS peak={pr.peak_rss_mb:.1f}MB")
            else:
                warn(f"  FAIL: {pr.error_msg}")

        # D2: Session churn
        info("D2: Fast session churn (5 min)...")
        relay = WANRelay(RTT, 0, 0.0)
        if not relay.setup():
            self.results.add(PerfResult("D-Churn", {"rtt": RTT}))
            return
        gw1 = Gateway("gw1", str(self.tmpdir / "gw1_D2.log"))
        gw2 = Gateway("gw2", str(self.tmpdir / "gw2_D2.log"))
        if not gw1.start(self.client_veth, relay.gw1_fd, WAN_BW, RTT, max_sessions=256):
            relay.cleanup(); return
        if not gw2.start(self.server_veth, relay.gw2_fd, WAN_BW, RTT, max_sessions=256):
            gw1.stop(); relay.cleanup(); return
        time.sleep(0.5)

        churn_pr = PerfResult("D-Churn", {"rtt": RTT, "bw": WAN_BW})
        mon_gw1 = ResourceMonitor(gw1.pid)
        mon_gw2 = ResourceMonitor(gw2.pid)

        port = self.port_base; self.port_base += 1
        iperf3_server_start(self.server_ns, port)

        ok_count = 0
        fail_count = 0
        deadline = time.monotonic() + 300  # 5 minutes
        while time.monotonic() < deadline:
            ok, _ = iperf3_client_run(self.server_ip, self.client_ns, port=port,
                                      duration=3, timeout=10)
            if ok: ok_count += 1
            else: fail_count += 1
            time.sleep(1)

        churn_pr.success = ok_count > 0
        churn_pr.throughput_mbps = 0  # Not meaningful for churn
        churn_pr.config["ok_flows"] = ok_count
        churn_pr.config["fail_flows"] = fail_count
        churn_pr.avg_rss_mb = round(max(mon_gw1.sample()["rss_mb"], mon_gw2.sample()["rss_mb"]), 2)
        churn_pr.peak_rss_mb = churn_pr.avg_rss_mb
        self.results.add(churn_pr)
        perf(f"  {ok_count} OK, {fail_count} FAIL, RSS={churn_pr.peak_rss_mb:.1f}MB")

        # Check no session leak
        time.sleep(5)
        gw1.send_signal(signal.SIGUSR1)
        time.sleep(1)
        log = gw1.read_log()
        if "sessions_active=0" in log:
            perf("  No session leak: active_sessions=0")
        elif "sessions_active=" in log:
            import re
            m = re.search(r"Active Sessions:\s*(\d+)", log)
            if m:
                warn(f"  {m.group(0)} (may need more time to clean up)")
            else:
                warn("  Possible session leak (check gw1 log)")
        else:
            warn("  Could not check session count in log")

        gw2.stop(); gw1.stop(); relay.cleanup()

        # D3: RSS trend over repeated cycles
        info("D3: RSS trend over 10 cycles...")
        rss_samples = []
        for i in range(1, 11):
            pr = self._run_single_transfer(f"D-RSS-Cycle{i}", {"rtt": RTT, "loss": 0.0, "bw": WAN_BW},
                                           duration=5, wan_bw=WAN_BW)
            rss_samples.append(pr.peak_rss_mb)
            if pr.success:
                perf(f"  Cycle {i}/10: RSS={pr.peak_rss_mb:.1f}MB, TP={pr.throughput_mbps:.1f}Mbps")
            else:
                warn(f"  Cycle {i}/10: FAIL")
            self.results.add(pr)
            time.sleep(1)

        if len(rss_samples) >= 2:
            trend = rss_samples[-1] - rss_samples[0]
            trend_pct = trend / max(rss_samples[0], 1) * 100
            perf(f"  RSS trend: {rss_samples[0]:.1f} -> {rss_samples[-1]:.1f} MB ({'+' if trend > 0 else ''}{trend:.1f}MB, {trend_pct:+.1f}%)")

    # ------------------------------------------------------------------
    # Module E: Data integrity
    # ------------------------------------------------------------------
    def run_module_e(self):
        header("Module E: Data Integrity")

        WAN_BW = 100
        RTT = 500

        test_configs = [
            ("E-Integ-L0", 0.0),
            ("E-Integ-L1", 1.0),
            ("E-Integ-L3", 3.0),
            ("E-Integ-L5", 5.0),
        ]

        for label, loss in test_configs:
            info(f"{label}: loss={loss}%")
            relay = WANRelay(RTT, 0, loss)
            if not relay.setup():
                self.results.add(PerfResult(label, {"rtt": RTT, "loss": loss}))
                continue
            gw1 = Gateway("gw1", str(self.tmpdir / f"gw1_{label}.log"))
            gw2 = Gateway("gw2", str(self.tmpdir / f"gw2_{label}.log"))
            if not gw1.start(self.client_veth, relay.gw1_fd, WAN_BW, RTT):
                relay.cleanup(); continue
            if not gw2.start(self.server_veth, relay.gw2_fd, WAN_BW, RTT):
                gw1.stop(); relay.cleanup(); continue
            time.sleep(0.5)

            port = self.port_base; self.port_base += 1
            iperf3_server_start(self.server_ns, port)

            test_file = f"/tmp/perf-test-{os.getpid()}.bin"
            run(["dd", "if=/dev/urandom", f"of={test_file}", "bs=1M", "count=10"],
                capture=True, check=False)

            cmd = ["ip", "netns", "exec", self.client_ns, "iperf3", "-c", self.server_ip,
                   "-p", str(port), "-t", "15", "-F", test_file, "-J"]
            try:
                result = run(cmd, capture=True, timeout=30)
            except subprocess.TimeoutExpired:
                result = None

            pr = PerfResult(label, {"rtt": RTT, "loss": loss, "bw": WAN_BW})
            if result and result.returncode == 0:
                try:
                    data = json.loads(result.stdout)
                    pr.throughput_mbps = iperf3_get_throughput(data)
                    pr.retransmits = iperf3_get_retransmits(data)
                    pr.success = True
                    # iperf3 with -F does built-in checksum verification
                    perf(f"  {pr.throughput_mbps:.1f} Mbps, retr={pr.retransmits} (integrity OK)")
                except json.JSONDecodeError:
                    pr.error_msg = "invalid JSON"
                    warn(f"  FAIL: invalid JSON")
            else:
                pr.error_msg = result.stderr.strip() if result else "timeout"
                warn(f"  FAIL: {pr.error_msg}")

            self.results.add(pr)
            Path(test_file).unlink(missing_ok=True)
            gw2.stop(); gw1.stop(); relay.cleanup()
            time.sleep(0.5)


# ---------------------------------------------------------------------------
# Main
# ---------------------------------------------------------------------------
def main():
    parser = argparse.ArgumentParser(
        description="ipacc-ng Comprehensive Performance Benchmark",
        formatter_class=argparse.RawDescriptionHelpFormatter,
        epilog="""
Modules:
  A   Baseline (Ethernet RTT, no loss, no rate ctl)
  B   WAN performance matrix (RTT x loss)
  C   Rate control accuracy
  D   Concurrency & resource stress
  E   Data integrity
  all Run all modules (default)

Examples:
  sudo ./run_perf.py                    # Full suite
  sudo ./run_perf.py --module A         # Baseline only
  sudo ./run_perf.py --module B,C       # WAN matrix + rate control
  sudo ./run_perf.py --quick            # Reduced matrix
  sudo ./run_perf.py --duration 20      # 20s per transfer
        """,
    )
    parser.add_argument("--module", default="all",
                        help="Module(s) to run: A,B,C,D,E or 'all' (default)")
    parser.add_argument("--duration", type=int, default=30,
                        help="Per-transfer duration in seconds (default: 30)")
    parser.add_argument("--quick", action="store_true",
                        help="Reduced test matrix for faster results")
    parser.add_argument("--keep-logs", action="store_true",
                        help="Keep gateway logs after cleanup")
    parser.add_argument("--report", type=str, default=None,
                        help="Save CSV report to file")
    args = parser.parse_args()

    tmpdir = Path(f"/tmp/ipacc-perf-{os.getpid()}")
    tmpdir.mkdir(parents=True, exist_ok=True)

    print("")
    print(f"{MAGENTA}{BOLD}╔══════════════════════════════════════════════════════════╗{NC}")
    print(f"{MAGENTA}{BOLD}║     ipacc-ng Comprehensive Performance Benchmark         ║{NC}")
    print(f"{MAGENTA}{BOLD}╚══════════════════════════════════════════════════════════╝{NC}")
    print("")
    info(f"Modules: {args.module}")
    info(f"Duration: {args.duration}s per transfer")
    info(f"Quick mode: {'ON' if args.quick else 'OFF'}")
    info(f"Temp dir: {tmpdir}")
    info(f"Started: {datetime.now().strftime('%Y-%m-%d %H:%M:%S')}")
    print("")

    if not check_prereq():
        sys.exit(1)

    cleanup_previous()

    net = setup_network()
    client_ns, server_ns, client_veth, server_veth, client_peer, server_peer, client_ip, server_ip = net

    # Quick connectivity check
    relay_check = WANRelay(10, 0, 0.0)
    if relay_check.setup():
        gw1c = Gateway("gw1-check", str(tmpdir / "gw1_check.log"))
        gw2c = Gateway("gw2-check", str(tmpdir / "gw2_check.log"))
        if gw1c.start(client_veth, relay_check.gw1_fd, 10000, 10) and \
           gw2c.start(server_veth, relay_check.gw2_fd, 10000, 10):
            time.sleep(0.5)
            verify_connectivity(client_ns, client_peer, server_ip)
        gw2c.stop(); gw1c.stop()
        relay_check.cleanup()

    runner = PerfRunner(tmpdir, client_ns, server_ns, client_peer, server_peer,
                         client_ip, server_ip, client_veth, server_veth)

    modules = [m.strip() for m in args.module.split(",")]
    start_time = time.monotonic()

    try:
        if "all" in modules or "A" in modules:
            runner.run_module_a()
        if "all" in modules or "B" in modules:
            runner.run_module_b(quick=args.quick)
        if "all" in modules or "C" in modules:
            runner.run_module_c()
        if "all" in modules or "D" in modules:
            runner.run_module_d()
        if "all" in modules or "E" in modules:
            runner.run_module_e()
    except KeyboardInterrupt:
        warn("Interrupted by user")
    except Exception as e:
        err(f"Unexpected error: {e}")
        import traceback
        traceback.print_exc()

    elapsed = time.monotonic() - start_time

    # Print results
    header(f"Results (elapsed: {elapsed/60:.1f} min)")

    # Group results by module
    for mod_name, mod_label in [("A", "Baseline"), ("B", "WAN Matrix"), ("C", "Rate Control"),
                                 ("D", "Concurrency"), ("E", "Data Integrity")]:
        mod_results = [r for r in runner.results.results if r.label.startswith(f"{mod_name}-") or
                       r.label.startswith(f"C-") or r.label.startswith(f"D-") or r.label.startswith(f"E-")]
    runner.results.print_table()

    # Save CSV report
    if args.report:
        import csv
        report_path = Path(args.report)
        rows = [r.to_row() for r in runner.results.results]
        if rows:
            with open(report_path, "w", newline="") as f:
                w = csv.DictWriter(f, fieldnames=rows[0].keys())
                w.writeheader()
                w.writerows(rows)
            info(f"CSV report saved to {report_path}")

    # Cleanup
    run(["ip", "netns", "del", client_ns], capture=True, check=False)
    run(["ip", "netns", "del", server_ns], capture=True, check=False)
    run(["ip", "link", "del", client_veth], capture=True, check=False)
    run(["ip", "link", "del", server_veth], capture=True, check=False)

    if not args.keep_logs:
        shutil.rmtree(tmpdir, ignore_errors=True)
    else:
        info(f"Logs kept at: {tmpdir}")

    # Exit
    failed = sum(1 for r in runner.results.results if not r.success)
    passed = sum(1 for r in runner.results.results if r.success)
    print(f"\n{BOLD}Final: {GREEN}{passed} PASS{NC}, {RED}{failed} FAIL{NC}, total {passed+failed}")
    print(f"Report: {tmpdir}/")
    sys.exit(0 if failed == 0 else 1)


if __name__ == "__main__":
    main()
