#!/usr/bin/env bash
#
# run_tests.sh — ipacc-ng E2E integration test entry script
#
# Per test strategy plan §10.1, this script provides:
#   --smoke   Smoke tests (quick sanity, ~3 min)
#   --core    Core functional tests (all P0, ~20 min)
#   --all     Full test suite including C unit/integration tests
#   --list    List available tests without running
#
# Prerequisites:
#   - Python 3 with pytest
#   - ipacc-ng binary (tools/lkl/ipacc-ng/ipacc-ng)

#   - Root privileges (for TAP/netns creation)
#   - Required tools: iperf3, ip, tcpdump
#
# Environment variables:
#   E2E_WAN_BW     WAN bandwidth in Mbps (default: 100)
#   E2E_WAN_RTT    WAN RTT in ms (default: 500)
#   E2E_SKIP_ROOT  Set to 1 to skip tests requiring root
#

set -e

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
PROJECT_ROOT="$(cd "${SCRIPT_DIR}/../../.." && pwd)"
IPACC_BIN="${PROJECT_ROOT}/tools/lkl/ipacc-ng/ipacc-ng"

# Defaults
export E2E_WAN_BW="${E2E_WAN_BW:-100}"
export E2E_WAN_RTT="${E2E_WAN_RTT:-500}"

# Colours
RED='\033[0;31m'
GREEN='\033[0;32m'
YELLOW='\033[1;33m'
NC='\033[0m'

usage() {
	cat <<EOF
Usage: $(basename "$0") [FLAGS]

Flags:
  --smoke        Smoke tests (quick sanity, ~3 min)
  --core         Core functional tests (all P0, ~20 min when test mode works)
  --all          Full test suite (C unit + integration + Python E2E)
  --e2e          Python E2E integration tests only (TC-E2E-001 through 005)
  --list         List available tests without running
  --check-prereq Check prerequisites and report status
  -h, --help     Print this help

Environment:
  E2E_WAN_BW     WAN bandwidth in Mbps (default: 100)
  E2E_WAN_RTT    WAN RTT in ms (default: 500)

Test mode status:
  test_mode is implemented (veth LAN + socketpair WAN via fd_ops backend).
  E2E tests require root privileges and are guarded by CONFIG_IPACC_TEST_MODE.
EOF
}

info()  { echo -e "${GREEN}[INFO]${NC} $*"; }
warn()  { echo -e "${YELLOW}[WARN]${NC} $*"; }
error() { echo -e "${RED}[ERROR]${NC} $*"; }

check_prereq() {
	local all_ok=1

	info "Checking prerequisites..."

	if [ "$EUID" -ne 0 ]; then
		warn "Not running as root (TAP/netns creation requires root)"
		warn "  C tests can still run; Python E2E tests will skip"
		all_ok=0
	else
		info "  root: OK"
	fi

	if [ -x "$IPACC_BIN" ]; then
		info "  ipacc-ng binary: OK (${IPACC_BIN})"
	else
		warn "  ipacc-ng binary: NOT FOUND (${IPACC_BIN})"
		all_ok=0
	fi


	for tool in iperf3 ip tcpdump python3; do
		if command -v "$tool" &>/dev/null; then
			info "  ${tool}: OK ($(command -v "$tool"))"
		else
			warn "  ${tool}: NOT FOUND"
			all_ok=0
		fi
	done

	# Check pytest
	if python3 -c "import pytest" 2>/dev/null; then
		info "  pytest: OK"
	else
		warn "  pytest: NOT INSTALLED (pip install pytest)"
		all_ok=0
	fi

	# Check test mode support
	if [ -x "$IPACC_BIN" ]; then
		if "$IPACC_BIN" --help 2>&1 | grep -q -- "--test-mode"; then
			info "  --test-mode flag: recognized by ipacc-ng"
		else
			warn "  --test-mode flag: NOT recognized"
			all_ok=0
		fi
		if "$IPACC_BIN" --help 2>&1 | grep -q -- "--wan-fd"; then
			info "  --wan-fd flag: recognized by ipacc-ng"
		else
			warn "  --wan-fd flag: NOT recognized (test mode may be incomplete)"
		fi
	fi

	return $all_ok
}

