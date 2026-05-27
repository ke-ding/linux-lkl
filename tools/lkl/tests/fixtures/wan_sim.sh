#!/usr/bin/env bash
#
# wan_sim.sh — configure tc-based WAN simulation on a veth pair
#
# Applies bandwidth (police), delay (netem), loss, and jitter to a
# veth interface using kernel traffic control.  veth bypasses the
# egress qdisc layer so bandwidth is enforced via ingress police and
# delay/loss/jitter via netem on the peer.
#
# Usage:
#   wan_sim.sh setup <iface> <bw_mbps> <rtt_ms> [loss_pct] [jitter_ms]
#   wan_sim.sh teardown <iface>
#
set -e

cmd="$1"
iface="$2"
shift 2 2>/dev/null || true

case "$cmd" in
setup)
	bw_mbps="$1"
	rtt_ms="$2"
	loss_pct="${3:-0.0}"
	jitter_ms="${4:-0}"

	# --- per-side derivations ------------------------------------------------
	# The user supplies *round-trip* parameters.  Each veth end applies
	# half of the delay and the per-side equivalents of loss / jitter so
	# that a packet traversing both ends sees the exact configured values.
	#
	#   RTT:  each side delays by rtt_ms / 2, sum = rtt_ms.
	#   Loss: round-trip loss = 1 - (1 - p_one)^2
	#         =>  p_one = 1 - sqrt(1 - loss_pct / 100)
	#   Jitter: independent random variables add in quadrature
	#           =>  jitter_one = jitter_ms / sqrt(2) ≈ jitter_ms * 0.7071

	one_way_ms=$((rtt_ms / 2))
	burst_kb=$((bw_mbps * 125))  # burst = 1/8 of rate in bytes -> kbit

	# per-side loss (floating-point via awk)
	p_one=$(awk -v L="$loss_pct" 'BEGIN { printf "%.4f", 100*(1 - sqrt(1 - L/100)) }')
	# per-side jitter (floating-point via awk)
	j_one=$(awk -v J="$jitter_ms" 'BEGIN { printf "%.2f", J / sqrt(2) }')

	# --- 1. netem: one-way delay + per-side loss + per-side jitter ----------
	netem_args="delay ${one_way_ms}ms"
	# Only add loss when round-trip loss > 0 and p_one > 0
	loss_is_zero=$(awk -v p="$p_one" 'BEGIN { print (p <= 0.00005) ? 1 : 0 }')
	if [ "$loss_is_zero" -eq 0 ]; then
		netem_args="${netem_args} loss random ${p_one}%"
	fi
	# Only add jitter when round-trip jitter > 0 and j_one > 0
	jitter_is_zero=$(awk -v j="$j_one" 'BEGIN { print (j <= 0.005) ? 1 : 0 }')
	if [ "$jitter_is_zero" -eq 0 ]; then
		netem_args="${netem_args} ${j_one}ms"
	fi

	tc qdisc replace dev "$iface" root netem ${netem_args}

	# --- 2. ingress police: bandwidth (independent per direction) ------------
	tc qdisc add dev "$iface" handle ffff: ingress 2>/dev/null || true
	tc filter replace dev "$iface" parent ffff: protocol ip prio 1 u32 \
		match u32 0 0 \
		police rate "${bw_mbps}mbit" burst "${burst_kb}k" \
		drop flowid :1

	echo "wan_sim: iface=$iface bw=${bw_mbps}Mbps rtt=${rtt_ms}ms loss=${loss_pct}%->${p_one}% jitter=${jitter_ms}ms->${j_one}ms"
	;;

teardown)
	tc qdisc del dev "$iface" root 2>/dev/null || true
	tc qdisc del dev "$iface" ingress 2>/dev/null || true
	;;

*)
	echo "Usage: $0 setup|teardown <iface> [bw_mbps rtt_ms [loss_pct [jitter_ms]]]"
	exit 1
	;;
esac
