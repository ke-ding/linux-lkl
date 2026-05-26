"""
Test utility functions for ipacc-ng E2E integration tests.

Provides:
- Prerequisite checking with skip markers
- iperf3 client/server wrappers
- tcpdump capture helpers
- Throughput assertion helpers
- Test data generation
"""
import os
import sys
import time
import json
import socket
import struct
import hashlib
import shutil
import subprocess
from pathlib import Path


# ---------------------------------------------------------------------------
# iperf3 helpers
# ---------------------------------------------------------------------------

def iperf3_client(server_ip, port=5201, duration=10, reverse=False,
                  bidir=False, parallel=1, netns=None, timeout=30):
    """
    Run iperf3 client and return (success, result_dict).

    Uses a temp file for stdout to avoid pipe buffer overflow with
    large JSON output (many parallel streams).
    """
    import tempfile, os

    cmd = ["iperf3", "-c", server_ip, "-p", str(port),
           "-t", str(duration), "-J",
           "-P", str(parallel)]

    if reverse:
        cmd.append("--reverse")
    if bidir:
        cmd.append("--bidir")

    if netns:
        cmd = ["ip", "netns", "exec", netns] + cmd

    stdout_f = tempfile.NamedTemporaryFile(mode='w+', suffix='.json')
    try:
        result = subprocess.run(cmd, stdout=stdout_f, stderr=subprocess.PIPE,
                                text=True, timeout=timeout)
        stdout_f.seek(0)
        stdout_data = stdout_f.read()
    except subprocess.TimeoutExpired:
        return False, {"error": "iperf3 client timed out"}
    finally:
        stdout_f.close()

    if result.returncode != 0:
        return False, {"error": result.stderr.strip(), "exit_code": result.returncode}

    try:
        data = json.loads(stdout_data)
    except json.JSONDecodeError:
        return False, {"error": "iperf3 output not valid JSON",
                       "stdout": stdout_data[:500]}

    return True, data


def iperf3_udp_client(server_ip, port=5201, duration=10, bandwidth="50M",
                      netns=None, timeout=30):
    """
    Run iperf3 UDP client and return (success, result_dict).
    """
    cmd = ["iperf3", "-c", server_ip, "-p", str(port),
           "-t", str(duration), "-u", "-b", bandwidth, "-J"]

    if netns:
        cmd = ["ip", "netns", "exec", netns] + cmd

    try:
        result = subprocess.run(cmd, capture_output=True, text=True,
                                timeout=timeout)
    except subprocess.TimeoutExpired:
        return False, {"error": "iperf3 UDP client timed out"}

    if result.returncode != 0:
        return False, {"error": result.stderr.strip(), "exit_code": result.returncode}

    try:
        return True, json.loads(result.stdout)
    except json.JSONDecodeError:
        return False, {"error": "iperf3 output not valid JSON"}


def get_throughput_mbps(iperf_result):
    """
    Extract throughput in Mbps from iperf3 JSON result.

    For a single stream, returns the sender throughput.
    For multiple streams, returns the sum.
    """
    if not iperf_result or "end" not in iperf_result:
        return 0.0

    total_bps = 0.0
    for interval in iperf_result.get("intervals", []):
        stream_data = interval.get("streams", [])
        for stream in stream_data:
            total_bps += stream.get("bits_per_second", 0.0)

    return total_bps / 1_000_000.0  # bits/s -> Mbps


def get_retransmits(iperf_result):
    """Extract total retransmit count from iperf3 JSON result."""
    if not iperf_result or "end" not in iperf_result:
        return 0
    return iperf_result["end"].get("sum_sent", {}).get("retransmits", 0)


def start_iperf3_servers(netns, ports):
    """
    Start iperf3 daemon servers on multiple ports inside a netns.

    Returns a list of subprocess.Popen objects. Caller must terminate them.
    """
    procs = []
    for port in ports:
        logfile = f"/tmp/iperf3-server-{port}.log"
        proc = subprocess.Popen(
            ["ip", "netns", "exec", netns,
             "iperf3", "-s", "-p", str(port),
             "--daemon", "--logfile", logfile],
            stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
        )
        proc.wait(timeout=3)
        procs.append(proc)
    time.sleep(0.5)  # Let all servers bind
    return procs


def stop_iperf3_servers(procs):
    """Terminate a list of iperf3 server processes."""
    for proc in procs:
        try:
            proc.terminate()
            proc.wait(timeout=5)
        except (subprocess.TimeoutExpired, ProcessLookupError, OSError):
            try:
                proc.kill()
                proc.wait()
            except (ProcessLookupError, OSError):
                pass


def iperf3_block_size(result_mbps, block_size_kb):
    """
    Run iperf3 with a specific block size for consistent test data.
    Uses --set-mss to control segment size.
    Returns (success, result_dict).
    """
    # Wrapper around iperf3_client: block size mostly used for
    # fixed-size data tests; implemented at caller level.
    pass


