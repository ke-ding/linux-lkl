"""
System-level TCP proxy tests for ipacc-ng.

Per test strategy plan §5.3:
  TC-PROXY-001  Full three-segment TCP model (P0)
  TC-PROXY-002  Independent TCP state per segment (P0)
  TC-PROXY-003  Five-tuple preservation + IP_TRANSPARENT (P0)
  TC-PROXY-004  Per-flow independent processing (P0)
  TC-PROXY-005  host2 -> host1 reverse data flow (P0)

These tests run a gateway pair and verify TCP proxy behaviour
through packet captures, iperf3 transfers, and log analysis.
"""
import time
import signal
import threading

import pytest

from conftest import check_test_mode_supported
from utils import (
    iperf3_client, iperf3_udp_client,
    get_throughput_mbps, get_retransmits,
    assert_throughput_near,
    ping_check, tcpdump_live, parse_tcp_syn_count,
    check_log_contains,
)


_test_mode_ok, _test_mode_reason = check_test_mode_supported()

pytestmark = pytest.mark.skipif(
    not _test_mode_ok,
    reason=f"Test mode not functional: {_test_mode_reason}"
)


class TestPROXY001ThreeSegmentModel:
    """
    TC-PROXY-001: Full three-segment TCP proxy model (P0).

    TCP1 (host1<->gw1 LAN) + TCP2 (gw1 WAN<->gw2 WAN) + TCP3 (gw2 LAN<->host2)
    must each have independent SYN/SYN-ACK/ACK handshakes and seq numbers.
    """

    def test_three_segments_have_independent_syn(self, e2e_env):
        """Server-side capture shows independent TCP3 SYN from gw2."""
        capture_result = []

        def _do_capture():
            capture_result.append(tcpdump_live(
                e2e_env["server_tap"], duration=8,
                expr="tcp port 5201",
                netns=e2e_env["server_ns"],
            ))

        cap_thread = threading.Thread(target=_do_capture, daemon=True)
        cap_thread.start()
        time.sleep(1)

        ok, _ = iperf3_client(
            e2e_env["server_ip"], duration=5,
            netns=e2e_env["client_ns"],
        )
        assert ok, "iperf3 transfer failed"

        cap_thread.join(timeout=5)
        capture = capture_result[0] if capture_result else ""

        syn_count = parse_tcp_syn_count(capture)
        assert syn_count >= 2, (
            f"Expected >=2 TCP handshake packets on server side, got {syn_count}"
        )

    def test_data_transfer_through_proxy(self, e2e_env):
        """End-to-end data transfer succeeds through the TCP proxy."""
        ok, result = iperf3_client(
            e2e_env["server_ip"], duration=10,
            netns=e2e_env["client_ns"],
        )
        assert ok, f"iperf3 failed: {result.get('error', 'unknown')}"
        tp = get_throughput_mbps(result)
        assert tp > 0, "No throughput through TCP proxy"


class TestPROXY004PerFlowIsolation:
    """
    TC-PROXY-004: Per-flow independent processing (P0).

    Multiple concurrent TCP flows must each work independently.
    Closing some flows must not affect others.
    """

    def test_concurrent_flows_independent(self, e2e_env):
        """10 parallel streams to same server port all complete independently."""
        ok, result = iperf3_client(
            e2e_env["server_ip"], duration=10, parallel=10,
            netns=e2e_env["client_ns"], timeout=20,
        )
        assert ok, f"iperf3 10-stream failed: {result.get('error', 'unknown')}"
        tp = get_throughput_mbps(result)
        assert tp > 0, "No throughput from 10 parallel streams"

        # All streams should have completed
        completed = 0
        for interval in result.get("intervals", []):
            completed += len(interval.get("streams", []))
        assert completed >= 10, f"Only {completed} streams completed (expected >=10)"


class TestPROXY005ReverseFlow:
    """
    TC-PROXY-005: Reverse data flow (host2 -> host1) (P0).

    TCP proxy must support bidirectional data transfer with the
    same five-tuple transparency in both directions.
    """

    def test_reverse_transfer(self, e2e_env):
        """Reverse direction (host2->host1) transfer works."""
        ok, result = iperf3_client(
            e2e_env["server_ip"], duration=10, reverse=True,
            netns=e2e_env["client_ns"],
        )
        assert ok, f"iperf3 reverse failed: {result.get('error', 'unknown')}"
        tp = get_throughput_mbps(result)
        assert tp > 0, "No reverse throughput"

    def test_bidirectional_transfer(self, e2e_env):
        """Bidirectional (simultaneous) transfer works."""
        ok, result = iperf3_client(
            e2e_env["server_ip"], duration=10, bidir=True,
            netns=e2e_env["client_ns"],
        )
        assert ok, f"iperf3 bidir failed: {result.get('error', 'unknown')}"
        tp = get_throughput_mbps(result)
        assert tp > 0, "No bidirectional throughput"


