#!/usr/bin/env python3
"""
FTP directory mirror reliability test for ipacc-ng gateway pair.

Mirrors /home/milo/workspace/linux-stable through the gateway pair
over a lossy WAN link, cycling connect/transfer/disconnect/reconnect.
Tests gateway reliability under repeated FTP sessions with many TCP
connections (control + parallel data connections via lftp mirror).

Usage:
  sudo ./ftp_mirror_test.py --cycles 5 --bw 100 --rtt 500 --loss 5 --jitter 15
"""

import os, sys, time, argparse, subprocess, threading, tempfile, shutil
from pathlib import Path

SD = Path(__file__).resolve().parent
IP = SD.parent / "ipacc-ng" / "ipacc-ng"
WS = SD / "fixtures" / "wan_sim.sh"
SRC_DIR = "/home/milo/workspace/linux-stable"


def run(cmd, **kw):
    kw["text"] = True
    return subprocess.run(cmd,
                          stdout=subprocess.DEVNULL,
                          stderr=subprocess.DEVNULL, **kw)


def run_out(cmd, timeout=None):
    """Run and capture stdout."""
    return subprocess.run(cmd, capture_output=True, text=True,
                          timeout=timeout)


I = lambda m: print(f"\033[0;32m[INFO]\033[0m {m}")
W = lambda m: print(f"\033[1;33m[WARN]\033[0m {m}")
E = lambda m: print(f"\033[0;31m[ERROR]\033[0m {m}")
H = lambda m: print(f"\n{'=' * 60}\n  {m}\n{'=' * 60}\n")


def cleanup():
    for s in ["TERM", "KILL"]:
        run(["pkill", f"-{s}", "ipacc-ng"])
        run(["pkill", f"-{s}", "-f", "mini_ftpd.py"])
        run(["pkill", f"-{s}", "lftp"])
    time.sleep(0.5)
    for n in ["fm_c", "fm_s"]:
        run(["ip", "netns", "del", n])
    for d in ["fm-v0", "fm-v1", "fm-v0p", "fm-v1p", "fm-w0", "fm-w1"]:
        run(["ip", "link", "del", d])


def setup_network(bw, rtt, loss, jitter):
    cn = "fm_c"
    sn = "fm_s"
    lan0 = "fm-v0"
    lan1 = "fm-v1"
    peer0 = "fm-v0p"
    peer1 = "fm-v1p"
    wan0 = "fm-w0"
    wan1 = "fm-w1"
    ci = "10.252.0.1"
    si = "10.252.0.2"

    for ns in [cn, sn]:
        run(["ip", "netns", "add", ns])
        run(["ip", "netns", "exec", ns, "ip", "link", "set", "lo", "up"])
    for lan, peer in [(lan0, peer0), (lan1, peer1)]:
        run(["ip", "link", "add", lan, "type", "veth", "peer", "name", peer])
        run(["ip", "link", "set", lan, "up"])
        run(["ethtool", "-K", peer, "tx", "off"])
    run(["ip", "link", "set", peer0, "netns", cn])
    run(["ip", "link", "set", peer1, "netns", sn])
    run(["ip", "netns", "exec", cn,
         "ip", "addr", "add", ci + "/24", "dev", peer0])
    run(["ip", "netns", "exec", cn,
         "ip", "link", "set", peer0, "up"])
    run(["ip", "netns", "exec", sn,
         "ip", "addr", "add", si + "/24", "dev", peer1])
    run(["ip", "netns", "exec", sn,
         "ip", "link", "set", peer1, "up"])
    run(["ip", "link", "add", wan0, "type", "veth", "peer", "name", wan1])
    run(["ip", "link", "set", wan0, "up"])
    run(["ip", "link", "set", wan1, "up"])
    run(["ethtool", "-K", wan0, "tx", "off"])
    run(["ethtool", "-K", wan1, "tx", "off"])
    for i in (wan0, wan1):
        run([str(WS), "setup", i, str(bw), str(rtt),
             str(loss), str(jitter)])
    return (cn, sn, lan0, lan1, ci, si, wan0, wan1)


def teardown_wan():
    for i in ("fm-w0", "fm-w1"):
        run([str(WS), "teardown", i])


def write_gw_conf(path, lan, wan, bw, rtt, log):
    with open(path, "w") as f:
        f.write(f"lan = {lan}\n")
        f.write(f"wan = {wan}\n")
        f.write(f"io_mode = rawsock\n")
        f.write(f"wan_bandwidth = {bw}\n")
        f.write(f"wan_rtt = {rtt}\n")
        f.write(f"log_level = info\n")
        f.write(f"log_file = {log}\n")
        f.write(f"max_tcp_connections = 256\n")
        f.write(f"keepalive_timeout = 86400000\n")  # 24h — prevent idle control connection timeout during large mirrors


