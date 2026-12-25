# ADR-014: Verification campaigns - race models, mutation testing, MSan, libFuzzer

## Status

All four campaigns implemented and wired into CI: the R08 race-model
suite (12/12 interleaving verdicts clean, the negative control caught),
the mutation-testing campaign (12/12 mutants killed, 100% kill score
after three test strengthenings it itself motivated), the MSan row
(clang, code-ready), and the libFuzzer target behind
`FASTALLOC_BUILD_FUZZ=libfuzzer` (clang, code-ready, corpus committed).

## The race models (section 10, first half)

- `models/relacy_lite.h`: the portable stand-in for the Relacy Race
  Detector. A model thread is a sequence of atomic STEPS; one seed = one
  deterministic interleaving on a single OS thread; invariants run after
  every step. The shared state is rebuilt per run (the state-factory
  pattern) - the first implementation leaked state across seeds and
  false-positived; that bug is documented in models/README.md.
- Five models: `pending_publication` (the Treiber CAS push + the pop,
  exactly-once, no orphans), `partial_drain` (ADR-001's bytes-before-link
  accounting, budget-exact at every step boundary), `steal` (batch
  hand-off, no double delivery), `tls_retirement` (arena-split defers,
  queues acyclic, every block reaped once) and `broken_publication` - the
  deliberate negative control (a plain store instead of the CAS) that the
  harness catches in 76% of interleavings at the default sweep.
- Verdicts at 500 and 5000 seeds: all correct models clean, the broken
  model caught in 378/500 and 3635/5000.

## The mutation campaign (section 10, second half)

- `scripts/mutation/run_mutation.py`: twelve mutants, each a single
  textual change at a reviewed decision point (size-class rounding, the
  R01 batch accounting, the R01 byte budget, the R02 slot count, the R12
  quarantine bytes, the R05 decay fraction, the R10 run detection, the
  R01 publish batch limit, the R01B group linking, the R03 shard hash,
  the page-bin pop accounting, the R04 pool cap), each with a declared
  killing test run against the mutated build.
- The campaign is a test-writing tool, not just a report: it found three
  real coverage gaps (the R01 byte exactness was only asserted modulo the
  block size; the R01B payload test did not pin span reuse; the R03 pop
  test did not check per-shard counts) and the killed-by tests were
  strengthened accordingly. Final verdict: 12/12 killed, 100%.
- Operational rules the runner encodes: the find text must be unique;
  files are restored byte-for-byte in try/finally; a mutant the compiler
  rejects counts as killed by the build; a crashing test binary counts as
  killed; an empty gtest filter selection is MISCONFIGURED, not a pass.
- One campaign run takes ~75 s locally (one configure + 12 incremental
  builds + 12 targeted test runs).

## MSan (the CI row that was missing)

The sanitizers matrix gains an `msan` row (clang + `-fsanitize=memory`):
MemorySanitizer needs every access instrumented, and the sandbox has no
clang - the row is code-ready in CI and documented as such locally. The
row runs the byte-program replay (minimal STL surface) plus test_api.

## libFuzzer

`FASTALLOC_BUILD_FUZZ=libfuzzer` builds `fast_alloc_fuzz_libfuzzer` from
`fuzz/fuzz_ops_libfuzzer.cpp` (the persistent-state harness round 1
already shipped; it was only missing the CMake door). GCC users get a
configure-time explanation and the `standalone` value (the same byte-program
core, entropy-driven). 66 corpus seeds are committed under `fuzz/corpus/`
(every opcode family, the zero-size contracts, the realloc paths, and 60
deterministic random programs). The CI row runs a 300 s campaign with
the corpus.

## Rollback

Every campaign is a CI job or a script: models/mutation jobs can be
dropped from ci.yml; the fuzz option reverts to `OFF`; the MSan row drops
from the matrix. None of it touches the library.
