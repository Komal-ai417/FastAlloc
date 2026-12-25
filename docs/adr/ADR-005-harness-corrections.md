# ADR-005: Measurement-harness corrections (adopted)

## Status

Adopted. Implemented and verified in this change set.

## Context

Four measurement defects were live at the working base (820cfcd), verified
by direct execution:

1. **B1b — realloc-grow worker labeling.** `run_realloc_grow(rep_ops)`
   ignored `g_cfg.threads`; `run_matrix.sh` and `bench_compare.py` drive
   realloc-grow at T=1,2,4, producing three JSON labels over identical
   single-threaded work.
2. **B4b — cross-thread interval gate.** The timer opened (`t0 = now_ns()`)
   only after all producer threads had been constructed; producer 0 could
   complete a large share of its blocks before the interval opened, and that
   work escaped the measurement (inflating ops/s).
3. **N1 — CTest exit-code gating.** Empirically verified: a binary that
   prints `FUZZ-CLEAN` and then exits 3 PASSES a CTest entry whose only gate
   is `PASS_REGULAR_EXPRESSION "FUZZ-CLEAN"`. Both fuzz smoke entries used
   exactly that pattern.
4. **Fuzz-core contracts unpinned.** The input-lifetime equivalence
   (persistent shadow AND handle order) had no regression test.

## Decision (what changed)

1. `run_realloc_grow` now takes the thread count and runs T independent
   geometric growth chains through `run_threaded`'s ready/start gate;
   completed realloc calls and non-empty worker IDs are counted and reported
   in the note (`x/T workers, C/R reallocs`). The untimed full-payload
   replay stays single-threaded and untimed.
2. `run_cross_thread` gates producers AND the consumer on a common
   `GateDone`; the interval opens only after every participant is ready, and
   every producer records its first-push timestamp. A first push before t0
   fails the checksum exactly like a corrupted payload. A new
   `cross_thread_gate_selftest()` proves both directions: with a deliberately
   delayed producer (100 ms pre-gate) and a very small input, all first
   pushes stay inside [t0,t1]; a t0 artificially advanced past the first
   push is flagged (negative control).
3. `cmake/RequireCleanExit.cmake` wraps the two fuzz smoke entries and the
   new `bench_suite_self_test` entry: the child must exit 0 AND print its
   clean marker; otherwise the test fails with the child's output preserved.
4. `tests/test_fuzz_core.cpp` (7 cases, `fast_alloc_fuzz_tests`): input
   lifetime equivalence ({01} then {60} == {01 60}), sized-free reachability
   across inputs, realloc reachability, bounded-persistence drain at
   `kMaxLiveSlots`, marker negative control, zero-work input, mixed-program
   campaign with zero-size ops.

## Evidence

- `bench_suite --self-test` exit 0 with both self-tests OK (corrupted chain
  detected: 231 hits; gate: 8/8 producers inside interval, advanced-t0 flag
  active).
- realloc-grow T=1 note `1/1 workers, 5000/5000 reallocs`; T=4 note
  `4/4 workers, 5000/5000 reallocs` — no longer three labels for one
  thread's work.
- cross-thread T=4 runs checksum OK under the gate with the first-push
  guard armed.
- `/tmp/ctcheck` experiment: marker+exit 3 passed the old
  PASS_REGULAR_EXPRESSION gate and fails the new wrapper.
- `fast_alloc_fuzz_tests`: 7/7 passed (Release and instrumented Debug).

## Trade-offs and rollback

The gate adds one barrier synchronization per cross-thread rep (producers
and consumer arrive before timing) — the same cost `run_threaded` already
pays for every other multi-thread workload, so cross-thread numbers become
comparable with the rest of the suite instead of being systematically
optimistic. Realloc-grow T>1 now performs real parallel work: numbers are
not comparable with pre-change T>1 records (which were mislabeled
single-thread work) — that is the point of the fix. Rollback = revert this
commit; no public API or allocator behaviour changed.
