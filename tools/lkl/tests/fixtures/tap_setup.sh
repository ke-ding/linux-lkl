#!/usr/bin/env bash
#
# tap_setup.sh — Create and configure TAP devices for testing
#
# Per test strategy plan §3.2 and Appendix A, this script creates
# TAP devices and configures network namespaces for E2E testing.
#
# Usage:
#   tap_setup.sh create <tap_name> <netns> <ip_addr>/<prefix>
#   tap_setup.sh destroy <tap_name> <netns>
#
# Examples:
#   tap_setup.sh create ipacc-tap0 client_ns 10.0.0.1/24
#   tap_setup.sh destroy ipacc-tap0 client_ns
#

set -e

usage() {
	echo "Usage: $0 create <tap_name> <netns> <ip_addr>/<prefix>"
	echo "       $0 destroy <tap_name> <netns>"
	exit 1
}

[ $# -lt 2 ] && usage

ACTION="$1"
TAP_NAME="$2"
NETNS="$3"

create_tap() {
	local tap="$1"
	local ns="$2"
	local ip="$3"

	echo "Creating TAP device: ${tap} in netns ${ns} with IP ${ip}"

	# Create TAP in root namespace
	ip tuntap add dev "$tap" mode tap
	ip link set "$tap" up

	# Create network namespace if it doesn't exist
	if ! ip netns list | grep -q "^${ns}\b"; then
		ip netns add "$ns"
		ip netns exec "$ns" ip link set lo up
	fi

	# Move TAP into the namespace
	ip link set "$tap" netns "$ns"

	# Configure IP and bring up inside namespace
	ip netns exec "$ns" ip addr add "$ip" dev "$tap"
	ip netns exec "$ns" ip link set "$tap" up

	echo "Done. TAP ${tap} ready in netns ${ns}"
}

destroy_tap() {
	local tap="$1"
	local ns="$2"

	echo "Destroying TAP device: ${tap} and netns ${ns}"

	# Deleting the netns removes the TAP
	ip netns del "$ns" 2>/dev/null || true

	# If TAP still exists in root ns, remove it
	ip link del "$tap" 2>/dev/null || true

	echo "Done."
}

case "$ACTION" in
	create)
		[ $# -lt 4 ] && usage
		create_tap "$TAP_NAME" "$NETNS" "$4"
		;;
	destroy)
		destroy_tap "$TAP_NAME" "$NETNS"
		;;
	*)
		usage
		;;
esac
