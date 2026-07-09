#!/usr/bin/env python3
"""
FTP performance test over the ipacc-ng gateway pair with simulated WAN.

Uses the same topology as perf_test.py (veth pairs + tc WAN simulation)
but replaces iperf3 with an FTP transfer: a Python FTP server in the
server namespace serves a generated file, and curl/lftp in the client
namespace downloads it via the transparent gateway pair.

Usage:
  sudo ./ftp_perf_test.py --bw 20 --rtt 300 --duration 30
"""
import os, sys, re, time, argparse, subprocess, threading, socket, struct, random
from pathlib import Path

SCRIPT_DIR = Path(__file__).resolve().parent
TOOLS_LKL_DIR = SCRIPT_DIR.parent
IPACC_BIN = TOOLS_LKL_DIR / "ipacc-ng" / "ipacc-ng"
WAN_SIM = SCRIPT_DIR / "fixtures" / "wan_sim.sh"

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
    veth_list = ["perf-v0", "perf-v1", "perf-v0-peer", "perf-v1-peer",
                 "perf-wan0", "perf-wan1"]
    for sig in ["TERM", "KILL"]:
        run(["pkill", f"-{sig}", "ipacc-ng"], capture=True)
        run(["pkill", f"-{sig}", "-f", "delay_relay"], capture=True)
        run(["pkill", f"-{sig}", "-f", "ftp_server.py"], capture=True)
    time.sleep(0.3)
    for ns in ns_list:
        run(["ip", "netns", "del", ns], capture=True)
    for dev in veth_list:
        run(["ip", "link", "del", dev], capture=True)


def setup_network(bw_mbps, rtt_ms, loss_pct=0.0, jitter_ms=0):
    client_ns = "perf_client_ns"
    server_ns = "perf_server_ns"
    client_lan = "perf-v0"
    server_lan = "perf-v1"
    client_peer = "perf-v0-peer"
    server_peer = "perf-v1-peer"
    wan_gw1 = "perf-wan0"
    wan_gw2 = "perf-wan1"
    client_ip = "10.210.0.1"
    server_ip = "10.210.0.2"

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

    info(f"Client: {client_ip} in ns {client_ns}")
    info(f"Server: {server_ip} in ns {server_ns}")
    return (client_ns, server_ns, client_lan, server_lan,
            client_peer, server_peer, client_ip, server_ip,
            wan_gw1, wan_gw2)


def teardown_wan():
    for iface in ("perf-wan0", "perf-wan1"):
        run([str(WAN_SIM), "teardown", iface], capture=True)


