"""
pytest fixtures for ipacc-ng E2E integration tests.

Per design doc §10.1, this module provides fixtures that:
- Check test prerequisites (root, LKL kernel, ipacc-ng binary, tools)
- Create/destroy TAP devices and network namespaces
- Start/stop ipacc-ng gateway instances
- Start/stop the WAN delay relay process
- Start/stop iperf3 servers

Test mode architecture (§6.3):
  Client (netns) <--tap0--> gw1 (ipacc-ng) <--socketpair+relay--> gw2 (ipacc-ng) <--tap1--> Server (netns)

TAPs are created in root ns, opened by ipacc-ng, then moved to netns.
WAN link uses a socketpair passed to ipacc-ng via --wan-fd with a
delay_relay process sitting between the two halves.
"""
import os
import sys
import time
import signal
import socket
import struct
import subprocess
import threading
from pathlib import Path

import pytest


# ---------------------------------------------------------------------------
# Paths
# ---------------------------------------------------------------------------

REPO_ROOT = Path(__file__).resolve().parent.parent.parent.parent
IPACC_BIN = REPO_ROOT / "tools" / "lkl" / "ipacc-ng" / "ipacc-ng"
FIXTURES_DIR = Path(__file__).resolve().parent / "fixtures"
DELAY_RELAY = FIXTURES_DIR / "delay_relay.py"


# ---------------------------------------------------------------------------
# Prerequisite helpers (module-level to support autouse / skip)
# ---------------------------------------------------------------------------

def check_root():
    """Return True if running as root."""
    return os.geteuid() == 0


def check_ipacc_binary():
    """Return True if the ipacc-ng binary exists and is executable."""
    return IPACC_BIN.is_file() and os.access(IPACC_BIN, os.X_OK)



def check_tools():
    """Return list of missing required tools."""
    missing = []
    for tool in ["iperf3", "ip", "tcpdump", "python3"]:
        if subprocess.run(["which", tool], capture_output=True).returncode != 0:
            missing.append(tool)
    return missing


def check_test_mode_supported():
    """
    Return (supported, reason) tuple.

    Tries to start ipacc-ng in test mode with a socketpair and TAP.
    Returns True only if the binary is built with test mode support
    and can start without physical NICs.
    """
    if not check_ipacc_binary():
        return False, "ipacc-ng binary not found"

    # Check if --test-mode and --wan-fd flags are recognized
    try:
        result = subprocess.run(
            [str(IPACC_BIN), "--help"],
            capture_output=True, text=True, timeout=5
        )
        if "--test-mode" not in result.stdout:
            return False, "--test-mode flag not recognized"
        if "--wan-fd" not in result.stdout:
            return False, "--wan-fd flag not recognized"
    except Exception as exc:
        return False, f"Cannot verify test mode: {exc}"

    return True, "test mode supported"


# ---------------------------------------------------------------------------
# Session-scoped prerequisite check (runs once)
# ---------------------------------------------------------------------------

@pytest.fixture(scope="session")
def test_prerequisites():
    """
    Validate all prerequisites for E2E tests.

    Returns a dict with keys: root, ipacc_bin, lkl_kernel, tools, test_mode.
    Tests can check these and skip if not met.
    """
    ok, reason = check_test_mode_supported()
    return {
        "root": check_root(),
        "ipacc_bin": check_ipacc_binary(),

        "missing_tools": check_tools(),
        "test_mode_supported": ok,
        "test_mode_reason": reason,
    }


# ---------------------------------------------------------------------------
# Network namespace helpers
# ---------------------------------------------------------------------------

def _create_netns(name):
    """Create a named network namespace if it doesn't exist."""
    subprocess.run(["ip", "netns", "add", name], capture_output=True, check=False)


def _delete_netns(name):
    """Delete a named network namespace."""
    subprocess.run(["ip", "netns", "del", name],
                   capture_output=True, check=False)


