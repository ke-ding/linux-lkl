#!/usr/bin/env bash
# Generate channel baselines for all pacing_bench bandwidths.
# Must be run as root.
# Usage: sudo ./gen_all_baselines.sh
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
CHAN_BENCH="$SCRIPT_DIR/chan_bench.py"

# Full bandwidth matrix (Mbps)
BANDWIDTHS=(
    0.0096 0.032 0.064 0.128 0.256 0.512
    1 2 8 26 35 50 100 155 622
)

DURATION=30
TRIALS=3

echo "=== Generating baselines for ${#BANDWIDTHS[@]} bandwidths ==="
echo "Duration: ${DURATION}s, Trials: $TRIALS"
echo

FAILED=()

for bw in "${BANDWIDTHS[@]}"; do
    bw_str=$(printf "%.4f" "$bw" | sed 's/0*$//;s/\.$//')
    outfile="$SCRIPT_DIR/baselines/baseline_${bw_str}mbps.json"

    if [ -f "$outfile" ]; then
        echo "[SKIP] $bw_str Mbps — baseline already exists"
        continue
    fi

    echo -n "[....] $bw_str Mbps ... "
    if python3 "$CHAN_BENCH" --bw "$bw" --trials "$TRIALS" --duration "$DURATION" > /tmp/chan_bench_${bw_str}.log 2>&1; then
        echo "OK"
    else
        echo "FAILED (see /tmp/chan_bench_${bw_str}.log)"
        FAILED+=("$bw_str")
    fi

    # Clean up any leftover state
    ip netns del cb0 2>/dev/null || true
    ip netns del cb1 2>/dev/null || true
    ip link del cb-v0 2>/dev/null || true
    sleep 0.5
done

echo
echo "=== Done ==="
if [ ${#FAILED[@]} -gt 0 ]; then
    echo "Failed: ${FAILED[*]}"
fi
ls -la "$SCRIPT_DIR/baselines/"
