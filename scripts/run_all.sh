#!/usr/bin/env bash
set -euo pipefail

# Sweep baseline locks across thread counts and critical-section lengths.
# All parameters can be overridden via environment variables for quick smoke runs:
#   DURATION=0.2 WARMUP=0.05 RUNS=2 ./scripts/run_all.sh

ROOT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
cd "$ROOT_DIR"

BENCH="${BENCH:-./build/bench}"
OUT_CSV="${OUT_CSV:-results/sweep.csv}"

LOCKS="${LOCKS:-pthread tas ticket mcs cna}"
THREADS="${THREADS:-1 2 4 8 16 32}"
# short=50ns, medium=500ns, long=5000ns
CS_LIST="${CS_LIST:-50 500 5000}"
NCS_NS="${NCS_NS:-100}"
DURATION="${DURATION:-1.0}"
WARMUP="${WARMUP:-0.2}"
RUNS="${RUNS:-5}"
PER_CMD_TIMEOUT="${PER_CMD_TIMEOUT:-60}"

if [[ ! -x "$BENCH" ]]; then
    echo "[run_all] building $BENCH..."
    make build/bench
fi

mkdir -p "$(dirname "$OUT_CSV")"
rm -f "$OUT_CSV"

echo "[run_all] locks=($LOCKS)"
echo "[run_all] threads=($THREADS)"
echo "[run_all] cs_ns=($CS_LIST) | ncs_ns=$NCS_NS | duration=${DURATION}s | warmup=${WARMUP}s | runs=$RUNS"
echo "[run_all] output=$OUT_CSV"

read -r -a LOCK_ARR <<< "$LOCKS"
read -r -a THREAD_ARR <<< "$THREADS"
read -r -a CS_ARR <<< "$CS_LIST"

TOTAL=$(( ${#LOCK_ARR[@]} * ${#THREAD_ARR[@]} * ${#CS_ARR[@]} ))
IDX=0

for cs in "${CS_ARR[@]}"; do
    for nthreads in "${THREAD_ARR[@]}"; do
        for lock in "${LOCK_ARR[@]}"; do
            IDX=$((IDX + 1))
            echo "[run_all] ($IDX/$TOTAL) lock=$lock threads=$nthreads cs=${cs}ns runs=$RUNS"
            if ! timeout "$PER_CMD_TIMEOUT" "$BENCH" \
                --lock "$lock" \
                --threads "$nthreads" \
                --cs "$cs" \
                --ncs "$NCS_NS" \
                --duration "$DURATION" \
                --warmup "$WARMUP" \
                --runs "$RUNS" \
                --csv "$OUT_CSV"; then
                rc=$?
                echo "[run_all] WARNING: lock=$lock threads=$nthreads cs=${cs}ns failed/timed out (exit=$rc)" >&2
            fi
        done
    done
done

echo "[run_all] done! CSV saved to $OUT_CSV"