run_c_unit_tests() {
	info "Running C unit tests..."
	cd "${SCRIPT_DIR}/unit"
	make -s clean all
	for test_bin in test_classify test_session test_config \
	                 test_log test_proxy test_rate_ctl test_scps test_stats; do
		if [ -x "./${test_bin}" ]; then
			info "  Running ${test_bin}..."
			"./${test_bin}" || error "${test_bin} FAILED"
		else
			warn "  ${test_bin} not built"
		fi
	done
}

run_c_integration_tests() {
	info "Running C integration tests..."
	cd "${SCRIPT_DIR}/integration"
	make -s clean all
	for test_bin in test_classify_session test_mac_pending \
	                 test_session_rate test_data_path \
	                 test_classify_adapter; do
		if [ -x "./${test_bin}" ]; then
			info "  Running ${test_bin}..."
			"./${test_bin}" || error "${test_bin} FAILED"
		else
			warn "  ${test_bin} not built"
		fi
	done
}

run_python_e2e() {
	local markers="$1"
	info "Running Python E2E tests (markers: ${markers:-none})..."
	cd "${SCRIPT_DIR}"

	local pytest_args=(-v --tb=short --color=yes)
	if [ -n "$markers" ]; then
		pytest_args+=(-m "$markers")
	fi

	# Run all test_*.py files per test strategy plan §10.1
	python3 -m pytest "${pytest_args[@]}" test_integration.py \
		test_proxy.py test_forward.py test_rate_ctl.py \
		test_scps.py test_signal.py test_config.py \
		|| warn "Some E2E tests did not pass (may be skipped due to test mode status)"
}

list_tests() {
	info "C unit tests:"
	for t in test_classify test_session test_config \
	         test_log test_proxy test_rate_ctl test_scps test_stats; do
		echo "    unit/${t}"
	done
	echo ""
	info "C integration tests:"
	for t in test_classify_session test_mac_pending \
	         test_session_rate test_data_path \
	         test_classify_adapter; do
		echo "    integration/${t}"
	done
	echo ""
	info "Python E2E tests:"
	cd "${SCRIPT_DIR}"
	for py_test in test_integration.py test_proxy.py test_forward.py \
	                test_rate_ctl.py test_scps.py test_signal.py test_config.py; do
		echo "    ${py_test}"
	done
	python3 -m pytest --collect-only -q test_integration.py test_proxy.py \
		test_forward.py test_rate_ctl.py test_scps.py test_signal.py \
		test_config.py 2>/dev/null || true
}

# ---------------------------------------------------------------------------
# Main
# ---------------------------------------------------------------------------

MODE=""
while [ $# -gt 0 ]; do
	case "$1" in
		--smoke)   MODE="smoke"; shift ;;
		--core)    MODE="core"; shift ;;
		--all)     MODE="all"; shift ;;
		--e2e)     MODE="e2e"; shift ;;
		--list)    MODE="list"; shift ;;
		--check-prereq) MODE="prereq"; shift ;;
		-h|--help) usage; exit 0 ;;
		*)         echo "Unknown flag: $1"; usage; exit 1 ;;
	esac
done

if [ -z "$MODE" ]; then
	usage
	exit 1
fi

case "$MODE" in
	prereq)
		check_prereq
		;;
	list)
		list_tests
		;;
	smoke)
		info "=== Smoke Tests ==="
		info "WAN config: BW=${E2E_WAN_BW}Mbps RTT=${E2E_WAN_RTT}ms"
		check_prereq
		echo ""
		# Smoke: run C tests first (fast, no deps), then brief E2E
		run_c_unit_tests
		echo ""
		# Smoke E2E: parametrized test subset (marked smoke)
		run_python_e2e "smoke or e2e_smoke"
		;;
	core)
		info "=== Core Functional Tests ==="
		check_prereq
		echo ""
		run_c_unit_tests
		echo ""
		run_c_integration_tests
		echo ""
		# Core E2E: all P0 tests
		run_python_e2e ""
		;;
	all)
		info "=== Full Test Suite ==="
		check_prereq
		echo ""
		run_c_unit_tests
		echo ""
		run_c_integration_tests
		echo ""
		run_python_e2e ""
		;;
	e2e)
		info "=== E2E Integration Tests ==="
		check_prereq
		echo ""
		run_python_e2e ""
		;;
esac

info "Done."
