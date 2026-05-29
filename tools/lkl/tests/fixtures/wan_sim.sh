#!/usr/bin/env bash
#
# wan_sim.sh — configure tc-based WAN simulation on a veth pair
#
# Models a physical serial WAN link: a bottleneck at exactly bw_mbps
# followed by a fixed propagation delay (one_way = rtt / 2).  htb
# shapes egress to the link rate; netem adds the propagation delay.
# htb queues excess rather than dropping, so there is no artificial
# packet loss — just the queuing delay a real serialiser would impose.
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
	#   RTT:    each side delays by rtt_ms / 2, sum = rtt_ms.
	#   Loss:   round-trip loss = 1 - (1 - p_one)^2
	#           =>  p_one = 1 - sqrt(1 - loss_pct / 100)
	#   Jitter: independent random variables add in quadrature
	#           =>  jitter_one = jitter_ms / sqrt(2)

	one_way_ms=$((rtt_ms / 2))

	# --- htb burst -----------------------------------------------------------
	# A physical serial link cannot "burst" above its line rate — every
	# bit is clocked out at exactly bw_mbps.  The burst parameter here
	# exists only to avoid kernel qdisc timer artefacts: with the default
	# burst (a few kB), the kernel's ~4 ms timer tick (HZ=250) would
	# artificially throttle a flow whose tokens are depleted, even though
	# the physical wire would happily serialise the next packet.
	#
	#   burst = bw_mbps [Mbit/s] × 500 [bytes / Mbit/s]   (4 ms of BW)
	#
	#   - 100 Mbps →   50 KB  (≈ 35 × 1500 B packets)
	#   -   1 Gbps →  500 KB
	#   -  10 Gbps →    5 MB
	#
	#   Floor: 2 × MTU ≈ 3 KB so that at least one jumbo frame fits.
	burst=$(( bw_mbps * 500 ))
	[ "$burst" -lt 3072 ] && burst=3072

	# --- netem queue limit ---------------------------------------------------
	# After htb has shaped traffic to bw_mbps, the shaped stream enters
	# the netem qdisc which holds every packet for one_way_ms.  The
	# occupancy of this "delay line" is exactly the one-way BDP:
	#
	#   BDP₁₋way = bw_mbps [Mbit/s] × one_way_ms [ms] / 8   [kB]
	#            = bw_mbps × one_way_ms × 125                  [bytes]
	#
	#   limit = ceil(BDP₁₋way / 1500) × 1.5                    [packets]
	#
	#   - 100 Mbps, 400 ms one-way →   5 MB  →  ~5 000 pkts
	#   -   1 Gbps, 100 ms one-way →  12.5 MB → ~12 500 pkts
	#   - 9.6 kbps, 750 ms one-way →   0.9 KB → floor 128 pkts (ARP safety)
	bdp_one_way=$(( bw_mbps * one_way_ms * 125 ))
	limit_pkts=$(( bdp_one_way / 1500 * 3 / 2 ))
	[ "$limit_pkts" -lt 128 ] && limit_pkts=128

	# --- per-side loss & jitter ----------------------------------------------
	p_one=$(awk -v L="$loss_pct" 'BEGIN { printf "%.4f", 100*(1 - sqrt(1 - L/100)) }')
	j_one=$(awk -v J="$jitter_ms" 'BEGIN { printf "%.2f", J / sqrt(2) }')

	netem_args="delay ${one_way_ms}ms limit ${limit_pkts}"
	loss_is_zero=$(awk -v p="$p_one" 'BEGIN { print (p <= 0.00005) ? 1 : 0 }')
	if [ "$loss_is_zero" -eq 0 ]; then
		netem_args="${netem_args} loss random ${p_one}%"
	fi
	jitter_is_zero=$(awk -v j="$j_one" 'BEGIN { print (j <= 0.005) ? 1 : 0 }')
	if [ "$jitter_is_zero" -eq 0 ]; then
		netem_args="${netem_args} ${j_one}ms"
	fi

	# --- apply ---------------------------------------------------------------
	tc qdisc del dev "$iface" root    2>/dev/null || true
	tc qdisc del dev "$iface" ingress 2>/dev/null || true

	# htb root: shape egress to bw_mbps (queues, never drops)
	tc qdisc add dev "$iface" root handle 1: htb default 1
	tc class add dev "$iface" parent 1: classid 1:1 \
		htb rate "${bw_mbps}mbit" burst "${burst}b"

	# netem child: propagation delay + optional loss/jitter
	tc qdisc add dev "$iface" parent 1:1 handle 10: netem ${netem_args}

	echo "wan_sim: iface=$iface bw=${bw_mbps}Mbps rtt=${rtt_ms}ms"
	echo "  htb: rate=${bw_mbps}Mbit burst=${burst}B"
	echo "  netem: delay=${one_way_ms}ms limit=${limit_pkts}pkts"
	echo "  loss=${p_one}% jitter=${j_one}ms"
	;;

teardown)
	tc qdisc del dev "$iface" root    2>/dev/null || true
	tc qdisc del dev "$iface" ingress 2>/dev/null || true
	;;

*)
	echo "Usage: $0 setup|teardown <iface> [bw_mbps rtt_ms [loss_pct [jitter_ms]]]"
	exit 1
	;;
esac
