#!/usr/bin/env bash
#
# tc_netem_setup.sh — Apply tc netem rules for WAN simulation
#
# Per test strategy plan §3.4 and Appendix B, this script applies
# tc netem qdisc rules to simulate WAN latency, jitter, and packet loss.
#
# Usage:
#   tc_netem_setup.sh <interface> <delay_ms> [jitter_ms] [loss_pct]
#   tc_netem_setup.sh clear <interface>
#
# Examples:
#   tc_netem_setup.sh eth4 400          # 400ms one-way delay
#   tc_netem_setup.sh eth4 800 50 1     # 800ms delay, 50ms jitter, 1% loss
#   tc_netem_setup.sh clear eth4        # remove netem rules
#

set -e

if [ $# -lt 2 ]; then
	echo "Usage: $0 <interface|clear> <delay_ms> [jitter_ms] [loss_pct]"
	echo "       $0 clear <interface>"
	exit 1
fi

ACTION="$1"

if [ "$ACTION" = "clear" ]; then
	IFACE="$2"
	echo "Removing tc netem from ${IFACE}..."
	tc qdisc del dev "$IFACE" root 2>/dev/null || true
	echo "Done."
	exit 0
fi

IFACE="$1"
DELAY_MS="$2"
JITTER_MS="${3:-0}"
LOSS_PCT="${4:-0.0}"

# Build netem command
NETEM_CMD="tc qdisc replace dev ${IFACE} root netem delay ${DELAY_MS}ms"

if [ "$(echo "$JITTER_MS > 0" | bc -l 2>/dev/null || echo 0)" != "0" ]; then
	NETEM_CMD="${NETEM_CMD} ${JITTER_MS}ms"
fi

if [ "$(echo "$LOSS_PCT > 0" | bc -l 2>/dev/null || echo 0)" != "0" ]; then
	NETEM_CMD="${NETEM_CMD} loss ${LOSS_PCT}%"
fi

echo "Applying: ${NETEM_CMD}"
eval "$NETEM_CMD"
echo "Done. Verify with: tc qdisc show dev ${IFACE}"
