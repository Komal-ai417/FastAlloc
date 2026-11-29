#!/usr/bin/env bash
# ============================================================================
# run_matrix.sh — FastAlloc cross-allocator benchmark matrix driver
# ----------------------------------------------------------------------------
# Usage:  ./run_matrix.sh [jsonl_out] [reps]
# Env:    BENCH_SUITE  (path to the bench_suite binary; default: ../../build*/bench_suite)
#         JEMALLOC_SO  (path to libjemalloc. Unset: the system libjemalloc.so.2
#                       is looked up. Empty: the jemalloc column is skipped.)
#         MIMALLOC_SO  (path to libmimalloc. Empty or unset: the mimalloc column
#                       is skipped.)
#         OPS          (override per-run op count;      default: workload default)
#         THREADS      (space-separated thread list;    default: "1 2 4")
#
# Methodology safeguards:
#   * one allocator per process (RSS / ru_maxrss isolation)
#   * allocator launch order ROTATES per workload (drift decorrelation)
#   * every (allocator, workload, threads) cell: warmup + N timed reps,
#     analyzer takes the median; every block checksum-verified on free
#   * a run that fails is retried once; a cell that fails twice is recorded
#
# Exit status: 0 when every cell passed; 1 when a preload library is missing,
#   a cell failed twice, or bench_suite printed a corruption indicator
#   ([fastalloc-invariant], [bench-guard], [bench-trap]). Failures are listed
#   in matrix_failures.txt, the complete console output of every run in
#   matrix_runs.log.
#
# A preload library that does not exist is an error, not an empty column: the
# dynamic loader ignores a preload it cannot open, so the run would complete
# under the C library's allocator and be recorded under the preload's name.
#
# Suggested analyzer: python3 analyze.py results.jsonl
# ============================================================================
set -u -o pipefail
BENCH="${BENCH_SUITE:-$(ls -1 ../*/bench_suite ../build*/bench_suite ./bench_suite 2>/dev/null | head -1)}"
OUT="${1:-bench_results.jsonl}"
REPS="${2:-5}"
FAILS=matrix_failures.txt
LOG=matrix_runs.log
CORRUPTION='\[fastalloc-invariant\]|\[bench-guard\]|\[bench-trap\]'

# JEMALLOC_SO, when set, is taken as given (empty included). When it is not
# set at all, the system library is located through the loader cache.
JEM="${JEMALLOC_SO:-}"
if [ -z "${JEMALLOC_SO+x}" ]; then
    JEM="$(ldconfig -p 2>/dev/null | awk '/libjemalloc\.so\.2 /{print $NF; exit}')"
    [ -z "$JEM" ] && JEM=/lib/x86_64-linux-gnu/libjemalloc.so.2
fi
MI="${MIMALLOC_SO:-}"
OPS="${OPS:-0}"
THREADS_L="${THREADS:-1 2 4}"

if [ -z "$BENCH" ] || [ ! -x "$BENCH" ]; then
    echo "bench_suite binary not found; build it first:" >&2
    echo "  cmake -B build -DFASTALLOC_BUILD_TESTS=OFF -DFASTALLOC_BUILD_BENCHMARKS=ON" >&2
    echo "  cmake --build build --target bench_suite" >&2
    exit 1
fi
if [ -n "$JEM" ] && [ ! -f "$JEM" ]; then
    echo "JEMALLOC_SO=$JEM not found; install libjemalloc2, point JEMALLOC_SO at it, or set JEMALLOC_SO= to skip the column" >&2
    exit 1
fi
if [ -n "$MI" ] && [ ! -f "$MI" ]; then
    echo "MIMALLOC_SO=$MI not found; point MIMALLOC_SO at libmimalloc, or set MIMALLOC_SO= to skip the column" >&2
    exit 1
fi
echo "bench_suite: $BENCH"
echo "jemalloc:    ${JEM:-(column skipped)}"
echo "mimalloc:    ${MI:-(column skipped)}"

touch "$OUT"
# A resumed run (records already present) keeps its failure and log files.
[ -s "$OUT" ] || { : > "$FAILS"; : > "$LOG"; }
have() { grep -q "\"label\":\"$1\",\"workload\":\"$2\",\"threads\":$3," "$OUT"; }

run_one() {  # alloc label preload workload threads
    local alloc="$1" label="$2" preload="$3" wl="$4" th="$5"
    have "$label" "$wl" "$th" && return 0
    echo ">>> $label $wl T=$th"
    local rc=0 attempt ops_arg=""
    [ "$OPS" != "0" ] && ops_arg="--ops $OPS"
    for attempt in 1 2; do
        if [ -n "$preload" ]; then
            LD_PRELOAD="$preload" "$BENCH" --alloc "$alloc" --label "$label" \
                --workload "$wl" --threads "$th" --reps "$REPS" $ops_arg --json "$OUT" 2>&1 | tee -a "$LOG"
        else
            "$BENCH" --alloc "$alloc" --label "$label" \
                --workload "$wl" --threads "$th" --reps "$REPS" $ops_arg --json "$OUT" 2>&1 | tee -a "$LOG"
        fi
        rc=$?
        [ $rc -eq 0 ] && break
        echo "  !! attempt $attempt failed rc=$rc (42=checksum fail)" >&2
    done
    [ $rc -ne 0 ] && echo "$label $wl T=$th rc=$rc" >> "$FAILS"
    return 0
}

WORKLOADS=(tiny small-mixed random-1-4096 ramp churn cache-thrash cross-thread thread-churn large realloc-grow overhead)
ALLOCS=(glibc jemalloc mimalloc fast)   # a column without its library is skipped
IDX=0
for wl in "${WORKLOADS[@]}"; do
    for th in $THREADS_L; do
        case $(( IDX % 4 )) in   # rotate start order per workload
            0) ORDER=(glibc jemalloc mimalloc fast) ;;
            1) ORDER=(jemalloc mimalloc fast glibc) ;;
            2) ORDER=(mimalloc fast glibc jemalloc) ;;
            3) ORDER=(fast glibc jemalloc mimalloc) ;;
        esac
        for a in "${ORDER[@]}"; do
            case $a in
                glibc)    run_one std glibc    ""   "$wl" "$th" ;;
                jemalloc) [ -n "$JEM" ] && run_one std jemalloc "$JEM" "$wl" "$th" ;;
                mimalloc) [ -n "$MI" ] && run_one std mimalloc "$MI" "$wl" "$th" ;;
                fast)     run_one fast FastAlloc ""   "$wl" "$th" ;;
            esac
        done
    done
    IDX=$((IDX + 1))
done
echo "done: $(wc -l < "$OUT") records in $OUT"

# The allocator rejecting a pointer it was handed, or a write into a frozen
# page of the benchmark, means corruption even when the process exited 0.
if grep -q -E "$CORRUPTION" "$LOG"; then
    echo "bench_suite printed a corruption indicator (see $LOG)" >> "$FAILS"
    grep -n -E "$CORRUPTION" "$LOG" | head -40
fi
if [ -s "$FAILS" ]; then
    echo "FAILURES:"
    cat "$FAILS"
    exit 1
fi
exit 0