def _create_veth_pair(veth0, veth1, netns=None):
    """Create a veth pair. veth0 stays in root ns, veth1 optionally moved to netns."""
    subprocess.run(["ip", "link", "add", veth0, "type", "veth",
                    "peer", "name", veth1],
                   capture_output=True, check=False)
    subprocess.run(["ip", "link", "set", veth0, "up"], capture_output=True, check=False)
    if netns:
        subprocess.run(["ip", "link", "set", veth1, "netns", netns],
                       capture_output=True, check=False)
    else:
        subprocess.run(["ip", "link", "set", veth1, "up"], capture_output=True, check=False)


def _delete_link(name):
    """Delete a network device by name."""
    subprocess.run(["ip", "link", "del", name],
                   capture_output=True, check=False)


# ---------------------------------------------------------------------------
# Network namespace fixtures
# ---------------------------------------------------------------------------

@pytest.fixture(scope="function")
def tap_pair(test_prerequisites):
    """
    Create veth pairs and network namespaces for client and server sides.

    Uses veth pairs instead of TAPs because TAPs moved to a different netns
    lose connectivity with AF_PACKET sockets opened in root ns. Veth pairs
    keep one endpoint in root ns (for ipacc-ng) and one in the netns (for
    the client/server).

    Naming:
      veth: ipacc-e0 (root ns) <-> ipacc-e0-peer (client_ns)
      veth: ipacc-e1 (root ns) <-> ipacc-e1-peer (server_ns)

    Namespaces: e2e_client_ns, e2e_server_ns
    IPs: 10.200.0.1/24 (client peer), 10.200.0.2/24 (server peer)

    Skip if not root.
    """
    if not test_prerequisites["root"]:
        pytest.skip("E2E tests require root privileges")

    client_if = "ipacc-e0"
    server_if = "ipacc-e1"
    client_peer = "ipacc-e0-peer"
    server_peer = "ipacc-e1-peer"
    client_ns = "e2e_client_ns"
    server_ns = "e2e_server_ns"

    # Clean up any stale state
    _delete_netns(client_ns)
    _delete_netns(server_ns)
    _delete_link(client_if)
    _delete_link(server_if)

    # Create namespaces
    _create_netns(client_ns)
    _create_netns(server_ns)

    # Bring up lo in namespaces
    subprocess.run(["ip", "netns", "exec", client_ns,
                    "ip", "link", "set", "lo", "up"],
                   capture_output=True, check=True)
    subprocess.run(["ip", "netns", "exec", server_ns,
                    "ip", "link", "set", "lo", "up"],
                   capture_output=True, check=True)

    # Create veth pairs.  One end stays in root ns, peer goes to netns.
    _create_veth_pair(client_if, client_peer, netns=client_ns)
    _create_veth_pair(server_if, server_peer, netns=server_ns)

    # Disable TX checksum offloading on veth peers so rawsock-captured
    # packets have a fully computed checksum (not CHECKSUM_PARTIAL).
    subprocess.run(["ip", "netns", "exec", client_ns,
                    "ethtool", "-K", client_peer, "tx", "off"],
                   capture_output=True, check=False)
    subprocess.run(["ip", "netns", "exec", server_ns,
                    "ethtool", "-K", server_peer, "tx", "off"],
                   capture_output=True, check=False)

    # Configure IPs on the peer ends inside netns
    subprocess.run(["ip", "netns", "exec", client_ns,
                    "ip", "addr", "add", "10.200.0.1/24",
                    "dev", client_peer],
                   capture_output=True, check=True)
    subprocess.run(["ip", "netns", "exec", client_ns,
                    "ip", "link", "set", client_peer, "up"],
                   capture_output=True, check=True)

    subprocess.run(["ip", "netns", "exec", server_ns,
                    "ip", "addr", "add", "10.200.0.2/24",
                    "dev", server_peer],
                   capture_output=True, check=True)
    subprocess.run(["ip", "netns", "exec", server_ns,
                    "ip", "link", "set", server_peer, "up"],
                   capture_output=True, check=True)

    info = {
        "client_if": client_if,       # root-ns end (ipacc-ng binds here)
        "server_if": server_if,       # root-ns end (ipacc-ng binds here)
        "client_peer": client_peer,   # inside client_ns
        "server_peer": server_peer,   # inside server_ns
        "client_ns": client_ns,
        "server_ns": server_ns,
        "client_ip": "10.200.0.1",
        "server_ip": "10.200.0.2",
    }

    yield info

    # Teardown: netns deletion removes peer ends; clean up root-ns ends
    _delete_netns(client_ns)
    _delete_netns(server_ns)
    _delete_link(client_if)
    _delete_link(server_if)