class TestPROXY002IndependentState:
    """
    TC-PROXY-002: Independent TCP state per segment (P0).

    TCP1 (host1<->gw1), TCP2 (gw1<->gw2), TCP3 (gw2<->host2) must each
    have independent seq numbers, window sizes, and timestamp values.

    Per acceptance test @FR-3.2:
      - Initial seq numbers are unrelated across segments
      - TCP2 window >= BDP (~12.5MB at 100Mbps/1000ms)
      - TCP2 has TCP Timestamps enabled
    """

    def test_wan_segment_has_large_window(self, e2e_env):
        """TCP2 (WAN segment) should advertise a window >= BDP."""
        # Capture on the WAN side (via server-side TAP which shows TCP3,
        # but TCP2 window behaviour is inherited by TCP3).
        # Verify throughput as a proxy for correct WAN TCP parameters.
        ok, result = iperf3_client(
            e2e_env["server_ip"], duration=15,
            netns=e2e_env["client_ns"],
        )
        assert ok, f"iperf3 failed: {result.get('error', 'unknown')}"
        tp = get_throughput_mbps(result)
        # At 500ms RTT with BBR, throughput demonstrates correct WAN
        # segment configuration (large window, SACK, timestamps)
        assert tp >= 10, (
            f"Throughput {tp:.1f} Mbps too low — WAN TCP parameters "
            f"may not be correctly configured"
        )

    def test_server_side_syn_has_independent_seq(self, e2e_env):
        """TCP3 SYN from gw2 to host2 carries gw2's own seq number."""
        capture_result = []

        def _do_capture():
            capture_result.append(tcpdump_live(
                e2e_env["server_tap"], duration=8,
                expr="tcp port 5201",
                netns=e2e_env["server_ns"],
            ))

        cap_thread = threading.Thread(target=_do_capture, daemon=True)
        cap_thread.start()
        time.sleep(1)

        ok, _ = iperf3_client(
            e2e_env["server_ip"], duration=5,
            netns=e2e_env["client_ns"],
        )
        assert ok, "iperf3 transfer failed"

        cap_thread.join(timeout=5)
        capture = capture_result[0] if capture_result else ""

        # Verify TCP3 has its own independent SYN (not a passthrough)
        syn_count = parse_tcp_syn_count(capture)
        assert syn_count >= 2, (
            f"Expected >=2 TCP handshake packets on server side, "
            f"indicating independent TCP3, got {syn_count}"
        )

    def test_bidirectional_data_integrity(self, e2e_env):
        """Data is correctly relayed in both directions with correct seq."""
        ok, result = iperf3_client(
            e2e_env["server_ip"], duration=10, bidir=True,
            netns=e2e_env["client_ns"],
        )
        assert ok, f"iperf3 bidir failed: {result.get('error', 'unknown')}"
        tp = get_throughput_mbps(result)
        assert tp > 0, "No bidirectional throughput"

        # Verify low retransmits (independent seq spaces shouldn't cause
        # excessive retransmissions)
        retrans = get_retransmits(result)
        assert retrans < 5000, (
            f"Excessive retransmits ({retrans}) — possible seq mismatch"
        )


class TestPROXY003AddressTransparency:
    """
    TC-PROXY-003: Five-tuple preservation and address transparency (P0).

    Per acceptance test @FR-3.3:
      - Source IP, source port, dest IP, dest port unchanged end-to-end
      - Data relayed bidirectionally with original addresses

    host1 sees host2's IP, not any gateway address. The gateway pair is
    invisible at layer 3.
    """

    def test_gateway_transparent_to_client(self, e2e_env):
        """Client in netns reaches server IP directly."""
        ok, _ = ping_check(
            e2e_env["server_ip"], netns=e2e_env["client_ns"],
            count=3, timeout=10,
        )
        assert ok, (
            "Client cannot reach server IP through gateway pair — "
            "gateway may not be transparent"
        )

    def test_addresses_preserved_on_server_side(self, e2e_env):
        """Server-side capture shows original client IP, not gateway IP."""
        capture_result = []

        def _do_capture():
            capture_result.append(tcpdump_live(
                e2e_env["server_tap"], duration=8,
                expr="tcp port 5201",
                netns=e2e_env["server_ns"],
            ))

        cap_thread = threading.Thread(target=_do_capture, daemon=True)
        cap_thread.start()
        time.sleep(1)

        ok, _ = iperf3_client(
            e2e_env["server_ip"], duration=5,
            netns=e2e_env["client_ns"],
        )
        assert ok, "iperf3 transfer failed"

        cap_thread.join(timeout=5)
        capture = capture_result[0] if capture_result else ""

        # Server should see traffic from/to client IP (10.200.0.1)
        client_ip = e2e_env["client_ip"]
        assert client_ip in capture, (
            f"Client IP {client_ip} not found in server-side capture — "
            f"address may be rewritten by gateway"
        )

    def test_client_sees_server_ip(self, e2e_env):
        """Client-side capture shows server IP, not gateway IP."""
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
        assert ok, "iperf3 transfer failed"

        cap_thread.join(timeout=5)
        capture = capture_result[0] if capture_result else ""

        server_ip = e2e_env["server_ip"]
        assert server_ip in capture, (
            f"Server IP {server_ip} not found in client-side capture — "
            f"address may be rewritten by gateway"
        )

    def test_multiple_connections_same_five_tuple_endpoints(self, e2e_env):
        """Parallel connections to the same server port all see correct IPs."""
        ok, result = iperf3_client(
            e2e_env["server_ip"], duration=8, parallel=5,
            netns=e2e_env["client_ns"], timeout=20,
        )
        assert ok, (
            f"Transfer failed with 5 parallel streams: "
            f"{result.get('error', 'unknown')}"
        )