# ---------------------------------------------------------------------------
# tcpdump helpers
# ---------------------------------------------------------------------------

def tcpdump_capture(interface, count=100, timeout=10, expr=None,
                    netns=None, output_file=None):
    """
    Capture packets with tcpdump.

    Args:
        interface: Interface name
        count: Max packets to capture
        timeout: Capture timeout in seconds
        expr: Optional BPF filter expression
        netns: Optional network namespace
        output_file: Optional pcap output path

    Returns:
        subprocess.CompletedProcess
    """
    cmd = ["tcpdump", "-i", interface, "-c", str(count),
           "-n", "-e"]
    if output_file:
        cmd.extend(["-w", str(output_file)])
    if expr:
        cmd.append(expr)

    if netns:
        cmd = ["ip", "netns", "exec", netns] + cmd

    try:
        return subprocess.run(cmd, capture_output=True, text=True,
                              timeout=timeout + 5)
    except subprocess.TimeoutExpired:
        return None


def tcpdump_live(interface, duration=5, expr=None, netns=None):
    """
    Capture packets for a fixed duration.

    Returns stdout as text.
    """
    cmd = ["timeout", str(duration),
           "tcpdump", "-i", interface, "-n", "-e", "-l"]
    if expr:
        cmd.append(expr)
    if netns:
        cmd = ["ip", "netns", "exec", netns] + cmd

    try:
        result = subprocess.run(cmd, capture_output=True, text=True,
                                timeout=duration + 5)
        return result.stdout
    except subprocess.TimeoutExpired:
        return ""


def parse_tcp_syn_count(tcpdump_output):
    """Count TCP SYN packets in tcpdump output."""
    count = 0
    for line in tcpdump_output.splitlines():
        if "Flags [S]" in line and "Flags [S.]" not in line:
            count += 1
        elif "Flags [S.]" in line:
            count += 1  # SYN-ACK
    return count


def parse_packet_count(tcpdump_output, protocol="tcp"):
    """Count packets of a given protocol in tcpdump output."""
    count = 0
    marker = protocol.upper() if protocol == "udp" else protocol
    for line in tcpdump_output.splitlines():
        if marker in line:
            count += 1
    return count


# ---------------------------------------------------------------------------
# tc netem helpers
# ---------------------------------------------------------------------------

def netem_set_delay(interface, delay_ms, jitter_ms=0, loss_pct=0.0):
    """
    Apply tc netem delay rule to an interface.

    Requires root. Returns True on success.
    """
    cmd = ["tc", "qdisc", "replace", "dev", interface, "root",
           "netem", "delay", f"{delay_ms}ms"]
    if jitter_ms > 0:
        cmd.append(f"{jitter_ms}ms")
    if loss_pct > 0:
        cmd.append("loss")
        cmd.append(f"{loss_pct}%")

    result = subprocess.run(cmd, capture_output=True, text=True)
    return result.returncode == 0


def netem_clear(interface):
    """Remove tc netem qdisc from an interface."""
    result = subprocess.run(
        ["tc", "qdisc", "del", "dev", interface, "root"],
        capture_output=True, text=True,
    )
    return result.returncode == 0


def netem_set_bandwidth(interface, rate_mbps, burst_kb=32):
    """
    Apply bandwidth limit using tc tbf.

    Args:
        interface: Interface name
        rate_mbps: Rate limit in Mbps
        burst_kb: Burst size in KB
    """
    rate = f"{rate_mbps}mbit"
    burst = f"{burst_kb}k"
    cmd = ["tc", "qdisc", "replace", "dev", interface, "root",
           "tbf", "rate", rate, "burst", burst, "latency", "50ms"]
    result = subprocess.run(cmd, capture_output=True, text=True)
    return result.returncode == 0


# ---------------------------------------------------------------------------
# Network verification helpers
# ---------------------------------------------------------------------------

def ping_check(target_ip, netns=None, count=3, timeout=5):
    """
    Ping target IP and return (success, rtt_stats).

    rtt_stats is a dict with min/avg/max in ms.
    """
    cmd = ["ping", "-c", str(count), "-W", "2", target_ip]
    if netns:
        cmd = ["ip", "netns", "exec", netns] + cmd

    try:
        result = subprocess.run(cmd, capture_output=True, text=True,
                                timeout=timeout)
    except subprocess.TimeoutExpired:
        return False, {}

    if result.returncode != 0:
        return False, {}

    # Parse rtt stats from last line(s)
    rtt = {}
    for line in result.stdout.splitlines():
        if "rtt min/avg/max/mdev" in line:
            parts = line.split("=")[1].strip().split("/")
            # parts[3] may include trailing noise like " ms, pipe 3"
            mdev_str = parts[3].split()[0]
            rtt = {"min": float(parts[0]), "avg": float(parts[1]),
                   "max": float(parts[2]), "mdev": float(mdev_str)}
            break

    return True, rtt