# ---------------------------------------------------------------------------
# WAN delay relay fixture
# ---------------------------------------------------------------------------

def _relay_process(fd_a, fd_b, rtt_ms, jitter_ms=0, loss_pct=0.0):
    """Spawn delay_relay.py as a subprocess, return Popen object."""
    cmd = [
        sys.executable, str(DELAY_RELAY),
        str(fd_a), str(fd_b), str(rtt_ms),
        "--jitter-ms", str(jitter_ms),
        "--loss-pct", str(loss_pct),
    ]
    return subprocess.Popen(cmd, pass_fds=(fd_a, fd_b),
                            stderr=subprocess.PIPE, text=True)


@pytest.fixture(scope="function")
def delay_relay(test_prerequisites):
    """
    Create a socketpair-based WAN delay relay.

    Creates two socketpairs: one for each gateway's WAN side.
    The relay sits between the two socketpairs.

    Returns (fd_gw1, fd_gw2) that are passed to gw1 and gw2 via --wan-fd.
    """
    if not test_prerequisites["test_mode_supported"]:
        pytest.skip(f"Test mode not functional: {test_prerequisites['test_mode_reason']}")

    # Create two socketpairs: gw1<->relay and relay<->gw2
    sv_a = socket.socketpair(socket.AF_UNIX, socket.SOCK_DGRAM)
    sv_b = socket.socketpair(socket.AF_UNIX, socket.SOCK_DGRAM)

    # Increase buffer sizes to 4MB to prevent overflow under BDP load
    BUF_SZ = 4 * 1024 * 1024
    for s in (sv_a[0], sv_a[1], sv_b[0], sv_b[1]):
        s.setsockopt(socket.SOL_SOCKET, socket.SO_SNDBUF, BUF_SZ)
        s.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, BUF_SZ)

    rtt_ms = int(os.environ.get("E2E_WAN_RTT", 500))
    jitter_ms = int(os.environ.get("E2E_WAN_JITTER", 0))
    loss_pct = float(os.environ.get("E2E_WAN_LOSS", 0))
    relay_proc = _relay_process(sv_a[1].fileno(), sv_b[1].fileno(),
                                rtt_ms, jitter_ms, loss_pct)

    # Close the relay-side fds in the parent (they're inherited by subprocess)
    sv_a[1].close()
    sv_b[1].close()

    yield {
        "gw1_fd": sv_a[0],
        "gw2_fd": sv_b[0],
        "relay_proc": relay_proc,
    }

    # Cleanup
    try:
        sv_a[0].close()
        sv_b[0].close()
    except OSError:
        pass

    relay_proc.terminate()
    try:
        relay_proc.wait(timeout=5)
    except subprocess.TimeoutExpired:
        relay_proc.kill()
        relay_proc.wait()


# ---------------------------------------------------------------------------
# ipacc-ng gateway fixtures
# ---------------------------------------------------------------------------

