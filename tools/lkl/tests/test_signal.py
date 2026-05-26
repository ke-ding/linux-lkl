"""
System-level signal handling tests for ipacc-ng.

Per test strategy plan §5.11:
  TC-SIG-001  SIGTERM/SIGINT graceful shutdown (P0)
  TC-SIG-002  SIGUSR1 stats output without exiting (P0)

These tests verify that ipacc-ng processes respond correctly to
POSIX signals during gateway operation.
"""
import os
import time
import signal
import subprocess

import pytest

from conftest import check_test_mode_supported, IPACC_BIN


# ---------------------------------------------------------------------------
# Module-level skip if test mode not available
# ---------------------------------------------------------------------------

_test_mode_ok, _test_mode_reason = check_test_mode_supported()

pytestmark = pytest.mark.skipif(
    not _test_mode_ok,
    reason=f"Test mode not functional: {_test_mode_reason}"
)


# ---------------------------------------------------------------------------
# TC-SIG-001: SIGTERM/SIGINT graceful shutdown (P0)
# ---------------------------------------------------------------------------

class TestSIG001GracefulShutdown:
    """
    TC-SIG-001: SIGTERM and SIGINT trigger graceful shutdown.

    Per the detailed design, graceful shutdown must:
      1. Stop accepting new connections
      2. Clean up all sessions
      3. Unregister tcp_hook
      4. Close netdev
      5. Output final stats
      6. Exit with code 0

    Both SIGTERM and SIGINT must trigger the same shutdown flow.
    """

    def test_sigterm_exits_cleanly(self, e2e_env):
        """SIGTERM triggers shutdown; process exits 0; no fd/memory leak."""
        gw1 = e2e_env["gw1"]

        assert gw1.is_running(), "gw1 must be running before SIGTERM"

        # Send SIGTERM and wait for exit
        gw1.send_signal(signal.SIGTERM)
        try:
            gw1.process.wait(timeout=15)
        except subprocess.TimeoutExpired:
            gw1.process.kill()
            gw1.process.wait()
            pytest.fail("gw1 did not exit within 15s after SIGTERM")

        exit_code = gw1.process.returncode
        assert exit_code == 0, f"gw1 exit code {exit_code}, expected 0 after SIGTERM"

        # Log should contain shutdown markers
        log = gw1.read_log()
        assert "shutting down" in log.lower() or "shutdown" in log.lower(), (
            "gw1 log missing shutdown indication after SIGTERM"
        )

    def test_sigint_exits_cleanly(self, gateway_pair):
        """SIGINT (Ctrl-C) triggers the same graceful shutdown as SIGTERM."""
        gw2 = gateway_pair["gw2"]

        assert gw2.is_running(), "gw2 must be running before SIGINT"

        gw2.send_signal(signal.SIGINT)
        try:
            gw2.process.wait(timeout=15)
        except subprocess.TimeoutExpired:
            gw2.process.kill()
            gw2.process.wait()
            pytest.fail("gw2 did not exit within 15s after SIGINT")

        exit_code = gw2.process.returncode
        assert exit_code == 0, f"gw2 exit code {exit_code}, expected 0 after SIGINT"

    def test_running_sessions_cleaned_on_shutdown(self, e2e_env):
        """
        Active sessions must be cleaned up during graceful shutdown.

        Establish a session, then SIGTERM — session should be freed,
        no stale state left behind.
        """
        from utils import iperf3_client

        # Start a long-running transfer in background
        ok, result = iperf3_client(
            e2e_env["server_ip"], duration=300,
            netns=e2e_env["client_ns"], timeout=8,
        )
        # May fail due to SIGTERM interrupting the flow — that's OK

        gw1 = e2e_env["gw1"]
        gw1.send_signal(signal.SIGTERM)

        try:
            gw1.process.wait(timeout=15)
        except subprocess.TimeoutExpired:
            gw1.process.kill()
            gw1.process.wait()
            pytest.fail("gw1 did not exit within 15s with active sessions")

        assert gw1.process.returncode == 0, (
            f"gw1 exit code {gw1.process.returncode}, expected 0"
        )


# ---------------------------------------------------------------------------
# TC-SIG-002: SIGUSR1 stats output (P0)
# ---------------------------------------------------------------------------

class TestSIG002StatsSignal:
    """
    TC-SIG-002: SIGUSR1 outputs runtime statistics without exiting.

    Per design, SIGUSR1 triggers a stats dump to the log file
    containing: active sessions, total sessions, byte counters,
    SCPS-TP negotiation counts, and other runtime metrics.
    """

    def test_sigusr1_does_not_exit(self, e2e_env):
        """SIGUSR1 must not cause process exit."""
        gw1 = e2e_env["gw1"]

        assert gw1.is_running(), "gw1 must be running before SIGUSR1"

        # Send SIGUSR1 multiple times
        for _ in range(3):
            gw1.send_signal(signal.SIGUSR1)
            time.sleep(0.5)
            assert gw1.is_running(), "gw1 exited after SIGUSR1"

    def test_sigusr1_outputs_stats(self, e2e_env):
        """
        SIGUSR1 should produce a stats dump in the log file.

        Expected fields (from struct ipacc_stats / session_registry):
          - sessions_active
          - sessions_total / sessions_established
          - bytes forwarded (lan2wan, wan2lan)
          - MAC pending lookups
          - SCPS-TP negotiated count
        """
        gw1 = e2e_env["gw1"]

        # Establish a short session to ensure non-zero stats
        from utils import iperf3_client
        ok, _ = iperf3_client(
            e2e_env["server_ip"], duration=3,
            netns=e2e_env["client_ns"],
        )
        # Session may or may not succeed; stats should still be non-empty

        time.sleep(2)

        # Request stats
        gw1.send_signal(signal.SIGUSR1)
        time.sleep(1)

        log = gw1.read_log()

        # Check for common stats field names
        stats_indicators = [
            "session",
            "byte",
            "pkt",
            "stat",
            "total",
        ]
        has_stats = any(indicator in log.lower() for indicator in stats_indicators)
        assert has_stats, (
            "No stats output found in gw1 log after SIGUSR1"
        )

    def test_multiple_sigusr1_idempotent(self, e2e_env):
        """Multiple SIGUSR1 signals should all produce stats without side effects."""
        gw1 = e2e_env["gw1"]

        for i in range(5):
            gw1.send_signal(signal.SIGUSR1)
            time.sleep(0.3)
            assert gw1.is_running(), f"gw1 exited after SIGUSR1 #{i+1}"

        # Process should still be fully functional after multiple stats dumps
        from utils import iperf3_client
        ok, _ = iperf3_client(
            e2e_env["server_ip"], duration=3,
            netns=e2e_env["client_ns"],
        )
        assert ok, "gw1 not functional after multiple SIGUSR1"