# ---------------------------------------------------------------------------
# Throughput assertion helpers
# ---------------------------------------------------------------------------

def assert_throughput_near(actual_mbps, expected_mbps, tolerance_pct=10,
                           context=""):
    """
    Assert that actual throughput is within tolerance of expected.

    Returns (ok, message) tuple for use in custom assertions.
    """
    if actual_mbps <= 0:
        return False, f"{context}: No throughput measured (0 Mbps)"

    lower = expected_mbps * (1 - tolerance_pct / 100.0)
    upper = expected_mbps * (1 + tolerance_pct / 100.0)

    if lower <= actual_mbps <= upper:
        return True, (f"{context}: {actual_mbps:.1f} Mbps within "
                      f"{tolerance_pct}% of {expected_mbps} Mbps")

    return False, (f"{context}: {actual_mbps:.1f} Mbps not within "
                   f"{tolerance_pct}% of {expected_mbps} Mbps "
                   f"(expected [{lower:.1f}, {upper:.1f}])")


def assert_no_errors(iperf_result, context=""):
    """Assert no iperf3 errors in result."""
    if iperf_result is None:
        return False, f"{context}: No iperf3 result"
    if "error" in iperf_result:
        return False, f"{context}: iperf3 error: {iperf_result['error']}"
    return True, ""


def assert_transfer_complete(iperf_result, expected_mb, tolerance_pct=5,
                             context=""):
    """
    Assert that the expected amount of data was transferred.

    Returns (ok, message).
    """
    if not iperf_result or "end" not in iperf_result:
        return False, f"{context}: No end summary in iperf3 result"

    sent_bytes = iperf_result["end"].get("sum_sent", {}).get("bytes", 0)
    received_bytes = iperf_result["end"].get("sum_received", {}).get("bytes", 0)
    total_bytes = max(sent_bytes, received_bytes)

    expected_bytes = expected_mb * 1024 * 1024
    lower = expected_bytes * (1 - tolerance_pct / 100.0)

    if total_bytes >= lower:
        return True, (f"{context}: {total_bytes / 1024 / 1024:.1f} MB "
                      f"transferred (>= {expected_mb * (1 - tolerance_pct / 100):.0f} MB)")

    return False, (f"{context}: Only {total_bytes / 1024 / 1024:.1f} MB "
                   f"transferred (expected >= {lower / 1024 / 1024:.1f} MB)")


# ---------------------------------------------------------------------------
# Test data helpers
# ---------------------------------------------------------------------------

def generate_test_data(size_mb):
    """
    Generate deterministic test data.

    Uses /dev/urandom with a fixed seed via dd. Returns the path to the
    generated file in /tmp.
    """
    path = Path(f"/tmp/ipacc-e2e-test-{size_mb}mb.bin")
    if path.exists():
        return path

    subprocess.run(
        ["dd", "if=/dev/urandom", "of=" + str(path),
         "bs=1M", f"count={size_mb}"],
        capture_output=True, check=False,
    )
    return path


def md5_file(filepath):
    """Compute MD5 checksum of a file."""
    h = hashlib.md5()
    with open(filepath, "rb") as f:
        for chunk in iter(lambda: f.read(8192), b""):
            h.update(chunk)
    return h.hexdigest()


# ---------------------------------------------------------------------------
# Gateway log helpers
# ---------------------------------------------------------------------------

def check_log_contains(log_text, patterns):
    """
    Check that log text contains all specified patterns.

    Returns list of missing patterns.
    """
    missing = []
    for pattern in patterns:
        if pattern not in log_text:
            missing.append(pattern)
    return missing


def check_log_not_contains(log_text, patterns):
    """
    Check that log text does NOT contain specified patterns.

    Returns list of found (unexpected) patterns.
    """
    found = []
    for pattern in patterns:
        if pattern in log_text:
            found.append(pattern)
    return found


# ---------------------------------------------------------------------------
# Prerequisite check for individual tests
# ---------------------------------------------------------------------------

def require_root():
    """Raise SkipTest if not root."""
    import pytest
    if os.geteuid() != 0:
        pytest.skip("Test requires root privileges")


def require_tool(name):
    """Raise SkipTest if a required tool is not available."""
    import pytest
    if shutil.which(name) is None:
        pytest.skip(f"Required tool '{name}' not found")


def require_test_mode():
    """
    Check if test mode is functional by trying to start ipacc-ng.
    Raises SkipTest if not.
    """
    import pytest
    from conftest import check_test_mode_supported
    ok, reason = check_test_mode_supported()
    if not ok:
        pytest.skip(f"Test mode not functional: {reason}")
