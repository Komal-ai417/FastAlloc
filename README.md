<div align="center">
  <h1>FastAlloc</h1>
  <p><b>A High-Performance, Thread-Safe C++ Memory Allocator</b></p>
  
  [![License: MIT](https://img.shields.io/badge/License-MIT-blue.svg)](LICENSE)
  [![C++17](https://img.shields.io/badge/C++-17-blue.svg)]()
  [![Platform: Windows | Linux](https://img.shields.io/badge/Platform-Windows%20%7C%20Linux-lightgray.svg)]()
  [![CI](https://img.shields.io/badge/CI-GitHub%20Actions-2088FF.svg)](.github/workflows/ci.yml)
</div>

<br>

**FastAlloc** is a custom-built, ultra-low-latency memory allocator designed as a drop-in replacement for standard `malloc` and `free`. By combining platform-native Thread-Local Storage (TLS) caching with targeted lock-free structures and bounded OS-memory caching, FastAlloc reduces allocator overhead under heavy multi-threaded contention. It ships with a full memory-safety instrumentation mode, a Google Test suite of 178 cases in Release (252 including the audit suite) and 199 under `FASTALLOC_DEBUG` (plus 18 `new`/`delete`-override cases behind `FASTALLOC_OVERRIDE_NEW`), sanitizer-clean (ASan/UBSan/TSan/LSan) verification in CI, a randomized **differential fuzz campaign against the C library allocator**, a **cycle-level RDTSC latency harness**, and a one-command cross-allocator benchmark verdict tool. See [docs/qa_report.md](docs/qa_report.md) for the QA audit and [docs/fastalloc_review.md](docs/fastalloc_review.md) for the current review ledger.

---

## Key Features & Architecture

FastAlloc is engineered for extreme multi-core scalability:

- **Wait-Free Fast Path:** Utilizing platform-native TLS (FLS on Windows, Pthreads on Linux), thread-specific caches allow the vast majority of allocations and deallocations to bypass mutex locks completely.
- **Adaptive Slab Sizing:** OS-level memory mappings scale dynamically based on allocation size. Small objects use 64KB slabs, while larger objects scale up to 128KB (and up to 2MB dynamically). This balances throughput with memory efficiency, saving massive amounts of virtual memory versus fixed-density slabs.
- **Lock-Free Memory Handoff:** Returning memory to other arenas is handled via isolated, lock-free MPSC (Multi-Producer, Single-Consumer) pending queues (`std::atomic::compare_exchange_weak`), eliminating O(N²) lock contention when threads deallocate cross-thread.
- **Aggressive Memory Unmapping:** FastAlloc returns empty slabs to the OS aggressively (page-span cache with capped retention), keeping the footprint often smaller than the system `malloc` — measured 16 MB retained after purging a 1M-object workload vs 46.7 / 171.8 / 552.2 MB for glibc / jemalloc / mimalloc.
- **Bounded Work Under Locks:** page-cache insertions, the mapping of a new slab and the release of an emptied slab run under the short per-bin or per-class arena locks, so a slow page mapping stalls only that one (class, arena) stripe while the other classes and arenas stay available. Moving slab mapping and span release out of the locks is tracked as future work (documented in `docs/technical_design.md`).
- **Exponential Spinlock Backoff:** Global stripe locks implement hardware-aware backoff (using `_mm_pause()` / `__builtin_ia32_pause()`) and `std::this_thread::yield()`, drastically improving stability under extreme contention.
- **Memory-Safety Instrumentation (`FASTALLOC_DEBUG`):** front canaries, rear red zones, freed-block poisoning (use-after-free detection), slab/large-header magic validation, an exact allocation registry with double-free/invalid-free detection, leak reporting, a full statistics API and level-gated logging — all compiled out in release builds.
- **Deterministic OOM Behaviour:** allocation failure returns `nullptr` cleanly; the allocator stays usable (verified by an OOM-injection test seam).
- **Bounded Retention:** the page-span cache is capped (2 MB per bin / 64 MB global, tunable) instead of retaining up to ~8 GB; `fast_alloc_purge()` returns everything to the OS on demand.
- **Aligned Allocation:** `fast_aligned_alloc` for alignments up to 4096 bytes; `fast_realloc` preserves them.
- **In-Place Large Realloc:** large blocks grow via `mremap` (Linux) and shrink by releasing tail pages, instead of always copying.
- **Tested Concurrency:** the cross-thread MPSC handoff, thread-exit flush and 8-thread contended churn are verified under ThreadSanitizer with zero races.

## System Architecture

```mermaid
flowchart TD
    User[Thread Allocations] -->|Wait-Free| TLS[Native TLS Cache]
    User -->|Size > 8KB| OS
    
    subgraph FastAlloc Core
        TLS -->|Batch Fetch & Evict| GH{Global Heap\n16 Arenas}
        GH -.->|Lock-Free Handoff| TLS
        
        GH <-->|Small Classes| S1[Slab 64KB - 256 blocks]
        GH <-->|Medium Classes| S2[Slab 128KB - 128 blocks]
        GH <-->|Large Classes| S3[Slab 128KB - 32 blocks]
    end
    
    S1 <-->|Map / Unmap| OS[OS Virtual Memory]
    S2 <-->|Map / Unmap| OS
    S3 <-->|Map / Unmap| OS
```

## Quick Start

FastAlloc is built using CMake and requires **C++17** or higher.

### Building from Source

#### Linux / macOS
```bash
git clone https://github.com/Komal-ai417/FastAlloc.git
cd FastAlloc
cmake -B build
cmake --build build --config Release
```

#### Windows — MSVC (Visual Studio Developer Shell)
```powershell
cmake -B build
cmake --build build --config Release
```

#### Windows — MinGW/UCRT64 (MSYS2)
```powershell
# Requires: MSYS2 with ucrt64 toolchain (https://www.msys2.org/)
# cmake can also be installed via: pip install cmake
python -m cmake -S . -B build -G "MinGW Makefiles" `
    -DCMAKE_BUILD_TYPE=Release `
    -DCMAKE_C_COMPILER=C:/msys64/ucrt64/bin/gcc.exe `
    -DCMAKE_CXX_COMPILER=C:/msys64/ucrt64/bin/g++.exe `
    -DCMAKE_MAKE_PROGRAM=C:/msys64/ucrt64/bin/mingw32-make.exe
python -m cmake --build build --config Release -j 4
```

## Usage

FastAlloc provides a direct C-style API mapping to standard memory functions.

### Basic C-API
```cpp
#include "fast_alloc.h"

int main() {
    // Allocate 128 bytes
    void* my_data = FastAlloc::fast_malloc(128); 
    
    // Use the memory...

    // Free the memory
    FastAlloc::fast_free(my_data);

    // Calloc and Realloc are also supported:
    // void* data = FastAlloc::fast_calloc(10, sizeof(int));
    // void* resized = FastAlloc::fast_realloc(data, 256);

    return 0;
}
```

### Global `new`/`delete` Override

You can seamlessly route all standard C++ `new` and `delete` operators through FastAlloc to instantly inject high performance into third-party libraries and existing codebases.

To enable this, compile your project with the macro definition `FAST_ALLOC_OVERRIDE_NEW`:

```cpp
// When FAST_ALLOC_OVERRIDE_NEW is defined:
int* numbers = new int[1000]; // Automatically uses FastAlloc::fast_malloc
delete[] numbers;             // Automatically uses FastAlloc::fast_free
```

## Testing & Benchmarks

The project uses CMake's `FetchContent` to dynamically isolate and link **Google Test** and **Google Benchmark**.

### Verify Memory Integrity (GTest & Audit Probes)
```bash
# Run all tests
ctest --test-dir build -C Release -V

# Run only the adversarial audit probes (Linux/POSIX)
ctest --test-dir build -R fast_alloc_probe --output-on-failure
# (or: ctest -R fast_alloc_probe inside the build folder)
```

### Run Benchmarks

**One command — every benchmark, full win/loss verdict report:**

```bash
python3 benchmarks/benchsuite/bench_compare.py \
    --mimalloc-so /path/to/libmimalloc.so.2   # (auto-detects if installed)
    --reps 5 --threads 1,2,4
```

`bench_compare.py` is the single verdict tool: it runs the two Google-Benchmark
micro-suites (std vs FastAlloc, 92 paired configs), the full cross-allocator
`bench_suite` matrix (11 workloads × {1,2,4} threads × glibc / jemalloc /
mimalloc / FastAlloc, one allocator per process, median of 5 reps,
checksum-guarded), and the side-by-side memory stress benchmark, then prints
a per-category verdict with the exact multiplier for **every** type — e.g.
`MallocOnly 16B T=1: FastAlloc wins by 1.29x`, `Realloc 512B T=1: std wins
by 1.29x`, `purge-retention vs mimalloc: FastAlloc keeps 34.5x LESS memory`.
It writes `bench_report.md`, chart-ready `bench_report_data.json` and raw
JSONL. Long sessions can be chunked (`--workloads churn,tiny`,
`--suite-skip-run`, `--gbench-cache`) and `--quick` gives a smoke preset.

**Individual suites** (what the tool drives under the hood):

```bash
# 1. Legacy GBench microbenchmarks (fast-path LIFO batches)
./build/fast_alloc_bench
./build/fast_alloc_bench_extended

# 2. Side-by-side memory stress (time + peak RSS)
./build/fast_alloc_bench_memory --threads 4 --allocs 20000 --size 4096

# 3. Rigorous cross-allocator suite (bench_suite): 11 Larsson/mimalloc-bench
#    style workloads against glibc / jemalloc / mimalloc via LD_PRELOAD,
#    one allocator per process, JSONL output:
cmake --build build --target bench_suite -j
mkdir -p benchmarks/results
./build/bench_suite --alloc fast --label FastAlloc --workload churn --threads 4 --reps 5 --json benchmarks/results/bench_fast.jsonl
LD_PRELOAD=/lib/x86_64-linux-gnu/libjemalloc.so.2 ./build/bench_suite --alloc std --label jemalloc --workload churn --threads 4 --reps 5 --json benchmarks/results/bench_fast.jsonl

# 3b. Latency percentiles (warm/cold), throughput scaling and realistic
#     workloads (20 reps, CoV, 95% CI). Build the std-allocator contrast
#     variant manually for local comparison (CI runs the FastAlloc one):
cmake --build build --target fast_alloc_bench_audit -j
./build/fast_alloc_bench_audit
# glibc variant: add -DUSE_GLIBC via a manual compile of the same source.

# 4. Cross-allocator matrix driver + analyzer (CI's benchmark-matrix job)
cd benchmarks/benchsuite && bash ./run_matrix.sh ../../benchmarks/results/cross_allocator_results.jsonl 5
python3 analyze.py ../../benchmarks/results/cross_allocator_results.jsonl

# 5. Cycle-level latency percentiles (RDTSCP, per-op CPU cycles: p50/p90/
#    p99/p99.9/max + ns/op + M ops/sec; the performance + microarchitecture
#    CI job runs this under taskset plus perf/Cachegrind/FlameGraph):
cmake --build build --target fast_alloc_rdtsc_bench -j
./build/fast_alloc_rdtsc_bench

# 6. Randomized differential vs the C library allocator (lockstep op stream,
#    content/zero/realloc-prefix/alignment parity every op; FAST_DIFF_TRACE=1
#    logs every op for triage):
cmake -B build -DFASTALLOC_BUILD_FUZZ=ON && cmake --build build --target fast_alloc_fuzz_differential
./build/fast_alloc_fuzz_differential 20 42   # prints DIFF-CLEAN
```

*Note (honest, re-measured on a 2-vCPU VM vs glibc 2.41 /
jemalloc 5.3.0 / mimalloc 2.1.7, median of 5, one allocator per process;
CI's benchmark-matrix job compares against mimalloc v3.6.1):*
FastAlloc **wins 20/33 throughput cells vs glibc, 21/33 vs jemalloc and
12/33 vs mimalloc**. It is fastest in every small-block pair workload at
every thread count (small-mixed 1.24–1.51x vs glibc; random 1–4096 B up to
2.98x; ramp 1.54–1.94x; churn beats glibc at T=1/2 and ties at T=4), has the
best p50/p99 tail latency of all four allocators, is 4.6–14.6x faster than
jemalloc/mimalloc on large-block cycles, and retains **2.9x/10.7x/34.5x
less RSS** than glibc/jemalloc/mimalloc after freeing 1M objects and
purging (16.0 MB vs 46.7/171.8/552.2 MB). It is **not** fastest for
realloc-heavy code (glibc 0.28x — contiguous heap grows in place; ties
mimalloc, beats jemalloc 1.25x), for constant-live-set churn against
jemalloc/mimalloc's private-arena design (0.55–0.75x), for ramp against
mimalloc's thread-local heap (0.36–0.51x), for bulk free storms (0.66x —
the price of the memory-return win), or for thread spawn/exit storms vs
glibc's minimal tcache (0.48–0.62x; still 2.2–2.6x faster than jemalloc) —
see [docs/performance_report.md](docs/performance_report.md) for the full
win/loss matrices, latency/memory/thread-lifecycle sections, and
root causes.

### Architecture experiments (R01–R12, opt-in)

Section 9 of the audit brief asks for the allocator's design questions to be
answered by prototype, one change at a time, with an architecture decision
record (ADR) per experiment. Each experiment is a CMake option, compiled out
entirely unless enabled, so the default library stays the reviewed design:

| Option | Experiment | Runtime knobs | ADR |
| :-- | :-- | :-- | :-- |
| `FASTALLOC_EXPERIMENT_R01` | Cross-thread returns published in batches under a per-queue byte budget; a queue past its budget is drained by the publisher | `FASTALLOC_R01_BATCH` (1–64, default 32), `FASTALLOC_R01_PENDING_KB` (1–65536, default 64) | [ADR-001](docs/adr/ADR-001-pending-queue-byte-cap.md) |
| `FASTALLOC_EXPERIMENT_R02` | Bounded transfer cache per (arena, class) for hot classes (≤ 256 B) + refill targets that halve when the arena had idle capacity | none | [ADR-006](docs/adr/ADR-006-transfer-cache.md) |
| `FASTALLOC_EXPERIMENT_R05` | Time-based decay of the span cache behind an injectable clock: a sweep releases the oldest `cached × elapsed / interval` spans of each bin | `FASTALLOC_R05_DECAY_MS` (1–3600000, default 10000) | [ADR-003](docs/adr/ADR-003-span-cache-decay-clock.md) |
| `FASTALLOC_EXPERIMENT_R10` | Adjacent pooled spans of one pool chunk are released in one OS call; dry-run hook counts merges without releasing | `FASTALLOC_R10_MERGE` (0/1, default 1) | [ADR-004](docs/adr/ADR-004-decommit-coalescing.md) |
| `FASTALLOC_QUARANTINE` | Diagnostic build: freed small blocks wait in a bounded per-thread FIFO, poisoned, before they rejoin a free list (double free during the wait is rejected; a write during the wait is reported at eviction) | `FASTALLOC_QUARANTINE_SLOTS` (0–256, default 256), `FASTALLOC_QUARANTINE_KB` (1–4096, default 64) | [ADR-002](docs/adr/ADR-002-delayed-reuse-quarantine.md) |
| `FASTALLOC_EXPERIMENT_R01B` | Flush/drain lists bucketed by destination slab: one `IsFull`/`IsEmpty` per group, blocks linked back-to-back; a full table falls back to the classic walk | `FASTALLOC_R01B_BUCKETS` (2–16, default 8) | [ADR-008](docs/adr/ADR-008-slab-grouped-flush.md) |
| `FASTALLOC_EXPERIMENT_R03` | Page-local sharding of the global page bins: a span parks in the shard of its own first page | `FASTALLOC_R03_SHARDS` (1–8, default 4) | [ADR-009](docs/adr/ADR-009-page-bin-sharding.md) |
| `FASTALLOC_EXPERIMENT_R02B` | Per-CPU arena selection (platform-gated: `sched_getcpu` on Linux/glibc, round-robin everywhere else) | none | [ADR-010](docs/adr/ADR-010-per-cpu-arenas.md) |

Physical compaction (section 9's last item) is a recorded research
alternative, not a prototype: moving live blocks under raw pointers is a
correctness cliff - the reasoning and the revisit conditions are in
[ADR-011](docs/adr/ADR-011-physical-compaction-research.md).

Every experiment keeps the default behaviour selectable: an environment
variable (or a test hook) returns the default policy, and `FASTALLOC_QUARANTINE`
is inactive in a `FASTALLOC_DEBUG` build, where the registry already detects
double frees exactly. R04 (thread-exit recycling at the 32-cache limit, 31/32/33
retired caches) is exercised by `ConcurrencyTest.*RetiredCache*` in the regular
suite; R09 (sizes around class, page, 2-MiB span and 4-MiB chunk boundaries) is
the `boundary_sweep` scenario of the experiment benchmark.

**Build, test and benchmark one experiment locally** (any of the options above):

```bash
cmake -S . -B build/exp-r01 -DCMAKE_BUILD_TYPE=Release \
  -DFASTALLOC_EXPERIMENT_R01=ON -DFASTALLOC_BUILD_TESTS=ON -DFASTALLOC_BUILD_FUZZ=ON
cmake --build build/exp-r01 -j
ctest --test-dir build/exp-r01 --output-on-failure        # full suite + fast_alloc_experiment_tests
./build/exp-r01/fast_alloc_experiment_tests --gtest_filter='R01Test.*'   # the experiment's own cases
./build/exp-r01/fast_alloc_tests --gtest_filter='ConcurrencyTest.*'       # existing contracts under it

# Sanitizer variants of the same configuration:
cmake -S . -B build/exp-r01-tsan -DCMAKE_BUILD_TYPE=RelWithDebInfo -DFASTALLOC_SANITIZE=thread \
  -DFASTALLOC_EXPERIMENT_R01=ON -DFASTALLOC_BUILD_TESTS=ON
cmake --build build/exp-r01-tsan -j && ctest --test-dir build/exp-r01-tsan --output-on-failure
```

**Compare every configuration on the same scenarios** (one process per
configuration, identical operation counts, in-process payload verification;
`--scale smoke` is the CI gate, `quick` the default, `full` the long run):

```bash
python3 benchmarks/experiments/run_experiments.py                 # builds baseline + all 5, runs, writes
python3 benchmarks/experiments/run_experiments.py --no-build      # reuse binaries under the build root
python3 benchmarks/experiments/run_experiments.py --scale smoke   # tiny; still exits non-zero on any failure
# outputs: benchmarks/results/experiments_<config>_<scale>.jsonl, experiments_<scale>.jsonl,
#          benchmarks/results/experiments_report.md (the side-by-side table)
FASTALLOC_BENCH_REPS=5 python3 benchmarks/experiments/run_experiments.py --scale full   # medians of 5
```

The experiment benchmark alone: `./build/bench_experiments --smoke` (prints
`EXPERIMENTS-OK` on success, exits 2 on any corrupted payload), `--quick`,
`--full`, `--json FILE`, `--only cross_thread` to run one scenario.

**CI**: the `experiments` job runs a matrix of ten rows on every push and pull
request - each experiment in Release (complete suite + experiment tests + the
quick benchmark JSON) and under a sanitizer (TSan for R01/R02, ASan+UBSan for
R05/R10/R12); the `experiments-report` job assembles the JSON into the
comparison table (`experiments_report.md`) and publishes it as an artifact.
The default `build-test` and `benchmarks` jobs keep the experiments off and
also run the experiment benchmark's smoke gate on the default build. The
second-wave rows (`r01b-release`, `r03-release`, `r03-tsan`, `r02b-release`,
`r01b-r03-r02b-release`) extend the matrix; the report includes their columns.

### Workload families (section 12)

`bench_workloads` (built in every configuration, ctest smoke
`bench_workloads_smoke`) adds the three missing families - burst/overload
(`burst_ramp`, with the burst phase's p99 allocation latency), fragmentation
(`fragmentation`, with the resident/live ratio) and the producer/consumer
matrix (`pc_matrix`, ten cells) - with the same self-contained interface:

```bash
./build/bench_workloads --smoke | --quick | --full      # WORKLOADS-OK on success
./build/bench_workloads --quick --json workloads.jsonl  # JSONL for comparisons
./build/bench_workloads --only pc_matrix                # one family
```

### Race models (section 10, R08)

The allocator's concurrency protocols as deterministic interleaving models
on the vendored `relacy_lite` harness - including one deliberately broken
model that the harness must catch (its negative control):

```bash
ctest --test-dir build -R race_model --output-on-failure   # all five, 500 interleavings
./build/fast_alloc_race_models --model pending_publication --seeds 5000
./build/fast_alloc_race_models --model broken_publication --seeds 5000   # passes only if caught
```

See [models/README.md](models/README.md) for what each model checks.

### Mutation-testing campaign (section 10)

Twelve mutants at reviewed decision points, each with a killing test; the
gate is the kill score (locally 12/12 = 100% after the campaign itself
found and fixed three coverage gaps):

```bash
python3 scripts/mutation/run_mutation.py                  # the whole campaign (~75 s)
python3 scripts/mutation/run_mutation.py --only M02       # one mutant
python3 scripts/mutation/run_mutation.py --report docs/mutation_report.md
```

### Tools (section 15): replay debugger, live view, layout, dashboard

All built by default (`-DFASTALLOC_BUILD_TOOLS=OFF` disables); every smoke
runs through ctest (`-R tool_`):

```bash
# Replay debugger: step/break/info/layout over a byte program, checkpoints
# and verified recovery (the checkpoint's logical state must be reproduced
# exactly by replaying the prefix).
./build/fast_alloc_replay_debugger --gen 2000 7 --run                  # batch, verify all
./build/fast_alloc_replay_debugger --gen 2000 7                        # interactive
./build/fast_alloc_replay_debugger --gen 2000 7 --checkpoint cp.json --at 900 --verify-recovery

# Live allocator view: sampled RSS/live/cache series while a workload runs.
./build/fast_alloc_live_view --duration-ms 2000 --interval-ms 100 --threads 4 --json live.jsonl

# Memory-layout visualization: per-class TLS bins, per-page-size spans.
./build/fast_alloc_layout_viz --json layout.jsonl --svg layout.svg

# Offline HTML dashboard (self-contained, inline SVG).
python3 tools/dashboard.py --live live.jsonl --layout layout.jsonl --out dashboard.html

# Soak: the 200M-op stability campaign (CI runs the 20M scale).
python3 tools/soak_campaign.py --report docs/soak_report.md             # 200M ops
python3 tools/soak_campaign.py --ops 20000000 --configs default,all-on  # the CI scale
```

### Capacity planning (section 14)

The RSS -> capacity model fits `RSS = overhead + slope * live` on a
live-view/soak series and prints the capacity table with headroom:

```bash
python3 tools/capacity_plan.py --live live.jsonl --limit-mb 2048 --report docs/capacity_planning.md
```

The hot-path disassembly analysis (per-symbol instruction counts) is
`scripts/asm_hot_paths.sh`; its measured table is
[docs/assembly_analysis.md](docs/assembly_analysis.md).

### AOSP trace ingestion (scaffolding)

Ready for a capture from a device ([tools/aosp/README.md](tools/aosp/README.md)):
parse + validate a malloc/free trace, convert it to a byte program and
replay it through the oracle:

```bash
python3 tools/aosp/parse_aosp_trace.py --trace trace.txt
python3 tools/aosp/parse_aosp_trace.py --trace trace.txt --byte-program trace.fpp
python3 tools/aosp/parse_aosp_trace.py --trace trace.txt --oracle build/fast_alloc_replay_debugger --report oracle.md
python3 tools/aosp/parse_aosp_trace.py --self-test      # the bundled sample, end to end
```

### Fuzzing with libFuzzer

`FASTALLOC_BUILD_FUZZ=libfuzzer` (clang only) builds
`fast_alloc_fuzz_libfuzzer` from the persistent-state harness; the corpus
seeds are committed under `fuzz/corpus/`:

```bash
cmake -S . -B build-lf -DCMAKE_BUILD_TYPE=RelWithDebInfo -DFASTALLOC_BUILD_FUZZ=libfuzzer
cmake --build build-lf -j --target fast_alloc_fuzz_libfuzzer
./build-lf/fast_alloc_fuzz_libfuzzer -max_total_time=300 -rss_limit_mb=4096 fuzz/corpus/
```

GCC users keep `standalone` (the legacy `ON` value): the same byte-program
core, entropy-driven, no sanitizer dependency.

## Documentation

For in-depth explanations of FastAlloc's internal mechanics, refer to the docs:
- [Performance & Benchmark Report](docs/performance_report.md)
- [Technical Design Document](docs/technical_design.md)
- [QA & Memory Safety Report](docs/qa_report.md)
- [API Reference Guide](docs/api_reference.md)

## License

This project is licensed under the **MIT License** - see the [LICENSE](LICENSE) file for details.


---

## Verification Matrix

| Configuration | Tests | Status |
| :--- | :--- | :--- |
| Linux Release (`-O3 -march=native`, `-Wall -Wextra -Werror`) | 25 ctest entries, 182 cases in `fast_alloc_tests` | all pass, zero warnings |
| Linux Debug instrumentation (`FASTALLOC_DEBUG`) | 21 ctest entries (audit suite excluded by the documented Debug policy; death tests included, debug-only skips by design) | all pass |
| Linux `new`/`delete` override (`FASTALLOC_OVERRIDE_NEW`) | 182 + 18 override cases | all pass |
| Linux AddressSanitizer + UBSan | 22 ctest entries | zero memory errors |
| Linux ThreadSanitizer | 22 ctest entries | **zero data races**; large realloc moves the span to a fresh mapping in these builds instead of growing it with `mremap`, see `docs/qa_report.md` §3 |
| Linux LeakSanitizer (`-DFASTALLOC_SANITIZE=leak`) | 22 ctest entries | zero leaks (a local gate; CI's `leaks` job runs the benchmark matrix under LSan instead) |
| Linux audit probes (`scripts/`, 16 ctest entries; filter with `ctest -R fast_alloc_probe`) | 16 | all pass (run by every POSIX ctest job: the Linux rows of build-test, sanitizers, Windows-VA emulation) |
| Linux randomized differential vs libc (ctest `fast_alloc_fuzz_differential_smoke`) | 1 | all pass — `DIFF-CLEAN`; the dedicated `differential-fuzz` CI job adds seed sweeps + long campaigns |
| Static analysis (clang-format 18.1.8 gate / clang-tidy 23.1.7 strict / cppcheck) | — | zero findings (see `.clang-format`, `.clang-tidy`, docs/qa_report.md §4) |
| Valgrind memcheck (core suite + fuzz/differential/probe smoke matrix) | — | zero errors (CI `valgrind` job) |
| Windows/MSVC Release and MSVC ASan | 25 ctest entries expected | run by CI on every push (`windows-latest`); not run locally for the current tree, see `docs/qa_report.md` §4 |
| Windows/MinGW UCRT64 Release | 25 ctest entries | exercised by CI (`msys2-mingw` job) — closes the previously documented gap |
| Benchmark checksums (132 suite cells + 92 gbench configs) | — | zero failures |
| Experiment benchmark (`bench_experiments`, 7 scenarios, in-process payload gate) | 1 ctest entry (`bench_experiments_smoke`, `EXPERIMENTS-OK`) | all pass in every configuration (default and each experiment) |
| Linux experiment R01 (`-DFASTALLOC_EXPERIMENT_R01=ON`, Release) | 182 + 3 `R01Test` cases, 26 ctest entries | all pass; TSan 23/23 |
| Linux experiment R02 (`-DFASTALLOC_EXPERIMENT_R02=ON`, Release) | 182 + 5 `R02Test`, 26 entries | all pass; TSan 23/23 |
| Linux experiment R05 (`-DFASTALLOC_EXPERIMENT_R05=ON`, Release) | 182 + 8 `R05Test`, 26 entries | all pass; ASan+UBSan 23/23 |
| Linux experiment R10 (`-DFASTALLOC_EXPERIMENT_R10=ON`, Release) | 182 + 5 `R10Test`, 26 entries | all pass; ASan+UBSan 23/23 |
| Linux quarantine (`-DFASTALLOC_QUARANTINE=ON`, Release) | 182 + 9 `QuarantineTest`, 26 entries | all pass; ASan+UBSan 23/23 |
| Experiments in Debug (`FASTALLOC_DEBUG` + R01 / quarantine) | — | all pass (quarantine inactive by design in Debug) |
| All five experiments in one build | 182 + 30 experiment cases | all pass (interactions checked in one tree) |

CI runs on every push (and nightly): ubuntu/windows × release/debug +
clang builds, windows-msvc-asan (3x repeat), ASan+UBSan, TSan, LSan,
the `new`/`delete` override job, Windows-VA emulation, the standalone +
**randomized differential** fuzz campaigns, both benchmark jobs, the
**experiments** matrix (each architecture experiment in Release with the
complete suite and its own tests, plus TSan/ASan+UBSan rows; the quick
benchmark JSON of the Release rows feeds the `experiments-report`
comparison artifact), the
**performance + microarchitecture** job (RDTSC percentiles, perf
stat/record, FlameGraph, Cachegrind/Callgrind), the non-blocking
**performance lab** (compiler/-O/LTO/PGO/-march A/B), **static analysis**
(format/tidy/cppcheck), **CodeQL**, **valgrind** memcheck, **coverage**, and
**MSYS2/MinGW** — see `docs/qa_report.md` §4 for the job table and
[docs/fastalloc_review.md](docs/fastalloc_review.md) for the review
evidence each leg produced.

### CPU flame graph

Download `performance-bundle` from the CI run and open
`perf-out/flamegraph.svg` in a browser. The subtitle identifies the profiler
and sample count. Hardware and software counters run independently. If
`perf record` cannot provide user-space stacks, the job samples the same
benchmark with gperftools. Missing hardware events are logged in
`perf-out/perf-stat-hw.log`. Cachegrind provides simulated cache and branch
counts.

For the flame graph, CI requests 999 Hz and runs the allocator scenarios for
45 CPU seconds in one process. The harness calibrates once and checks CPU time
between full passes. This gives roughly 45,000 stack samples. CI warns if the
observed count falls outside 30,000–60,000. The first two arguments control
warm-up and latency measurements per pass. Omit the third to run just once.

To reproduce the recording on Linux with user-space perf access, run

```bash
cmake -B build-rel -DCMAKE_BUILD_TYPE=Release -DFASTALLOC_MARCH=x86-64-v3 \
  -DCMAKE_CXX_FLAGS="-g1 -fno-omit-frame-pointer"
cmake --build build-rel --target fast_alloc_rdtsc_bench -j
perf record -e cpu-clock:u -F 999 --user-callchains --call-graph fp \
  -- ./build-rel/fast_alloc_rdtsc_bench 50000000 200000 45 > rdtsc-profile.log
perf report --stdio | head -n 10
```

To render the saved stacks locally with Perl and Git, run these commands
from the extracted bundle directory.

```bash
git clone https://github.com/brendangregg/FlameGraph
git -C FlameGraph checkout 41fee1f99f9276008b7cd112fca19dc3ea84ac32
perl FlameGraph/flamegraph.pl --title "FastAlloc CPU hotspots" < perf-out/stacks.folded > cpu.svg
```

### Reproduce the test suites locally

```bash
cmake -B build -DFASTALLOC_DEBUG=ON && cmake --build build && ctest --test-dir build --output-on-failure
cmake -B build-asan -DFASTALLOC_SANITIZE=address,undefined && cmake --build build-asan && ctest --test-dir build-asan
cmake -B build-tsan -DFASTALLOC_SANITIZE=thread && cmake --build build-tsan && ctest --test-dir build-tsan
cmake -B build-lsan -DFASTALLOC_SANITIZE=leak && cmake --build build-lsan && ctest --test-dir build-lsan

# Run the standalone probes only (16 entries):
ctest --test-dir build -R fast_alloc_probe --output-on-failure
```

Run the review's own checks (measurement-tool self-tests and fuzz-core
property tests):

```bash
cmake -B build/fuzz -DFASTALLOC_BUILD_BENCHMARKS=OFF -DFASTALLOC_BUILD_FUZZ=ON \
  -DFASTALLOC_BUILD_TESTS=ON && cmake --build build/fuzz --parallel
ctest --test-dir build/fuzz -R 'fast_alloc_fuzz' --output-on-failure
# Fuzz smoke entries are gated on exit code AND marker (RequireCleanExit.cmake):
# a clean line plus a nonzero exit cannot pass them.

cmake -B build/perf -DFASTALLOC_BUILD_TESTS=OFF -DFASTALLOC_BUILD_BENCHMARKS=ON
cmake --build build/perf --parallel
./build/perf/bench_suite --self-test   # exit 0: realloc corruption control + interval gate
```

See `docs/qa_report.md` for the full, evidence-backed QA report,
`docs/fastalloc_review.md` for the current review ledger (findings register,
before/after harness evidence, R01-R13 research table) and
`docs/adr/` for architecture decision records, and
`docs/api_reference.md` for the complete API contract (zero-size semantics,
OOM behaviour, diagnostics API).