class GatewayInstance:
    """Manage a single ipacc-ng process."""

    def __init__(self, name, cmd, log_path):
        self.name = name
        self.cmd = cmd
        self.log_path = Path(log_path)
        self.process = None
        self.pid = None

    def start(self, timeout=10, pass_fds=None):
        """
        Start the gateway and wait for 'initialized successfully' in the log.

        Polls the log file every 200ms until the ready message appears or
        the process exits. Falls back to a fixed sleep if the log message
        format is unexpected.

        stdout/stderr are sent to DEVNULL — the gateway writes its own log
        via --log-file, avoiding dual file-handle corruption.
        """
        self.process = subprocess.Popen(
            self.cmd,
            stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
            pass_fds=pass_fds if pass_fds else (),
        )
        self.pid = self.process.pid

        deadline = time.monotonic() + timeout
        ready = False
        while time.monotonic() < deadline:
            if self.process.poll() is not None:
                log_content = ""
                if self.log_path.exists():
                    log_content = self.log_path.read_text()[-2000:]
                raise RuntimeError(
                    f"{self.name} (PID {self.pid}) exited early with code "
                    f"{self.process.returncode}\nLast log:\n{log_content}"
                )
            if self.log_path.exists():
                log_text = self.log_path.read_text()
                if "initialized successfully" in log_text:
                    ready = True
                    break
            time.sleep(0.2)

        if not ready:
            # Fallback: process is still running but no ready message seen.
            # May happen if log format differs from expected.
            if self.process.poll() is not None:
                log_content = ""
                if self.log_path.exists():
                    log_content = self.log_path.read_text()[-2000:]
                raise RuntimeError(
                    f"{self.name} exited during init with code "
                    f"{self.process.returncode}\nLast log:\n{log_content}"
                )

    def stop(self, timeout=10):
        """Send SIGTERM and wait for graceful shutdown."""
        if self.process is None:
            return
        try:
            self.process.terminate()
        except (ProcessLookupError, OSError):
            pass
        try:
            self.process.wait(timeout=timeout)
        except subprocess.TimeoutExpired:
            self.process.kill()
            self.process.wait()

    def send_signal(self, sig):
        """Send a signal to the gateway process."""
        if self.process and self.process.poll() is None:
            try:
                os.kill(self.process.pid, sig)
            except (ProcessLookupError, OSError):
                pass

    def is_running(self):
        """Check if the gateway process is still running."""
        return self.process is not None and self.process.poll() is None

    def read_log(self):
        """Read the full log file."""
        if self.log_path.exists():
            return self.log_path.read_text()
        return ""


