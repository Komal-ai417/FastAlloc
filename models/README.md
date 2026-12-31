# R08 race models (section 10 of the audit brief)

Deterministic interleaving exploration of the allocator's concurrency
protocols on the vendored `relacy_lite` harness - the portable stand-in for
the Relacy Race Detector (dvyukov/relacy), whose headers are not available
everywhere. A model checks the PROTOCOL, not the compiled code: the library
itself is exercised by the TSan rows of CI; these models explore
interleavings a stress test may never hit.

## What a model is

- A model "thread" is a sequence of STEPS - closures over the shared model
  state. One step is the modelling granularity; it is atomic; the scheduler
  interleaves whole steps.
- One interleaving = one seed. The scheduler runs on ONE OS thread (no real
  data races, so the state is plain variables and every interleaving is
  reproducible forever: splitmix64, no platform `rand()`).
- Invariants (acyclicity, reachability, exactly-once, byte accounting) are
  predicates checked after EVERY scheduled step and at the end of the run.
- The shared state and the per-thread locals are rebuilt per run; a sweep
  of seeds explores a bounded set of interleavings (Relacy proper would
  explore all of them - that is the documented gap of the portable form).

## The models

| model | mirrors | invariant that must hold on every interleaving |
| --- | --- | --- |
| `pending_publication` | `PublishPending`'s CAS (Treiber) push and `DrainPendingReturns`' pop | the list is acyclic; every on-list node is REACHABLE from the head; published == on-list + processed |
| `partial_drain` | the ADR-001 byte-exact pending budget: the charge precedes the link; the drain takes at most K nodes and re-links the rest | parked bytes == on-list bytes + in-flight charges at every step boundary; no node lost or doubled |
| `steal` | the batch hand-off of the transfer cache (one CAS per batch, whole-batch takes) | no block counted twice (parked + executed <= total) |
| `tls_retirement` | thread exit: `SplitListByArena` + `DeferBinToPending` per arena, a reaper draining every arena | a block deferred exactly once; every queued block deferred; queues acyclic |
| `broken_publication` | the same protocol with the CAS replaced by a PLAIN STORE - the classic lost update | the harness must CATCH it: this model passes only when a violation is detected |

The broken model is the harness's own negative control: at the default
sweep it is caught in ~76% of interleavings (the race window needs two
publishers interleaving between the read and the store - a sweep of 500
seeds finds hundreds of them).

## Run them

```bash
# every model, 500 interleavings each (the ctest default)
./build/fast_alloc_race_models --model pending_publication --seeds 500
./build/fast_alloc_race_models --model partial_drain       --seeds 500
./build/fast_alloc_race_models --model steal               --seeds 500
./build/fast_alloc_race_models --model tls_retirement      --seeds 500
# the negative control: passes only when the bug IS caught
./build/fast_alloc_race_models --model broken_publication  --seeds 500

# through ctest (all five, exit-code gated)
ctest --test-dir build -R race_model --output-on-failure

# a bigger sweep and a fixed first seed reproduce exactly this run
./build/fast_alloc_race_models --model steal --first-seed 4242 --seeds 50000

# state dumps of the first violation (why did an invariant trip?)
FASTALLOC_MODEL_DEBUG=1 ./build/fast_alloc_race_models --model pending_publication
```

Exit codes: 0 = the model's verdict holds, 2 = it does not (a model that
finds nothing prints `MODEL-OK`; the broken model prints `MODEL-OK` only
when its bug was caught).

## CMake

`-DFASTALLOC_BUILD_MODELS=ON` (default) builds `fast_alloc_race_models` and
registers the five ctest entries above. MSVC builds skip the suite (nothing
platform-specific is used; the exclusion only keeps the Windows CI rows
identical to the reviewed set).

## Relationship to the real Relacy

`relacy_lite.h` is deliberately minimal: no simulated memory model (steps
are sequentially consistent and atomic), no backtracking over all
interleavings (a seed sweep instead). When the real Relacy headers are
available, the same protocols can be transcribed to `rl::var<>` threads
with `$` yields - the step lists above map 1:1 to yield points. The
harness README-level gap (all-interleaving coverage) is the reason the
CI also runs the TSan matrix rows against the compiled allocator.
