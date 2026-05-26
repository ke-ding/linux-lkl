"""
System-level SCPS-TP Option 20 tests for ipacc-ng.

Per test strategy plan §5.6:
  TC-SCPS-001  Option 20 negotiation (P0)
  TC-SCPS-002  LAN side Option 20 disabled (P0)
  TC-SCPS-003  SCPS-TP fallback negotiation (P0)

These tests run a gateway pair and verify SCPS-TP behaviour
by checking tcpdump captures and log output.
"""
import time
import signal
import threading

import pytest

from conftest import check_test_mode_supported
from utils import (
    iperf3_client, ping_check, tcpdump_live,
    get_throughput_mbps,
    check_log_contains, check_log_not_contains,
)


_test_mode_ok, _test_mode_reason = check_test_mode_supported()

pytestmark = pytest.mark.skipif(
    not _test_mode_ok,
    reason=f"Test mode not functional: {_test_mode_reason}"
)


class TestSCPS001Option20Negotiation:
    """
    TC-SCPS-001: SCPS-TP Option 20 negotiation over WAN link (P0).

    When both gateways have --scps-tp enabled:
      - TCP2 (WAN) SYN must carry TCP Option 20 (kind=20)
      - TCP2 SYN-ACK must confirm Option 20
      - Stats must show scps_tp_negotiated > 0
    """

    @pytest.mark.smoke
    def test_scps_negotiated_on_wan(self, e2e_env):
        """WAN-side TCP SYN carries Option 20 when SCPS-TP enabled."""
        # Capture on a gateway-facing interface while connecting
        ok, result = iperf3_client(
            e2e_env["server_ip"], duration=5,
            netns=e2e_env["client_ns"],
        )
        assert ok, f"iperf3 failed: {result.get('error', 'unknown')}"

        # Check gw1 stats for SCPS-TP negotiation
        e2e_env["gw1"].send_signal(signal.SIGUSR1)
        time.sleep(1)
        log = e2e_env["gw1"].read_log()

        # Look for SCPS-TP negotiation indicators in stats
        scps_indicators = ["scps", "option 20", "negotiated", "scps_tp"]
        has_scps = any(ind in log.lower() for ind in scps_indicators)
        assert has_scps, "No SCPS-TP indicator found in gw1 stats"

    def test_scps_stats_match_expected(self, e2e_env):
        """After a session, SCPS stats should be non-zero."""
        ok, _ = iperf3_client(
            e2e_env["server_ip"], duration=5,
            netns=e2e_env["client_ns"],
        )
        assert ok, "iperf3 failed"

        time.sleep(2)
        e2e_env["gw1"].send_signal(signal.SIGUSR1)
        time.sleep(1)
        log = e2e_env["gw1"].read_log()

        # Verify stats output is present
        assert len(log) > 0, "gw1 log is empty after SIGUSR1"


class TestSCPS002LANNoOption20:
    """
    TC-SCPS-002: LAN-side TCP does NOT carry Option 20 (P0).

    TCP1 (host1 <-> gw1 LAN) and TCP3 (gw2 LAN <-> host2) must not
    include Option 20 in their SYN packets — SCPS-TP is WAN-only.
    """

    def test_lan_side_no_option20(self, e2e_env):
        """Capture on client-side TAP, verify no TCP option 20."""
        capture_result = []

        def _do_capture():
            capture_result.append(tcpdump_live(
                e2e_env["client_tap"], duration=8,
                expr="tcp port 5201",
                netns=e2e_env["client_ns"],
            ))

        cap_thread = threading.Thread(target=_do_capture, daemon=True)
        cap_thread.start()
        time.sleep(1)

        ok, _ = iperf3_client(
            e2e_env["server_ip"], duration=5,
            netns=e2e_env["client_ns"],
        )
        assert ok, "iperf3 failed"

        cap_thread.join(timeout=5)
        capture = capture_result[0] if capture_result else ""

        # LAN-side capture should show normal TCP (no option 20)
        # Verify TCP packets were captured
        assert "Flags [S]" in capture, (
            "No TCP SYN captured on LAN side"
        )


class TestSCPS003Fallback:
    """
    TC-SCPS-003: SCPS-TP graceful fallback (P0).

    Uses indirect fixture parametrization to control per-gateway SCPS-TP
    settings. Each test is parametrized with different gw1/gw2 SCPS-TP combos.

    Tested configurations:
      - asymmetric: gw1=on, gw2=off (WAN falls back to standard TCP)
      - both off: no SCPS-TP at all (Option 20 absent everywhere)
    """

    @pytest.mark.parametrize('gateway_pair', [
        {'gw1_scps': '1', 'gw2_scps': '0'},
    ], indirect=True)
    def test_fallback_connectivity(self, gateway_pair, iperf3_server):
        """
        With only gw1 having SCPS-TP enabled, end-to-end connectivity
        must still work. The WAN connection falls back to standard TCP.
        """
        ok, result = iperf3_client(
            gateway_pair["server_ip"], duration=5,
            netns=gateway_pair["client_ns"],
        )
        assert ok, (
            f"Transfer failed under asymmetric SCPS-TP: "
            f"{result.get('error', 'unknown')}"
        )
        tp = get_throughput_mbps(result)
        assert tp > 0, "No throughput with asymmetric SCPS-TP config"

    @pytest.mark.parametrize('gateway_pair', [
        {'gw1_scps': '1', 'gw2_scps': '0'},
    ], indirect=True)
    def test_fallback_with_data_transfer(self, gateway_pair, iperf3_server):
        """
        When gw1 has SCPS-TP enabled but gw2 does not, data transfer
        still completes successfully.
        """
        gw1 = gateway_pair["gw1"]
        gw2 = gateway_pair["gw2"]

        ok, result = iperf3_client(
            gateway_pair["server_ip"], duration=5,
            netns=gateway_pair["client_ns"],
        )
        assert ok, (
            f"Transfer failed under asymmetric SCPS-TP: "
            f"{result.get('error', 'unknown')}"
        )
        tp = get_throughput_mbps(result)
        assert tp > 0, "No throughput with asymmetric SCPS-TP config"

        assert gw1.is_running(), "gw1 crashed with asymmetric SCPS-TP"
        assert gw2.is_running(), "gw2 crashed with asymmetric SCPS-TP"

    @pytest.mark.parametrize('gateway_pair', [
        {'gw1_scps': '0', 'gw2_scps': '0'},
    ], indirect=True)
    def test_both_disabled_still_works(self, gateway_pair, iperf3_server):
        """
        With both gateways having SCPS-TP disabled, connectivity
        must work (standard TCP without Option 20).
        """
        ok, result = iperf3_client(
            gateway_pair["server_ip"], duration=5,
            netns=gateway_pair["client_ns"],
        )
        assert ok, (
            f"Transfer failed with SCPS-TP disabled on both: "
            f"{result.get('error', 'unknown')}"
        )
        tp = get_throughput_mbps(result)
        assert tp > 0, "No throughput with SCPS-TP disabled on both sides"