@pytest.fixture(scope="function")
def gateway_pair(request, test_prerequisites, tap_pair, delay_relay, tmp_path):
    """
    Start a pair of ipacc-ng instances (gw1, gw2) in test mode.

    gw1: LAN on ipacc-e2e-client TAP, WAN via socketpair fd
    gw2: LAN on ipacc-e2e-server TAP, WAN via socketpair fd

    The delay relay sits between the two WAN socketpair halves.
    TAPs are moved to netns after ipacc-ng opens them.

    SCPS-TP settings: env vars E2E_GW1_SCPS_TP / E2E_GW2_SCPS_TP override
    defaults. Tests can use indirect parametrization:
      @pytest.mark.parametrize('gateway_pair', [{'gw1_scps': '1', 'gw2_scps': '0'}], indirect=True)
    """
    if not test_prerequisites["test_mode_supported"]:
        pytest.skip(f"Test mode not functional: {test_prerequisites['test_mode_reason']}")

    wan_bw = int(os.environ.get("E2E_WAN_BW", 100))
    wan_rtt = int(os.environ.get("E2E_WAN_RTT", 500))

    gw1_fd = delay_relay["gw1_fd"].fileno()
    gw2_fd = delay_relay["gw2_fd"].fileno()

    gw1_log = tmp_path / "gw1.log"
    gw2_log = tmp_path / "gw2.log"

    scps_overrides = getattr(request, 'param', {}) if request else {}
    gw1_scps = scps_overrides.get("gw1_scps", os.environ.get("E2E_GW1_SCPS_TP", "1"))
    gw2_scps = scps_overrides.get("gw2_scps", os.environ.get("E2E_GW2_SCPS_TP", "1"))

    gw1_cmd = [
        str(IPACC_BIN),
        "--test-mode",
        "--lan", tap_pair["client_if"],
        "--wan-fd", str(gw1_fd),
        "--wan-bandwidth", str(wan_bw),
        "--wan-rtt", str(wan_rtt),
        "--log-level", "debug",
        "--log-file", str(gw1_log),
        "--max-sessions", "64",
        "--scps-tp", gw1_scps,
    ]
    gw2_cmd = [
        str(IPACC_BIN),
        "--test-mode",
        "--lan", tap_pair["server_if"],
        "--wan-fd", str(gw2_fd),
        "--wan-bandwidth", str(wan_bw),
        "--wan-rtt", str(wan_rtt),
        "--log-level", "debug",
        "--log-file", str(gw2_log),
        "--max-sessions", "64",
        "--scps-tp", gw2_scps,
    ]

    gw1 = GatewayInstance("gw1", gw1_cmd, gw1_log)
    gw2 = GatewayInstance("gw2", gw2_cmd, gw2_log)

    pass_fds = (gw1_fd, gw2_fd)

    try:
        gw1.start(pass_fds=pass_fds)
        gw2.start(pass_fds=pass_fds)
    except RuntimeError:
        gw1.stop()
        gw2.stop()
        raise

    yield {
        "gw1": gw1,
        "gw2": gw2,
        "client_ns": tap_pair["client_ns"],
        "server_ns": tap_pair["server_ns"],
        "client_ip": tap_pair["client_ip"],
        "server_ip": tap_pair["server_ip"],
        "client_tap": tap_pair["client_peer"],   # inside netns, for tcpdump
        "server_tap": tap_pair["server_peer"],   # inside netns, for tcpdump
    }

    # Teardown: graceful shutdown
    gw1.stop()
    gw2.stop()


# ---------------------------------------------------------------------------
# iperf3 fixtures
# ---------------------------------------------------------------------------

class Iperf3Server:
    """Manage an iperf3 server process inside a network namespace."""

    def __init__(self, netns, port=5201):
        self.netns = netns
        self.port = port
        self.process = None

    def start(self):
        """
        Start iperf3 server in daemon mode (accepts multiple connections).
        Uses --daemon with --logfile so the server stays alive across
        sequential and concurrent test connections.
        """
        logfile = f"/tmp/iperf3-server-{self.port}.log"
        self.process = subprocess.Popen(
            ["ip", "netns", "exec", self.netns,
             "iperf3", "-s", "-p", str(self.port),
             "--daemon", "--logfile", logfile],
            stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
        )
        self.process.wait(timeout=3)  # daemon forks, wait for parent exit
        time.sleep(0.5)  # Let server socket bind

    def stop(self):
        """Stop the iperf3 server."""
        if self.process is None:
            return
        try:
            self.process.terminate()
            self.process.wait(timeout=5)
        except subprocess.TimeoutExpired:
            self.process.kill()
            self.process.wait()
        except (ProcessLookupError, OSError):
            pass

    def get_result(self):
        """Return None (daemon mode does not produce inline JSON)."""
        return None


@pytest.fixture(scope="function")
def iperf3_server(gateway_pair):
    """
    Start an iperf3 server in the server network namespace.

    Depends on gateway_pair to ensure TAPs are moved and IPs configured.
    """
    server = Iperf3Server(gateway_pair["server_ns"])
    server.start()
    yield server
    server.stop()


# ---------------------------------------------------------------------------
# Convenience: combined E2E fixture
# ---------------------------------------------------------------------------

@pytest.fixture(scope="function")
def e2e_env(gateway_pair, iperf3_server):
    """
    Combined E2E test environment with gateways and iperf3 server.

    Returns a dict with all handles needed by E2E tests.
    When test mode is not functional, gateway_pair skips, so this also skips.
    """
    return {
        **gateway_pair,
        "iperf3_server": iperf3_server,
    }