class GW:
    def __init__(self, cfg):
        self.cfg = cfg
        self.p = None

    def start(self):
        self.p = subprocess.Popen(
            [str(IP), "-f", self.cfg],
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
                try:
                    tail = Path(lf).read_text()[-2000:]
                except Exception:
                    tail = "(cannot read log)"
                E(f"gw died during init. Log tail:\n{tail}")
                return False
            try:
                if "initialized successfully" in Path(lf).read_text():
                    return True
            except Exception:
                pass
            time.sleep(0.2)
        E("gw init timeout")
        return False

    def stop(self):
        if self.p:
            try:
                self.p.terminate()
            except Exception:
                pass
            try:
                self.p.wait(timeout=3)
            except subprocess.TimeoutExpired:
                self.p.kill()
                self.p.wait()


def start_ftpd(sn, server_ip, port, src_dir):
    """Start mini_ftpd.py in the server namespace, returns Popen handle."""
    ftpd_script = str(SD / "mini_ftpd.py")
    proc = subprocess.Popen(
        ["ip", "netns", "exec", sn, "python3", ftpd_script,
         src_dir, str(port), server_ip],
        stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    time.sleep(1)
    if proc.poll() is not None:
        return None
    I(f"  FTP server ready on port {port}")
    return proc


def run_lftp_mirror(client_ns, server_ip, port, local_dir, exclude_list,
                    timeout_s=1800):
    """Run lftp mirror from client namespace. Returns (success, elapsed, output)."""
    lftp_cmds = (
        "set net:max-retries 5; "
        "set net:timeout 30; "
        "set net:reconnect-interval-base 10; "
        "set ftp:passive-mode on; "
    )
    # Build exclude args
    exc_args = " ".join(f"--exclude {e}" for e in exclude_list)
    mirror_cmd = f"mirror --parallel=1 --verbose --no-perms {exc_args} / {local_dir}/"

    full_cmd = f"{lftp_cmds} {mirror_cmd} quit"
    t0 = time.monotonic()
    proc = subprocess.run(
        ["ip", "netns", "exec", client_ns, "lftp",
         "-e", full_cmd, f"ftp://{server_ip}:{port}/"],
        capture_output=True, text=True, timeout=timeout_s)
    elapsed = time.monotonic() - t0

    success = proc.returncode == 0
    return success, elapsed, proc.stdout, proc.stderr


def count_downloaded(local_dir):
    """Count files and total size in downloaded directory."""
    file_count = 0
    total_bytes = 0
    for root, dirs, files in os.walk(local_dir):
        for fn in files:
            try:
                total_bytes += os.path.getsize(os.path.join(root, fn))
                file_count += 1
            except OSError:
                pass
    return file_count, total_bytes


def main():
    ap = argparse.ArgumentParser(
        description="FTP directory mirror reliability test")
    ap.add_argument("--bw", type=int, default=100, help="WAN bandwidth (Mbps)")
    ap.add_argument("--rtt", type=int, default=500, help="WAN RTT (ms)")
    ap.add_argument("--loss", type=float, default=5.0, help="WAN loss (pct)")
    ap.add_argument("--jitter", type=int, default=15, help="WAN jitter (ms)")
    ap.add_argument("--cycles", type=int, default=5,
                    help="Number of mirror cycles")
    ap.add_argument("--pause", type=float, default=3.0,
                    help="Pause between cycles (s)")
    ap.add_argument("--exclude", action="append", default=[".git"],
                    help="Directories to exclude from mirror (repeatable)")
    ap.add_argument("--src-dir", default=SRC_DIR,
                    help="Source directory to mirror")
    ap.add_argument("--timeout", type=int, default=3600,
                    help="Per-cycle mirror timeout (s)")
    args = ap.parse_args()

    # Ensure .git is always excluded
    if ".git" not in args.exclude:
        args.exclude.append(".git")

    H(f"FTP Mirror Reliability: RTT={args.rtt}ms Loss={args.loss}% "
      f"Jitter={args.jitter}ms BW={args.bw}Mbps Cycles={args.cycles}")
    I(f"Source: {args.src_dir}")
    I(f"Excluding: {args.exclude}")

    if not Path(args.src_dir).is_dir():
        E(f"Source directory not found: {args.src_dir}")
        return 1

    if not IP.exists():
        E(f"ipacc-ng binary not found: {IP}")
        return 1

    cleanup()
    cn, sn, cl, sl, ci, si, w0, w1 = setup_network(
        args.bw, args.rtt, args.loss, args.jitter)

    td = tempfile.mkdtemp(prefix="fmr_")
    c1 = os.path.join(td, "g1.conf")
    c2 = os.path.join(td, "g2.conf")
    l1 = os.path.join(td, "g1.log")
    l2 = os.path.join(td, "g2.log")
    write_gw_conf(c1, cl, w0, args.bw, args.rtt, l1)
    write_gw_conf(c2, sl, w1, args.bw, args.rtt, l2)
    g1 = GW(c1)
    g2 = GW(c2)

    I("Starting gateways...")
    ok = {}

    def _1():
        ok["g1"] = g1.start()

    def _2():
        ok["g2"] = g2.start()

    t1 = threading.Thread(target=_1)
    t2 = threading.Thread(target=_2)
    t1.start()
    t2.start()
    t1.join()
    t2.join()
    if not ok.get("g1"):
        E("gw1 failed to start")
        g2.stop()
        return 1
    if not ok.get("g2"):
        E("gw2 failed to start")
        g1.stop()
        return 1
    I("Both gateways ready")

    # Verify connectivity
    I("Verifying connectivity...")
    time.sleep(2)
    pr = subprocess.run(
        ["ip", "netns", "exec", cn, "ping", "-c", "3", "-W", "5", si],
        capture_output=True, text=True, timeout=20)
    if pr.returncode != 0:
        W(f"Initial ping failed: rc={pr.returncode}")
    else:
        I("Ping OK")

    # Prepare client download dir
    dl_base = os.path.join(td, "mirrored")

    sc = 0
    fc = 0
    cs = 0
    ftp_port = 2121  # base port, increment each cycle

    for cy in range(1, args.cycles + 1):
        H(f"Cycle {cy}/{args.cycles}")

        # Start ftpd
        port = ftp_port + cy - 1
        I(f"Starting FTP server on port {port}...")
        ftpd_proc = start_ftpd(sn, si, port, args.src_dir)

        if ftpd_proc is None:
            E(f"FTP server failed to start (cycle {cy})")
            fc += 1
            cs += 1
            if cs >= 3:
                E("Too many consecutive failures, stopping")
                break
            time.sleep(args.pause)
            continue

        # Run lftp mirror
        dl_dir = os.path.join(dl_base, f"cycle{cy}")
        os.makedirs(dl_dir, exist_ok=True)
        I(f"Mirroring {args.src_dir} -> {dl_dir} ...")
        try:
            ok_mirror, elapsed, stdout, stderr = run_lftp_mirror(
                cn, si, port, dl_dir, args.exclude, args.timeout)
        except subprocess.TimeoutExpired:
            E(f"lftp mirror timed out after {args.timeout}s (cycle {cy})")
            ok_mirror = False
            elapsed = args.timeout
            stdout = stderr = ""

        # Count what was downloaded
        n_files, n_bytes = count_downloaded(dl_dir)
        n_mb = n_bytes / (1024 * 1024)

        # Stop ftpd
        try:
            ftpd_proc.terminate()
        except Exception:
            pass
        try:
            ftpd_proc.wait(timeout=3)
        except subprocess.TimeoutExpired:
            ftpd_proc.kill()
            ftpd_proc.wait()

        if ok_mirror:
            sc += 1
            cs = 0
            I(f"Cycle {cy}: OK  files={n_files}  size={n_mb:.1f}MB  "
              f"elapsed={elapsed:.0f}s  "
              f"throughput={(n_bytes*8/elapsed/1e6):.2f}Mbps")
        else:
            fc += 1
            cs += 1
            W(f"Cycle {cy}: FAIL  consecutive_fails={cs}  "
              f"reason={'timeout' if elapsed>=args.timeout else 'lftp error'}")
            if stderr:
                # Show last few lines of lftp stderr
                for ln in stderr.strip().splitlines()[-5:]:
                    W(f"  lftp: {ln.strip()[:200]}")

        # Check gateways
        if g1.p.poll() is not None:
            E("gw1 died!")
            break
        if g2.p.poll() is not None:
            E("gw2 died!")
            break
        if cs >= 3:
            E("Too many consecutive failures, stopping")
            break

        # Clean up downloaded files for next cycle (keep base dir)
        shutil.rmtree(dl_dir, ignore_errors=True)

        time.sleep(args.pause)

    H(f"Summary: {sc}/{args.cycles} OK, {fc} failed")
    if g1.p.poll() is None and g2.p.poll() is None:
        I("Both gateways still running")
    else:
        W("One or both gateways exited during test")

    g1.stop()
    g2.stop()
    teardown_wan()
    cleanup()
    I(f"Logs preserved in {td}/")
    return 0 if fc == 0 else 1


if __name__ == "__main__":
    sys.exit(main())
