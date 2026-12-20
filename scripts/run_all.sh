#!/usr/bin/env bash
set -euo pipefail

# Full benchmark sweep:
#   1. Main sweep (results/sweep.csv):
#        locks = pthread, tas, ticket, mcs, cna, adaptive_cna
#   2. Ablation sweep (results/ablation.csv):
#        adaptive_cna (full) vs acna_no_lowpath vs acna_no_batch vs acna_no_starve
#
# All parameters can be overridden via environment variables:
#   DURATION=0.3 WARMUP=0.1 RUNS=5 ./scripts/run_all.sh

ROOT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
cd "$ROOT_DIR"

BENCH="${BENCH:-./build/bench}"
OUT_CSV="${OUT_CSV:-results/sweep.csv}"
ABL_CSV="${ABL_CSV:-results/ablation.csv}"

LOCKS="${LOCKS:-pthread tas ticket mcs cna adaptive_cna}"
THREADS="${THREADS:-1 2 4 8 16 32}"
# short=50ns, medium=500ns, long=5000ns
CS_LIST="${CS_LIST:-50 500 5000}"
NCS_NS="${NCS_NS:-100}"
DURATION="${DURATION:-0.3}"
WARMUP="${WARMUP:-0.1}"
RUNS="${RUNS:-5}"
PER_CMD_TIMEOUT="${PER_CMD_TIMEOUT:-30}"
SKIP_ABLATION="${SKIP_ABLATION:-0}"

# Always ensure base benchmark binary and object files are up to date.
make all

mkdir -p "$(dirname "$OUT_CSV")" "$(dirname "$ABL_CSV")"
rm -f "$OUT_CSV" "$ABL_CSV"

read -r -a LOCK_ARR <<< "$LOCKS"
read -r -a THREAD_ARR <<< "$THREADS"
read -r -a CS_ARR <<< "$CS_LIST"

echo "[run_all] === Main Sweep ==="
echo "[run_all] locks=($LOCKS)"
echo "[run_all] threads=($THREADS) | cs_ns=($CS_LIST) | ncs_ns=$NCS_NS"
echo "[run_all] duration=${DURATION}s | warmup=${WARMUP}s | runs=$RUNS | out=$OUT_CSV"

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

if [[ "$SKIP_ABLATION" == "1" ]]; then
    echo "[run_all] SKIP_ABLATION=1, done! Main CSV saved to $OUT_CSV"
    exit 0
fi

echo "[run_all] === Building Ablation Binaries ==="
CFLAGS_BASE="-O2 -Wall -Wextra -pthread -std=c11 -D_GNU_SOURCE -Iinclude"
COMMON_OBJS="build/bench_obj/bench.o build/bench_obj/stats.o build/bench_obj/histogram.o \
build/locks/cna.o build/locks/mcs.o build/locks/pthread_lock.o build/locks/spin_tas.o \
build/locks/ticket.o build/topology.o"

build_ablation() {
    local name="$1"
    local flags="$2"
    gcc $CFLAGS_BASE $flags -c src/locks/adaptive_cna.c -o "build/locks/${name}.o"
    gcc $CFLAGS_BASE $COMMON_OBJS "build/locks/${name}.o" -o "build/bench_${name}" -pthread -lnuma
}

build_ablation "acna_no_lowpath" "-DADAPT_LOWPATH=0"
build_ablation "acna_no_batch"   "-DADAPT_BATCH=0"
build_ablation "acna_no_starve"  "-DADAPT_STARVE=0"

# Seed ablation CSV with adaptive_cna (full) + cna reference rows from sweep.csv
python3 - "$OUT_CSV" "$ABL_CSV" <<'PY'
import sys, pandas as pd
src, dst = sys.argv[1], sys.argv[2]
df = pd.read_csv(src)
keep = df[df["lock"].isin(["adaptive_cna", "cna"])].copy()
keep.to_csv(dst, index=False)
PY

ABL_VARIANTS=("acna_no_lowpath" "acna_no_batch" "acna_no_starve")
ABL_THREADS="${ABL_THREADS:-4 8 12}"
read -r -a ABL_THREAD_ARR <<< "$ABL_THREADS"

echo "[run_all] === Ablation Sweep ==="
echo "[run_all] variants=(${ABL_VARIANTS[*]}) | threads=($ABL_THREADS) | cs_ns=($CS_LIST)"
echo "[run_all] out=$ABL_CSV"

ABL_TOTAL=$(( ${#ABL_VARIANTS[@]} * ${#ABL_THREAD_ARR[@]} * ${#CS_ARR[@]} ))
ABL_IDX=0
TMP_CSV="$(mktemp)"
trap 'rm -f "$TMP_CSV"' EXIT

for cs in "${CS_ARR[@]}"; do
    for nthreads in "${ABL_THREAD_ARR[@]}"; do
        for variant in "${ABL_VARIANTS[@]}"; do
            ABL_IDX=$((ABL_IDX + 1))
            echo "[run_all] ablation ($ABL_IDX/$ABL_TOTAL) variant=$variant threads=$nthreads cs=${cs}ns runs=$RUNS"
            rm -f "$TMP_CSV"
            if timeout "$PER_CMD_TIMEOUT" "./build/bench_${variant}" \
                --lock "adaptive_cna" \
                --threads "$nthreads" \
                --cs "$cs" \
                --ncs "$NCS_NS" \
                --duration "$DURATION" \
                --warmup "$WARMUP" \
                --runs "$RUNS" \
                --csv "$TMP_CSV"; then
                if [[ -f "$TMP_CSV" ]]; then
                    tail -n +2 "$TMP_CSV" | sed "s/^adaptive_cna,/${variant},/" >> "$ABL_CSV"
                fi
            else
                rc=$?
                echo "[run_all] WARNING: variant=$variant threads=$nthreads cs=${cs}ns failed/timed out (exit=$rc)" >&2
            fi
        done
    done
done

echo "[run_all] done! Main CSV: $OUT_CSV | Ablation CSV: $ABL_CSV"
