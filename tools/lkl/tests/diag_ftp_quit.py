#!/usr/bin/env python3
"""
Diagnose FTP QUIT/221 stall through ipacc-ng gateway.

Creates a small test directory, runs lftp -e mirror, captures every TCP
packet on all 4 gateway interfaces, then reports where the QUIT/221
exchange stalls.
"""
import os, sys, time, subprocess, tempfile, shutil, signal
from pathlib import Path

SD = Path(__file__).resolve().parent
IP = SD.parent / "ipacc-ng" / "ipacc-ng"
WS = SD / "fixtures" / "wan_sim.sh"

GREEN = "\033[0;32m"; RED = "\033[0;31m"; YELLOW = "\033[1;33m"
BLUE = "\033[0;34m"; NC = "\033[0m"

def run(cmd, **kw):
    kw.setdefault("stdout", subprocess.DEVNULL)
    kw.setdefault("stderr", subprocess.DEVNULL)
    kw["text"] = True
    return subprocess.run(cmd, **kw)

I = lambda m: print(f"{GREEN}[INFO]{NC} {m}")
H = lambda m: print(f"\n{BLUE}{'='*60}{NC}\n  {m}\n{BLUE}{'='*60}{NC}")


def cleanup():
    for s in ["TERM", "KILL"]:
        run(["pkill", f"-{s}", "ipacc-ng"])
        run(["pkill", f"-{s}", "mini_ftpd"])
        run(["pkill", f"-{s}", "lftp"])
        run(["pkill", f"-{s}", "tcpdump"])
    time.sleep(0.5)
    for ns in ["dg_c", "dg_s"]:
        run(["ip", "netns", "del", ns])
    for dev in ["dg-v0", "dg-v1", "dg-v0p", "dg-v1p", "dg-w0", "dg-w1"]:
        run(["ip", "link", "del", dev])


def setup_network(rtt_ms, loss_pct, jitter_ms):
    bw = 100
    for ns in ["dg_c", "dg_s"]:
        run(["ip", "netns", "add", ns])
        run(["ip", "netns", "exec", ns, "ip", "link", "set", "lo", "up"])
    for lan, peer in [("dg-v0", "dg-v0p"), ("dg-v1", "dg-v1p")]:
        run(["ip", "link", "add", lan, "type", "veth", "peer", "name", peer])
        run(["ip", "link", "set", lan, "up"])
        run(["ethtool", "-K", peer, "tx", "off"])
    run(["ip", "link", "set", "dg-v0p", "netns", "dg_c"])
    run(["ip", "link", "set", "dg-v1p", "netns", "dg_s"])
    run(["ip", "netns", "exec", "dg_c", "ip", "addr", "add", "10.253.0.1/24", "dev", "dg-v0p"])
    run(["ip", "netns", "exec", "dg_c", "ip", "link", "set", "dg-v0p", "up"])
    run(["ip", "netns", "exec", "dg_s", "ip", "addr", "add", "10.253.0.2/24", "dev", "dg-v1p"])
    run(["ip", "netns", "exec", "dg_s", "ip", "link", "set", "dg-v1p", "up"])
    run(["ip", "link", "add", "dg-w0", "type", "veth", "peer", "name", "dg-w1"])
    run(["ip", "link", "set", "dg-w0", "up"])
    run(["ip", "link", "set", "dg-w1", "up"])
    run(["ethtool", "-K", "dg-w0", "tx", "off"])
    run(["ethtool", "-K", "dg-w1", "tx", "off"])
    for iface in ("dg-w0", "dg-w1"):
        run([str(WS), "setup", iface, str(bw), str(rtt_ms),
             str(loss_pct), str(jitter_ms)])
    return "dg_c", "dg_s", "dg-v0", "dg-v1", "10.253.0.1", "10.253.0.2", "dg-w0", "dg-w1"


def write_gw_conf(path, lan, wan, bw, rtt, log, keepalive_ms):
    with open(path, "w") as f:
        f.write(f"lan = {lan}\nwan = {wan}\nio_mode = rawsock\n")
        f.write(f"wan_bandwidth = {bw}\nwan_rtt = {rtt}\n")
        f.write(f"log_level = debug\nlog_file = {log}\n")
        f.write(f"max_tcp_connections = 64\n")
        f.write(f"keepalive_timeout = {keepalive_ms}\n")


