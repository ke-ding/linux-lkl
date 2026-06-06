#!/bin/bash
# wan_sim.sh - Apply tc-netem + tc-ingress-police on a single veth interface.
#
# Usage:
#   wan_sim.sh setup   <iface> <bw_mbps> <rtt_ms> [loss_pct] [jitter_ms]
#   wan_sim.sh teardown <iface>
#
# Each call applies ONE-WAY parameters to one end of the WAN veth pair.
# Call on both wan0 and wan1 so the round-trip sees the full RTT/Loss/Jitter.
#
#   one_way_delay = rtt_ms / 2
#   one_way_loss  = 1 - sqrt(1 - loss_pct/100)   (per-direction loss)
#   one_way_jitter= jitter_ms / sqrt(2)
#   police rate   = bw_mbps (Mbit/s)             (full bandwidth per direction)

set -euo pipefail

CMD="${1:-}"
IFACE="${2:-}"
BW_MBPS="${3:-100}"
RTT_MS="${4:-0}"
LOSS_PCT="${5:-0}"
JITTER_MS="${6:-0}"

usage() {
    echo "Usage: $0 setup|teardown <iface> [bw_mbps] [rtt_ms] [loss_pct] [jitter_ms]"
    exit 1
}

if [ "$CMD" != "setup" ] && [ "$CMD" != "teardown" ]; then
    usage
fi

if [ -z "$IFACE" ]; then
    echo "ERROR: interface name required"
    exit 1
fi

if ! ip link show "$IFACE" &>/dev/null; then
    echo "ERROR: interface $IFACE does not exist"
    exit 1
fi

do_teardown() {
    tc qdisc del dev "$IFACE" ingress 2>/dev/null || true
    tc qdisc del dev "$IFACE" root 2>/dev/null || true
}

if [ "$CMD" = "teardown" ]; then
    do_teardown
    echo "wan_sim: cleared $IFACE"
    exit 0
fi

# --- setup ---
do_teardown

# Compute one-way parameters
ONE_WAY_MS=$(awk "BEGIN { printf \"%.1f\", ${RTT_MS} / 2.0 }")
ONE_WAY_LOSS=$(awk "BEGIN { printf \"%.6f\", 100.0 * (1.0 - sqrt(1.0 - ${LOSS_PCT}/100.0)) }")
ONE_WAY_JITTER=$(awk "BEGIN { printf \"%.1f\", ${JITTER_MS} / sqrt(2.0) }")

# Police burst: bw_mbps * 125 KB (1 BDP at 1000ms RTT)
BURST_KB=$(awk "BEGIN { printf \"%d\", ${BW_MBPS} * 125 }")
if [ "$BURST_KB" -lt 16 ]; then
    BURST_KB=16
fi

# Netem queue limit: 2xBDP of pkts so TCP cwnd bursts (BBR cwnd ~ 2xBDP)
# fit without tail-drop.  BDP_bytes = BW_bps * RTT_s; limit = 2xBDP/1500 + safety
NETEM_LIMIT=$(awk "BEGIN { bdp = ${BW_MBPS} * 125000.0 * ${RTT_MS} / 1000.0; printf \"%d\", int(2 * bdp / 1500 + 1000) }")
if [ "$NETEM_LIMIT" -lt 2000 ]; then
    NETEM_LIMIT=2000
fi

# Apply egress netem (delay + loss + jitter) with large queue limit
NETEM_CMD="tc qdisc add dev $IFACE root handle 1: netem delay ${ONE_WAY_MS}ms limit ${NETEM_LIMIT}"
if awk "BEGIN { exit(${ONE_WAY_LOSS} > 0.0001 ? 0 : 1) }"; then
    NETEM_CMD="$NETEM_CMD loss ${ONE_WAY_LOSS}%"
fi
if awk "BEGIN { exit(${ONE_WAY_JITTER} > 0.05 ? 0 : 1) }"; then
    NETEM_CMD="$NETEM_CMD ${ONE_WAY_JITTER}ms"
fi
echo "wan_sim($IFACE): $NETEM_CMD"
eval "$NETEM_CMD"

# Apply ingress police (bandwidth cap)
echo "wan_sim($IFACE): tc qdisc add dev $IFACE ingress"
tc qdisc add dev "$IFACE" ingress

POLICE_FILTER="tc filter add dev $IFACE parent ffff: protocol all prio 1 u32 match u32 0 0 police rate ${BW_MBPS}mbit burst ${BURST_KB}kb drop flowid :1"
echo "wan_sim($IFACE): $POLICE_FILTER"
eval "$POLICE_FILTER"

echo "wan_sim($IFACE): done (bw=${BW_MBPS}Mbps rtt=${RTT_MS}ms one_way=${ONE_WAY_MS}ms burst=${BURST_KB}kb)"