class Gateway:
    def __init__(self, name, log_path):
        self.name = name
        self.log_path = Path(log_path)
        self.process = None
        self.pid = None

    def start(self, lan_if, wan_if, wan_bw, wan_rtt, max_sessions=128,
              extra_args=None, keepalive_timeout=600000):
        cfg_path = str(self.log_path).replace('.log', '.conf')
        with open(cfg_path, 'w') as f:
            f.write(f"lan = {lan_if}\n")
            f.write(f"wan = {wan_if}\n")
            f.write(f"io_mode = rawsock\n")
            f.write(f"wan_bandwidth = {wan_bw}\n")
            f.write(f"wan_rtt = {wan_rtt}\n")
            f.write(f"max_tcp_connections = {max_sessions}\n")
            f.write(f"keepalive_timeout = {keepalive_timeout}\n")
            f.write(f"log_level = info\n")
            f.write(f"log_file = {self.log_path}\n")
            if extra_args:
                for i, arg in enumerate(extra_args):
                    if arg == '--cc-algo' and i + 1 < len(extra_args):
                        f.write(f"cc_algo = {extra_args[i+1]}\n")
        cmd = [str(IPACC_BIN), "--config-file", cfg_path]
        self.process = subprocess.Popen(
            cmd, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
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

    def stop(self):
        if self.process:
            try: self.process.terminate()
            except (ProcessLookupError, OSError): pass
            try: self.process.wait(timeout=3)
            except subprocess.TimeoutExpired: self.process.kill(); self.process.wait()

    def read_log(self):
        try: return self.log_path.read_text()
        except OSError: return ""


# ─── Minimal FTP server (runs in server namespace) ───────────────────────────

def _generate_test_file(path, size_mb):
    """Generate a file with random-ish content (compressible but not all zeros)."""
    step(f"  Generating {size_mb}MB test file: {path}")
    chunk_size = 1024 * 1024  # 1MB
    remaining = size_mb * 1024 * 1024
    with open(path, "wb") as f:
        while remaining > 0:
            n = min(chunk_size, remaining)
            f.write(os.urandom(n))
            remaining -= n


class MinimalFTPServer:
    """Single-connection FTP server for one file download.
    
    Supports: USER, PASS, PASV, RETR, QUIT.  One transfer then exits.
    """

    def __init__(self, file_path, bind_ip="0.0.0.0", ctrl_port=2121):
        self.file_path = file_path
        self.file_size = os.path.getsize(file_path)
        self.bind_ip = bind_ip
        self.ctrl_port = ctrl_port
        self._ctrl_sock = None
        self._data_sock = None
        self._data_port = 0
        self._running = False

    def _send(self, sock, msg):
        sock.sendall((msg + "\r\n").encode())

    def _start_data_listener(self):
        self._data_sock = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
        self._data_sock.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        self._data_sock.bind((self.bind_ip, 0))
        self._data_sock.listen(1)
        self._data_port = self._data_sock.getsockname()[1]

    def _pasv_response(self, conn_ip):
        """Build PASV response: (h1,h2,h3,h4,p1,p2)."""
        parts = conn_ip.split(".")
        p1 = self._data_port // 256
        p2 = self._data_port % 256
        return f"227 Entering Passive Mode ({parts[0]},{parts[1]},{parts[2]},{parts[3]},{p1},{p2})"

    def serve_one(self, timeout=120):
        """Accept one control connection, handle it, then return."""
        self._ctrl_sock = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
        self._ctrl_sock.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        self._ctrl_sock.bind((self.bind_ip, self.ctrl_port))
        self._ctrl_sock.listen(1)
        self._ctrl_sock.settimeout(timeout)
        self._running = True

        bytes_sent = 0
        start_time = None
        end_time = None
        error = None

        try:
            conn, addr = self._ctrl_sock.accept()
            info(f"  FTP control connection from {addr}")
            conn.settimeout(timeout)
            self._send(conn, "220 FTP test server ready")

            while self._running:
                try:
                    data = conn.recv(4096)
                except socket.timeout:
                    error = "control connection timeout"
                    break
                if not data:
                    break

                for line in data.decode(errors="replace").split("\r\n"):
                    line = line.strip()
                    if not line:
                        continue
                    cmd = line[:4].upper()

                    if cmd == "USER":
                        self._send(conn, "331 User name okay, need password")
                    elif cmd == "PASS":
                        self._send(conn, "230 User logged in")
                    elif cmd == "PASV":
                        self._start_data_listener()
                        conn_ip = addr[0]
                        self._send(conn, self._pasv_response(conn_ip))
                    elif cmd == "RETR":
                        if self._data_sock is None:
                            self._send(conn, "425 Use PASV first")
                            continue
                        self._send(conn, "150 Opening data connection")
                        data_conn, _ = self._data_sock.accept()
                        start_time = time.monotonic()
                        with open(self.file_path, "rb") as f:
                            while True:
                                chunk = f.read(65536)
                                if not chunk:
                                    break
                                data_conn.sendall(chunk)
                                bytes_sent += len(chunk)
                        end_time = time.monotonic()
                        data_conn.close()
                        self._data_sock.close()
                        self._data_sock = None
                        self._send(conn, "226 Transfer complete")
                    elif cmd == "QUIT":
                        self._send(conn, "221 Bye")
                        self._running = False
                        break
                    else:
                        self._send(conn, "502 Command not implemented")
        except Exception as e:
            error = str(e)
        finally:
            duration = (end_time - start_time) if (start_time and end_time) else 0
            self._running = False
            try: self._ctrl_sock.close()
            except: pass
            if self._data_sock:
                try: self._data_sock.close()
                except: pass

        return {
            "bytes_sent": bytes_sent,
            "duration_s": duration,
            "throughput_mbps": (bytes_sent * 8 / duration / 1e6) if duration > 0 else 0,
            "error": error,
        }


# ─── FTP client ──────────────────────────────────────────────────────────────

def ftp_client_download(server_ip, netns, port=2121, timeout=120,
                        output_file="/tmp/ftp_download.dat"):
    """Use curl to download via FTP from inside a network namespace."""
    url = f"ftp://anonymous:test@{server_ip}:{port}/testfile.dat"
    cmd = ["ip", "netns", "exec", netns,
           "curl", "-v", "-o", output_file,
           "-m", str(timeout),
           url]
    t0 = time.monotonic()
    proc = subprocess.run(cmd, capture_output=True, text=True, timeout=timeout + 10)
    elapsed = time.monotonic() - t0

    # Print curl verbose output for debugging
    if proc.returncode != 0 or True:  # always show for now
        if proc.stderr:
            print(f"  curl stderr: {proc.stderr[:500]}", file=sys.stderr)

    if proc.returncode != 0:
        return {
            "success": False,
            "error": f"curl exit={proc.returncode}: {proc.stderr[:200]}",
            "elapsed_s": elapsed,
        }

    try:
        file_size = os.path.getsize(output_file)
    except OSError:
        file_size = 0

    return {
        "success": file_size > 0,
        "file_size": file_size,
        "elapsed_s": elapsed,
        "throughput_mbps": (file_size * 8 / elapsed / 1e6) if elapsed > 0 and file_size > 0 else 0,
    }


# ─── Main test ───────────────────────────────────────────────────────────────

def run_ftp_test(label, rtt, loss, wan_bw, duration, max_sessions,
                 client_lan, server_lan, client_ns, server_ns,
                 server_ip, tmpdir, extra_gw_args=None, ftp_port=2121):

    wan_gw1 = "perf-wan0"
    wan_gw2 = "perf-wan1"
    test_file_path = str(tmpdir / "ftp_testfile.dat")

    # Generate test file sized to fill the pipe for ~duration seconds.
    # At 20Mbps: 20e6 / 8 = 2.5 MB/s. For 30s: ~75 MB. Add 50% margin.
    testfile_mb = max(10, int(wan_bw * duration / 8 * 1.5))
    _generate_test_file(test_file_path, testfile_mb)

    safe_label = label.replace(' ', '_').replace('/', '_')
    gw1_log = tmpdir / f"gw1_ftp_{safe_label}.log"
    gw2_log = tmpdir / f"gw2_ftp_{safe_label}.log"
    gw1 = Gateway("gw1", str(gw1_log))
    gw2 = Gateway("gw2", str(gw2_log))

    start_results = {}

    def _start_gw1():
        start_results["gw1"] = gw1.start(client_lan, wan_gw1, wan_bw, rtt,
                                         max_sessions, extra_gw_args,
                                         keepalive_timeout=duration*1000+30000)
    def _start_gw2():
        start_results["gw2"] = gw2.start(server_lan, wan_gw2, wan_bw, rtt,
                                         max_sessions, extra_gw_args,
                                         keepalive_timeout=duration*1000+30000)

    t1 = threading.Thread(target=_start_gw1, name="gw1-start")
    t2 = threading.Thread(target=_start_gw2, name="gw2-start")
    t1.start(); t2.start()
    t1.join(); t2.join()

    if not start_results.get("gw1"):
        gw2.stop(); return {"success": False, "error": "gw1 start failed", "throughput_mbps": 0, "file_size_mb": 0, "elapsed_s": 0, "server_bytes_sent": 0, "server_duration_s": 0, "avg_cpu_pct": 0, "avg_rss_mb": 0, "peak_rss_mb": 0, "gw1_log": "", "gw2_log": ""}
    if not start_results.get("gw2"):
        gw1.stop(); return {"success": False, "error": "gw2 start failed", "throughput_mbps": 0, "file_size_mb": 0, "elapsed_s": 0, "server_bytes_sent": 0, "server_duration_s": 0, "avg_cpu_pct": 0, "avg_rss_mb": 0, "peak_rss_mb": 0, "gw1_log": "", "gw2_log": ""}

    # Start FTP server inside the server namespace
    ftp_server_script = str(SCRIPT_DIR / "ftp_server.py")
    server_result = {}

    def _run_ftp_server():
        ns_cmd = ["ip", "netns", "exec", server_ns,
                  "python3", ftp_server_script,
                  test_file_path, str(ftp_port),
                  str(duration + 120)]
        proc = subprocess.run(ns_cmd, capture_output=True, text=True,
                            timeout=duration + 180)
        for line in proc.stdout.splitlines():
            if line.startswith("FTP_DONE"):
                parts = line.split()
                for p in parts[1:]:
                    if p.startswith("bytes="):
                        server_result["bytes_sent"] = int(p.split("=")[1])
                    elif p.startswith("elapsed="):
                        server_result["duration_s"] = float(p.split("=")[1])
            elif line.startswith("FTP_ERROR"):
                server_result["error"] = line
            elif line.startswith("FTP_READY"):
                server_result["ready"] = True
        if "bytes_sent" in server_result:
            b = server_result["bytes_sent"]
            d = server_result["duration_s"]
            server_result["throughput_mbps"] = (b * 8 / d / 1e6) if d > 0 else 0
        if not server_result:
            server_result["error"] = f"no output from FTP server\nstdout={proc.stdout[:500]}\nstderr={proc.stderr[:500]}"

    server_thread = threading.Thread(target=_run_ftp_server, daemon=True)
    server_thread.start()
    time.sleep(0.5)

    # Verify gateway connectivity before FTP
    step("  Checking connectivity through gateways...")
    ping_result = run(["ip", "netns", "exec", client_ns,
                       "ping", "-c", "3", "-W", "5", server_ip],
                      capture=True, timeout=20)
    if ping_result.returncode != 0:
        warn("  Ping failed, FTP may also fail")
    else:
        info("  Ping OK")

    # Resource monitoring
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

    # Run FTP client transfer
    step(f"  FTP download: ftp://{server_ip}:{ftp_port}/testfile.dat ...")
    output_file = str(tmpdir / "ftp_downloaded.dat")
    client_result = ftp_client_download(server_ip, client_ns, port=ftp_port,
                                        timeout=duration + 120,
                                        output_file=output_file)

    stop_sampling.set()
    sampler.join(timeout=2)

    # Wait for server thread
    server_thread.join(timeout=5)

    ftp_svr = server_result  # directly populated by _run_ftp_server
    throughput = client_result.get("throughput_mbps", 0)
    if ftp_svr.get("throughput_mbps", 0) > 0:
        # Use server-side measurement as it's more accurate
        throughput = ftp_svr["throughput_mbps"]

    avg_cpu = round(sum(cpu_samples) / len(cpu_samples), 2) if cpu_samples else 0.0
    avg_rss = round(sum(rss_samples) / len(rss_samples), 2) if rss_samples else 0.0
    peak_rss = round(max(rss_samples), 2) if rss_samples else 0.0

    t1 = threading.Thread(target=gw1.stop, name="gw1-stop")
    t2 = threading.Thread(target=gw2.stop, name="gw2-stop")
    t1.start(); t2.start()
    t1.join(); t2.join()

    gw1_log_text = gw1.read_log() if gw1_log.exists() else ""
    gw2_log_text = gw2.read_log() if gw2_log.exists() else ""

    success = client_result.get("success", False) and throughput > 0
    error_msg = ""
    if not success:
        error_msg = client_result.get("error", "")
        if ftp_svr.get("error"):
            error_msg += f" | server: {ftp_svr['error']}"

    return {
        "success": success,
        "throughput_mbps": throughput,
        "file_size_mb": client_result.get("file_size", 0) / (1024 * 1024),
        "elapsed_s": client_result.get("elapsed_s", 0),
        "server_bytes_sent": ftp_svr.get("bytes_sent", 0),
        "server_duration_s": ftp_svr.get("duration_s", 0),
        "server_error": ftp_svr.get("error", ""),
        "avg_cpu_pct": avg_cpu,
        "avg_rss_mb": avg_rss,
        "peak_rss_mb": peak_rss,
        "error": error_msg,
        "gw1_log": gw1_log_text,
        "gw2_log": gw2_log_text,
    }


def main():
    parser = argparse.ArgumentParser(
        description="FTP performance test over ipacc-ng gateways")
    parser.add_argument("--duration", type=int, default=30,
                        help="Approximate test duration in seconds (default: 30)")
    parser.add_argument("--max-tcp-connections", type=int, default=2,
                        help="max gateway sessions")
    parser.add_argument("--bw", type=int, default=20, help="WAN bandwidth (Mbps)")
    parser.add_argument("--rtt", type=int, default=300, help="Gateway WAN RTT config for TCP tuning (ms)")
    parser.add_argument("--sim-rtt", type=int, default=-1,
                        help="Actual WAN simulation delay (ms), defaults to --rtt if unset")
    parser.add_argument("--loss", type=float, default=0.0, help="WAN loss (pct)")
    parser.add_argument("--jitter", type=int, default=0, help="WAN jitter (ms)")
    parser.add_argument("--cc", type=str, default="bbr",
                        help="Congestion control algorithm (default: bbr)")
    args = parser.parse_args()

    sim_rtt = args.sim_rtt if args.sim_rtt >= 0 else args.rtt
    extra_gw_args = ["--cc-algo", args.cc]

    header(f"FTP Performance Test: gw-RTT={args.rtt}ms sim-RTT={sim_rtt}ms BW={args.bw}Mbps, "
           f"loss={args.loss}%, jitter={args.jitter}ms, "
           f"duration~{args.duration}s, cc={args.cc}")

    cleanup_previous()

    (client_ns, server_ns, client_lan, server_lan,
     client_peer, server_peer, client_ip, server_ip,
     wan_gw1, wan_gw2) = setup_network(args.bw, sim_rtt, args.loss, args.jitter)

    tmpdir = Path(f"/tmp/ftp_perf_test_{os.getpid()}")
    tmpdir.mkdir(parents=True, exist_ok=True)

    label = f"FTP-RTT{args.rtt}-BW{args.bw}"
    step(f"Running test: {label} (target duration ~{args.duration}s)...")

    result = run_ftp_test(
        label=label, rtt=args.rtt, loss=args.loss,
        wan_bw=args.bw, duration=args.duration,
        max_sessions=args.max_tcp_connections,
        client_lan=client_lan, server_lan=server_lan,
        client_ns=client_ns, server_ns=server_ns,
        server_ip=server_ip, tmpdir=tmpdir,
        extra_gw_args=extra_gw_args,
    )

    header("Results")
    efficiency = result["throughput_mbps"] / args.bw * 100 if result["success"] else 0

    status_color = GREEN if result["success"] else RED
    status_text = "PASS" if result["success"] else "FAIL"
    print(f"  {'Status:':<22} {status_color}{status_text}{NC}")
    print(f"  {'Throughput:':<22} {result['throughput_mbps']:.2f} Mbps  ({efficiency:.1f}% of {args.bw}Mbps)")
    print(f"  {'File transferred:':<22} {result['file_size_mb']:.1f} MB in {result['elapsed_s']:.1f}s")
    print(f"  {'CPU (avg):':<22} {result['avg_cpu_pct']:.1f}%")
    print(f"  {'RSS (avg / peak):':<22} {result['avg_rss_mb']:.1f}MB / {result['peak_rss_mb']:.1f}MB")

    if result["error"]:
        warn(f"Error: {result['error']}")
    if result.get("server_error"):
        warn(f"FTP Server: {result['server_error']}")

    # Print key log lines
    for gw_name, gw_log in [("gw1", result["gw1_log"]), ("gw2", result["gw2_log"])]:
        if gw_log:
            for line in gw_log.splitlines():
                if any(kw in line for kw in ["BDP", "buffer", "rmem", "wmem",
                                              "initcwnd", "sessions", "throughput",
                                              "bytes", "error", "ERROR", "WARN",
                                              "Sent:", "Dropped:", "Q Depth:",
                                              "pacing:", "Pacing", "EAGAIN",
                                              "tcp_q=", "burst="]):
                    print(f"  [{gw_name}] {line.strip()[:120]}")

    if efficiency < 90 and result["success"]:
        print(f"\n{BOLD}{YELLOW}*** Performance below 90% target ({efficiency:.1f}%) ***{NC}")
        print(f"  Full gateway logs in {tmpdir}/")

    teardown_wan()
    cleanup_previous()

    # Keep tmpdir for inspection
    info(f"Logs and test files preserved in {tmpdir}/")
    return 0 if efficiency >= 70 else 1


if __name__ == "__main__":
    sys.exit(main())