class Gateway:
    def __init__(self, cfg):
        self.cfg = cfg
        self.p = None
    def start(self):
        self.p = subprocess.Popen([str(IP), "-f", self.cfg],
                                  stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        return self._wait()
    def _wait(self, timeout=60):
        lf = None
        with open(self.cfg) as f:
            for ln in f:
                if ln.startswith("log_file"):
                    lf = ln.split("=")[1].strip()
        if not lf:
            return True
        dl = time.monotonic() + timeout
        while time.monotonic() < dl:
            if self.p.poll() is not None:
                return False
            try:
                if "initialized successfully" in Path(lf).read_text():
                    return True
            except:
                pass
            time.sleep(0.2)
        return False
    def stop(self):
        if self.p:
            try: self.p.terminate()
            except: pass
            try: self.p.wait(timeout=3)
            except: self.p.kill(); self.p.wait()


def main():
    td = tempfile.mkdtemp(prefix="dg_")
    test_dir = os.path.join(td, "ftp_root")
    os.makedirs(test_dir, exist_ok=True)
    # Create test files
    num_files = int(sys.argv[1]) if len(sys.argv) > 1 else 100
    for i in range(num_files):
        with open(os.path.join(test_dir, f"file{i:04d}.txt"), "w") as f:
            f.write(f"content of file {i}\n" * 100)  # ~2KB each
    for i in range(5):
        subdir = os.path.join(test_dir, f"dir{i}")
        os.makedirs(subdir, exist_ok=True)
        for j in range(2):
            with open(os.path.join(subdir, f"f{j}.txt"), "w") as f:
                f.write(f"subdir file {i}/{j}\n" * 50)

    # WAN params
    rtt = 500; loss = 5.0; jitter = 15
    keepalive_ms = 120000  # 2 min — short enough to trigger but long enough to download

    H("Diag: FTP QUIT/221 stall through gateway")
    I(f"WAN: RTT={rtt}ms Loss={loss}% Jitter={jitter}% Keepalive={keepalive_ms}ms")
    I(f"Test dir: {test_dir}")

    cleanup()
    cn, sn, cl, sl, ci, si, w0, w1 = setup_network(rtt, loss, jitter)

    c1 = os.path.join(td, "g1.conf"); c2 = os.path.join(td, "g2.conf")
    l1 = os.path.join(td, "g1.log"); l2 = os.path.join(td, "g2.log")
    write_gw_conf(c1, cl, w0, 100, rtt, l1, keepalive_ms)
    write_gw_conf(c2, sl, w1, 100, rtt, l2, keepalive_ms)
    g1 = Gateway(c1); g2 = Gateway(c2)

    I("Starting gateways...")
    g1.start(); g2.start()
    I("Gateways ready")

    # Start tcpdump on all 4 interfaces
    pcaps = {}
    for label, iface in [("lan1", cl), ("wan1", w0), ("wan2", w1), ("lan2", sl)]:
        pcap = os.path.join(td, f"{label}.pcap")
        pcaps[label] = pcap
        subprocess.Popen(
            ["tcpdump", "-i", iface, "-w", pcap, "-s", "0", "tcp"],
            stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)

    time.sleep(0.5)

    # Start mini_ftpd
    ftpd_script = str(SD / "mini_ftpd.py")
    ftpd = subprocess.Popen(
        ["ip", "netns", "exec", sn, "python3", ftpd_script,
         test_dir, "2121", si],
        stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    time.sleep(1)
    I("mini_ftpd started")

    # Run lftp mirror with -e (interactive mode, the problematic one)
    dl_dir = os.path.join(td, "mirrored")
    os.makedirs(dl_dir, exist_ok=True)
    I("Running lftp -e mirror (interactive mode)...")
    lftp_start = time.monotonic()
    proc = subprocess.run(
        ["ip", "netns", "exec", cn, "lftp",
         "-e", "set net:timeout 30; set ftp:passive-mode on; "
         f"mirror --verbose / {dl_dir}/; quit",
         f"ftp://{si}:2121/"],
        capture_output=True, text=True, timeout=180)
    lftp_elapsed = time.monotonic() - lftp_start

    I(f"lftp exited: rc={proc.returncode} elapsed={lftp_elapsed:.1f}s")
    if proc.stdout:
        print("lftp stdout:")
        for ln in proc.stdout.strip().splitlines()[-10:]:
            print(f"  {ln}")
    if proc.stderr:
        print("lftp stderr:")
        for ln in proc.stderr.strip().splitlines()[-5:]:
            print(f"  {ln}")

    # Kill everything
    ftpd.terminate(); ftpd.wait(timeout=3)
    time.sleep(0.5)
    g1.stop(); g2.stop()
    run(["pkill", "-TERM", "tcpdump"]); time.sleep(1)
    run(["pkill", "-KILL", "tcpdump"])

    # Analyze pcaps
    H("Packet Trace Analysis")
    for label in ["lan1", "wan1", "wan2", "lan2"]:
        pcap = pcaps[label]
        r = subprocess.run(
            ["tcpdump", "-r", pcap, "-nn", "-A", "2>/dev/null"],
            capture_output=True, text=True)
        has_quit = "QUIT" in r.stdout
        has_221 = "221" in r.stdout
        fin_count = r.stdout.count("Flags [F")
        rst_count = r.stdout.count("Flags [R")
        pkt_count = len([l for l in r.stdout.splitlines() if l and l[0].isdigit()])
        print(f"  {label}: {pkt_count} pkts  QUIT={'YES' if has_quit else 'NO'}  221={'YES' if has_221 else 'NO'}  FIN={fin_count}  RST={rst_count}")

    # Gateway stats
    H("Gateway Debug Log (QUIT/221/session/timeout)")
    for name, logf in [("gw1", l1), ("gw2", l2)]:
        try:
            log_text = Path(logf).read_text()
        except:
            continue
        for kw in ["QUIT", "221", "timeout", "keepalive", "session", "close", "FIN", "RST",
                   "proxy_accept", "shutting", "Active Sessions"]:
            for ln in log_text.splitlines():
                if kw.lower() in ln.lower():
                    print(f"  [{name}] {ln.strip()[:200]}")

    I(f"Full pcaps + logs in {td}/")

if __name__ == "__main__":
    try:
        main()
    finally:
        cleanup()
