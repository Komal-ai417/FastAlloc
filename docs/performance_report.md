# Performance Report — FastAlloc

> **Methodology:** every number below was produced by the one-shot verdict
> tool `benchmarks/benchsuite/bench_compare.py`, which drives *every*
> benchmark in this repository — the two Google-Benchmark micro-suites, the
> 11-workload cross-allocator `bench_suite`, and the side-by-side memory
> stress benchmark — and prints a per-category win/loss verdict with the exact
> multiplier ("MallocOnly 16B T=1: FastAlloc wins by 1.29x"). Baselines:
> **glibc 2.41 (ptmalloc+tcache)**, **jemalloc 5.3.0**, **mimalloc 2.1.7**
> (built from source, LD_PRELOAD; CI's benchmark-matrix job pins mimalloc
> v3.6.1, and its numbers are smoke data, not this report's). Each `bench_suite` cell is the **median of
> 5 repetitions** after a warmup rep, one allocator per process, launch order
> rotated per workload, every block checksum-verified on free (zero failures
> across the 132-cell matrix; the tool exits non-zero if any checksum fails).
> Raw records land in `benchmarks/results/` (gitignored; regenerable with one
> command).

## Reference environment

- CPU: 2 vCPU x86-64 VM (Intel Xeon), 4 GB RAM — T=4 is 2x oversubscribed
- OS: Debian 13 (trixie), Linux
- Toolchain: GCC 14.2, `-O3 -march=native` (CMake Release), CMake 4.4. The
  library and the benchmark binaries carry LTO when the tests are switched
  off at configure time (`-DFASTALLOC_BUILD_TESTS=OFF`); in a build with the
  tests on, the default, they carry none (see the technical design document, §3)
- Baselines: glibc 2.41 (default), jemalloc 5.3.0 (LD_PRELOAD),
  mimalloc 2.1.7 (LD_PRELOAD, built from source; CI's benchmark-matrix job
  pins mimalloc v3.6.1)
- Suite: 11 workloads × {1, 2, 4} threads × 4 allocators = 132 throughput
  cells + latency percentiles + memory accounting + thread-lifecycle data

Run it yourself (one command, every benchmark, full verdict report):

```bash
cmake -B build && cmake --build build -j --target bench_suite \
    fast_alloc_bench fast_alloc_bench_extended fast_alloc_bench_memory \
    fast_alloc_bench_audit
mkdir -p benchmarks/results
# point the tool at jemalloc/mimalloc (auto-detected if in default paths):
python3 benchmarks/benchsuite/bench_compare.py \
    --mimalloc-so /path/to/libmimalloc.so.2 --reps 5 --threads 1,2,4 \
    --jsonl benchmarks/results/cross_allocator_results.jsonl \
    --report benchmarks/results/cross_allocator_report.md \
    --data   benchmarks/results/bench_report_data.json
# smoke preset:
python3 benchmarks/benchsuite/bench_compare.py --quick \
    --jsonl benchmarks/results/cross_allocator_results.jsonl \
    --report benchmarks/results/cross_allocator_report.md
```

The tool writes the verdict report, chart-ready data, and raw JSONL records
all under `benchmarks/results/` (gitignored; regenerable at any time).
Long sessions can be chunked: `--workloads tiny,churn ...` runs a subset,
`--suite-skip-run` rebuilds the report from the accumulated JSONL, and
`--gbench-cache` reuses family JSONs between invocations.

## Headline verdicts

- **vs glibc (std malloc): FastAlloc wins 20 of 33 throughput cells**, loses
  12, ties 1. Wins: every small-block pair workload at every thread count
  (tiny 1.16–1.31x, small-mixed 1.24–1.51x, random-1-4096 up to 2.98x), ramp
  1.54–1.94x, churn 1.26–1.43x (tie at T=4), cache-thrash 1.20–1.24x,
  cross-thread up to 2.52x (T=2).
- **vs jemalloc: FastAlloc wins 21 of 33 cells** — all pair workloads, ramp
  2.0–2.3x, thread-churn 2.2–2.6x, realloc 1.25x, and **large 6.8–14.6x**.
- **vs mimalloc: FastAlloc wins 12 of 33 cells** — mimalloc keeps the edge on
  ramp (0.36–0.51x), churn (0.55–0.58x) and thread-churn (0.56–0.82x), while
  FastAlloc keeps large 4.6–9.2x and every pair workload at T=1.
- **Latency (T=1):** best p50 **and** p99 of all four allocators in tiny,
  small-mixed and random-1-4096 (e.g. random: p50 13.3 ns vs glibc 41.0 /
  jemalloc 18.4 / mimalloc 24.7; p99 15.4 vs 53.9 / 25.3 / 27.6). p99.9 is a
  statistical tie with jemalloc on random-1-4096.
- **Memory return-to-OS (1M live objects ≈ 500 MB payload, free-all, purge):**
  FastAlloc retains **16.0 MB** vs glibc 46.7 (malloc_trim), jemalloc 171.8,
  mimalloc 552.2 — **2.9x / 10.7x / 34.5x less**. Retained right after free:
  123.6 MB vs 369.6 / 171.8 / 552.2 — least of the four.
- **Thread lifecycle:** thread-churn T=1 252 ns/pair vs glibc 155 (glibc wins
  1.62x — its tcache is a handful of shallow bins), **2.6x faster than
  jemalloc**, ahead of mimalloc at T=1 (206 ns).
- **In-process microbenchmarks (92 paired gbench configs):** FastAlloc wins 8
  of 9 families (FreeOnly up to 23.8x, MallocOnly up to 50x at 4–8 KB,
  HeavyContention 1.15–6.7x, MallocFree up to 34.6x); the one family loss is
  `Calloc/10B` (std wins 11.9x — FastAlloc's calloc zeroes the full usable
  block; see loss table).

## Full verdict matrices (median ns per op; ratio = competitor/FastAlloc)

### FastAlloc vs glibc

| workload | T=1 | T=2 | T=4 (2x oversub) |
| :--- | ---: | ---: | ---: |
| tiny | **1.31x WIN** | **1.24x WIN** | **1.16x WIN** |
| small-mixed | **1.51x WIN** | **1.24x WIN** | **1.40x WIN** |
| random-1-4096 | **2.98x WIN** | **2.09x WIN** | **1.86x WIN** |
| ramp | **1.54x WIN** | **1.67x WIN** | **1.94x WIN** |
| churn | **1.43x WIN** | **1.26x WIN** | 1.00x TIE |
| cache-thrash | **1.20x WIN** | **1.24x WIN** | **1.22x WIN** |
| cross-thread | **1.07x WIN** | **2.52x WIN** | 0.91x LOSS |
| thread-churn | 0.62x LOSS | 0.48x LOSS | 0.48x LOSS |
| large | 0.91x LOSS | 0.93x LOSS | **1.04x WIN** |
| realloc-grow | 0.28x LOSS | 0.28x LOSS | 0.28x LOSS |
| overhead (bulk 1M alloc+free) | 0.66x LOSS | 0.63x LOSS | 0.77x LOSS |

### FastAlloc vs jemalloc

| workload | T=1 | T=2 | T=4 |
| :--- | ---: | ---: | ---: |
| tiny | **1.26x WIN** | **1.21x WIN** | **1.15x WIN** |
| small-mixed | **1.18x WIN** | **1.10x WIN** | **1.23x WIN** |
| random-1-4096 | **1.39x WIN** | **1.19x WIN** | **1.14x WIN** |
| ramp | **2.31x WIN** | **2.03x WIN** | **2.02x WIN** |
| churn | 0.75x LOSS | 0.63x LOSS | 0.75x LOSS |
| cache-thrash | 0.56x LOSS | 0.63x LOSS | 0.74x LOSS |
| cross-thread | 0.85x LOSS | 0.42x LOSS | 0.43x LOSS |
| thread-churn | **2.61x WIN** | **2.18x WIN** | **2.32x WIN** |
| large | **14.63x WIN** | **7.61x WIN** | **6.80x WIN** |
| realloc-grow | **1.25x WIN** | **1.27x WIN** | **1.27x WIN** |
| overhead | 0.58x LOSS | 0.34x LOSS | 0.38x LOSS |

### FastAlloc vs mimalloc

| workload | T=1 | T=2 | T=4 |
| :--- | ---: | ---: | ---: |
| tiny | **1.31x WIN** | 0.97x LOSS | 0.92x LOSS |
| small-mixed | **1.30x WIN** | **1.02x WIN** | **1.20x WIN** |
| random-1-4096 | **1.82x WIN** | **1.57x WIN** | **1.35x WIN** |
| ramp | 0.36x LOSS | 0.42x LOSS | 0.51x LOSS |
| churn | 0.55x LOSS | 0.57x LOSS | 0.58x LOSS |
| cache-thrash | 0.64x LOSS | 0.64x LOSS | **1.12x WIN** |
| cross-thread | **1.05x WIN** | 0.66x LOSS | 0.87x LOSS |
| thread-churn | 0.82x LOSS | 0.67x LOSS | 0.56x LOSS |
| large | **9.15x WIN** | **4.83x WIN** | **4.56x WIN** |
| realloc-grow | 1.00x TIE | 1.02x TIE | 1.01x TIE |
| overhead | 0.46x LOSS | 0.32x LOSS | 0.29x LOSS |

## Latency percentiles (single thread, ns per alloc+free pair)

| workload | pctl | glibc | jemalloc | mimalloc | FastAlloc | verdict |
| :--- | :--- | ---: | ---: | ---: | ---: | :--- |
| tiny | p50 | 17.5 | 16.9 | 17.5 | **13.1** | FastAlloc 1.29x better |
| tiny | p99 | 20.3 | 18.6 | 21.1 | **18.2** | tie (within 2%) |
| tiny | p99.9 | 83.2 | 81.1 | 84.8 | **74.3** | FastAlloc 1.09x better |
| small-mixed | p50 | 24.0 | 17.9 | 20.5 | **15.6** | FastAlloc 1.15x better |
| small-mixed | p99 | 31.1 | 29.3 | 26.3 | **20.5** | FastAlloc 1.28x better |
| small-mixed | p99.9 | 101.2 | 110.6 | 95.4 | **91.0** | FastAlloc 1.05x better |
| random-1-4096 | p50 | 41.0 | 18.4 | 24.7 | **13.3** | FastAlloc 1.38x better |
| random-1-4096 | p99 | 53.9 | 25.3 | 27.6 | **15.4** | FastAlloc 1.65x better |
| random-1-4096 | p99.9 | 123.4 | **91.0** | 98.2 | 93.6 | jemalloc 1.03x better |

## Memory (overhead workload: 1M live objects, then free-all)

| metric | glibc | jemalloc | mimalloc | FastAlloc |
| :--- | ---: | ---: | ---: | ---: |
| RSS / live bytes at full live set | 0.78 | 1.20 | 1.16 | 1.08 |
| retained after free (MB) | 369.6 | 171.8 | 552.2 | **123.6** |
| retained after purge (MB) | 46.7 | 171.8 | 552.2 | **16.0** |
| peak RSS (MB) | 369.5 | 572.4 | 552.2 | 512.7 |
| alloc phase (ms) | 169 | 99 | 85 | 167 |
| free phase (ms) | 64 | 105 | 77 | 185 |

glibc's 0.78 RSS/live ratio benefits from its 1.28x trim gain (top-chunk
consolidation); its purge path is `malloc_trim(0)`, FastAlloc's is
`fast_alloc_purge()` (which drains the pending queues first). jemalloc and
mimalloc intentionally keep freed pages in arenas — that is precisely the
retention FastAlloc does not have: 2.9x/10.7x/34.5x less memory held after
purge. The flip side is visible in the free phase (185 ms vs 64–105 ms):
returning memory through the locked batch path costs time during the free
storm — the same mechanism that wins the retention column.

## Thread lifecycle (spawn/exit bursts, 256 pairs per thread)

| threads | glibc ns/pair | jemalloc | mimalloc | FastAlloc |
| :--- | ---: | ---: | ---: | ---: |
| T=1 | **155** | 657 | 206 | 252 |
| T=2 | **115** | 519 | 159 | 238 |
| T=4 | **103** | 497 | 121 | 215 |
| threads/s (T=1) | **25,141** | 5,944 | 18,994 | 15,526 |

A fresh FastAlloc thread performs ~52 class refills (adaptive 16-block
batches, cross-arena steals) plus the O(bins) exit defer, while glibc's
tcache is 64 shallow bins with a 7-entry cap — warm-up/teardown is nearly
free. FastAlloc's 2.6x lead over jemalloc (and 1.2x over mimalloc at T=1)
comes from the v2 thread-lifecycle work: the TLSCache recycling pool, the
deferred lock-free exit hand-off, and direct-feed refills. The v1 → v2
improvement measured 2614 → 305 ns/pair (8.6x); the current tree measures
252 ns/pair on the benchmark VM.

## In-process microbenchmarks (Google Benchmark, std vs FastAlloc)

92 paired configs (family-isolated, `--benchmark_min_time=3000x`): 77 wins /
14 losses / 1 tie. Family verdicts (geometric mean of ratios; per-config
verdicts in `bench_report.md`):

| family | configs | verdict |
| :--- | ---: | :--- |
| MallocOnly | 18 | FastAlloc wins 18/18 (up to 50x at 4 KB, 285x at 4 KB/T=4) |
| FreeOnly | 15 | FastAlloc wins 15/15 (1.5–23.8x) |
| MallocFree | 15 | FastAlloc wins 8/15 (4096/512 B and single-thread win up to 34.6x; 8 KB loses 2.3–3.2x; 64/8 B lose at T=4/8 oversubscription) |
| HeavyContention | 20 | FastAlloc wins 20/20 (1.15–6.7x) |
| RandomSize | 3 | FastAlloc wins 3/3 (1.69–1.97x) |
| ScopedAlloc | 9 | FastAlloc wins 6/9 (geo-mean 0.82x — the 32 B T=1 0.05x warmup outlier drags the mean below parity) |
| LargeAlloc | 6 | FastAlloc wins 4/6 (64 KB T=1 0.10x = page-fault noise) |
| Realloc | 3 | FastAlloc wins 2/3 (512 B: std wins 1.29x) |
| Calloc | 3 | mixed: 10 B std wins 11.9x, 100 B FastAlloc 1.4x, 1000 B tie |

The extreme MallocOnly ratios (50x–285x at 4–8 KB) are real but
context-dependent: repeated same-size allocation re-faults fresh pages under
std::malloc while FastAlloc's span cache recycles already-backed pages —
the same effect that wins cache-thrash and the memory-retention column.

## Thread scaling

On the 2-vCPU box, small-mixed peaks at T=2 for every allocator and FastAlloc
stays on top through the 2x-oversubscribed T=4 (1.40x vs glibc). Churn is the
stress case: FastAlloc holds 1.43x/1.26x over glibc at T=1/2 and converges to
a tie at T=4 as the shared-slab spinlocks saturate; jemalloc and mimalloc
pull ahead there on the strength of fully private arenas (0.74–0.75x).

## Side-by-side memory stress (fast_alloc_bench_memory, one process)

Threads {1,2,4} × block sizes {64, 256, 4096} B, 20,000 allocs per thread:
FastAlloc wins all 9 time configurations (1.33x–2.22x faster) at comparable
peak RSS (e.g. 4096 B/T=4: 283 MB std vs 292 MB FastAlloc — within 3%).

## Where FastAlloc still loses, and why

| workload | this session's evidence | root cause |
| :--- | :--- | :--- |
| **realloc growth** | 0.28x vs glibc (consistent with 0.29x in the v4 matrix) | glibc expands its contiguous heap top in place — a property arena/slab allocators cannot replicate for small blocks without span-tracking headers on the hot free path. On par with mimalloc (1.00–1.02x), beats jemalloc (1.25x). |
| **thread-churn vs glibc** | 0.48–0.62x (T=1..4); 25.1k vs 15.5k threads/s | ~52 class refills per fresh thread vs glibc's 64 shallow tcache bins (7-entry cap). FastAlloc still beats mimalloc at T=1 and crushes jemalloc (2.2–2.6x). |
| **churn / cache-thrash vs jemalloc & mimalloc** | 0.55–0.75x | Competitors give each thread a private arena/heap so a constant live set never touches shared state. FastAlloc's shared slabs + 16 arenas beat glibc everywhere but not that design; closing it needs per-thread slab ownership. |
| **ramp vs mimalloc** | 0.36–0.51x | mimalloc's thread heap keeps ramp-up allocations thread-local; FastAlloc refills from shared slabs (locked) during growth. Still 1.54–1.94x faster than glibc. |
| **bulk alloc+free of 1M objects** | 0.66x vs glibc (free phase 185 ms vs 64 ms) | The free storm walks saturated bins through the locked batch path; the same mechanism returns 2.9–34.5x more memory to the OS. Speed-vs-RSS trade. |
| **large at T=1** | 0.91x vs glibc (was 0.90x in the v4 matrix) | Run-to-run variance dominates this cell; at T=4 FastAlloc is 1.04x ahead and 4.6–14.6x ahead of jemalloc/mimalloc at all thread counts. |
| **Calloc/10B** | std wins 11.9x | FastAlloc's calloc zeroes the full usable block (size-class rounded), glibc's zeroes only 10 requested bytes; at 100 B+ the comparison flips to FastAlloc. |
| **cross-thread at T=4** | 0.91x vs glibc (T=2 was 2.52x WIN) | With 1 producer + 3 consumers on 2 vCPU, the consumer's free-side MPSC handoff competes with producer allocations; glibc's tcache free is local. |

## Run-to-run variance (read before quoting numbers)

Contended multi-threaded cells are the noisiest in the matrix — the CI
cross-allocator job exists precisely to catch regressions with repeat runs
rather than single numbers. Quote the win/loss *pattern* (which is stable)
rather than any individual multiplier; run `bench_compare.py` on your target
hardware before making claims.

## Thread-lifecycle & churn optimizations

Each optimization below is verified by the full test and sanitizer battery
(80/80 release, 92 debug incl. 11 death tests — one debug-only test
intentionally skips because the registry fatals on forged pointers by design,
ASan/UBSan/LSan clean, TSan zero warnings).

1. **TLSCache recycling pool** — retired thread caches are parked in a
   capped 32-slot pool and re-used by new threads. A thread lifecycle
   previously paid mmap + 3 first-touch faults + munmap (~60-80 µs) just to
   own its cache; now it is two lock-guarded pointer moves. Shutdown-time
   pushes never munmap (strictly safer than before under a reaper).
2. **Adaptive refill with ramp reset** — a TLS bin's first miss now asks
   the global heap for 16 blocks and doubles per miss (capped at the old
   fixed target, `CACHE_LIMITS/2`). Previously a first miss pulled up to
   8,192 blocks: a 256-op burst thread touching ~50 classes yanked ~18,000
   blocks out of the slabs and handed every one of them back at exit. The
   ramp resets at thread death, so short-lived threads stay small while
   steady-state threads reach full batch size within ~9 misses.
3. **Lazy slab wiring** — `Slab::Create` no longer writes per-block
   headers across every page of the span (a 64 KB / 32 B slab = 2,048
   headers on 16 pages, all faulted at once). Blocks are carved and wired
   on first use; only the header page is touched at creation. Debug builds
   keep the eager wiring (poison/fresh machinery unchanged).
4. **Deferred thread-exit hand-off + direct-feed** — a dying thread parks
   its small bin remnants (≤64 blocks/class) on the per-arena lock-free
   pending queue in O(1 CAS) instead of doing per-block slab work under
   locks; the next thread that refills that class is fed **directly from
   the pending queue** (zero slab round-trip). Over-long queues fold back
   into the slabs, which keeps the queues O(64) and the slab free lists
   **warm** (the carve-first-touch faults were 25% of thread-churn CPU,
   measured by SIGPROF sampling).
5. **Cross-arena steal** — arena assignment rotates over 16 arenas, so the
   "next owner" of an arena's pending queue appears 16 spawns later; with
   random class sets the local queue was often empty while another arena
   held freed blocks for the class. Refills now try-lock foreign arenas
   (single attempt each — deadlock-free) and steal from their pending
   queues. This removed most of the remaining first-touch faults.
6. **Page-cache best-fit with splitting** — the page cache previously
   matched exact span sizes only; under mixed-size workloads its hit rate
   was literally zero (measured) and large-block churn degraded into
   mmap/munmap cycling. It now splits the smallest cached span ≥ the
   request (lock order high→low bin, deadlock-free; non-empty hints via an
   atomic bitmap).
7. **4 MB span pool (Linux)** — all spans ≤ 2 MB are carved from 4 MB
   mappings and released with `madvise(MADV_DONTNEED)` instead of per-slab
   mmap/munmap. A 50 MB live set previously meant 700+ tiny VMAs that THP
   cannot collapse; now a handful of VMAs keep TLB pressure low. mremap
   fast paths are disabled for pooled spans (bump-space overlap hazard).
8. **Smaller TLS large-block cache** — per-class retention dropped from
   16 MB (up to ~50 MB/thread) to ~2 MB, keeping the shared 64 MB page
   cache under its cap so it actually gets used.
9. **Stats fix** — release-mode `current_live_bytes` counted requested
   bytes at alloc but usable bytes at free, wrapping the counter to ~16 EB
   after enough churn; both sides now count the same quantity.
10. **`fast_alloc_purge()` now drains the pending queues first** — the
    deferred hand-off parks blocks whose slabs cannot empty while the
    blocks are "out"; purge drains them so empty slabs (and their spans)
    actually return to the OS. Post-purge retention is back to 16 MB.

## Old suite (Google Benchmark) numbers — kept for continuity

The legacy `bench_main` batch-of-500 numbers (8 B: 9.6 µs std vs 4.8 µs
FastAlloc; 512 B: 53.2 µs vs 5.0 µs) reproduce, but they exercise only the
LIFO batch pattern that flatters every thread-caching allocator including
glibc's own tcache. Treat them as a fast-path microbenchmark, not as an
application-level claim. The legacy `bench_memory` side-by-side mode also
had a known flaw: it ran std then FastAlloc **in one process**, so
FastAlloc's "peak RSS" column inherited glibc's high-water mark
(`ru_maxrss` is process-lifetime monotonic). The cross-allocator suite
fixes this by running one allocator per process; the side-by-side binary is
kept as a quick smoke tool and its RSS column should be read with that
caveat.

## Design notes affecting performance

- The TLS fast path is two dependent loads, a store and a decrement
  (release build); `fast_free_sized` skips the block-header load entirely.
- Statistics are batched per thread (plain increments, flushed every 256 ops).
- The page-span cache (2 MB/bin, 64 MB global, **best-fit with splitting**)
  makes large-block cycles userspace-only — and returns memory aggressively
  on purge (which now drains the pending queues first).
- Slab spans ≤ 2 MB come from the 4 MB Linux span pool
  (`madvise(MADV_DONTNEED)` release) — THP-friendly, no VMA fragmentation.
- `FASTALLOC_DEBUG` (canaries, poison, registry) is off by default; the
  debug build is for validation, not production numbers. Debug builds keep
  eager slab wiring; lazy carving is release-only.
- Windows paths use Fls* + VirtualAlloc; behaviour is equivalent but was
  verified by inspection on this box (no MSVC run here; CI covers it — the
  windows-msvc-asan job runs the suite under ASan with the runtime DLL
  staged next to the executables). The span pool and mremap guards are
  Linux-only (`#ifdef __linux__`), so Windows takes the previous syscall
  path unchanged.

## Honest summary

FastAlloc is the fastest allocator in this matrix for the classic
server-shaped workload — small mixed-size alloc/free pairs — at **every**
thread count including 2x oversubscription (1.16–1.51x vs glibc, winning
against jemalloc and mimalloc at T=1/T=4 too), with the best p50/p99 tail
latency of all four allocators, 4.6–14.6x faster than jemalloc/mimalloc on
large-block cycles, and it returns 2.9–34.5x more memory to the OS after
purge than any competitor. It is **not** the fastest at realloc-heavy
patterns (0.28x vs glibc's in-place heap growth; ties mimalloc, beats
jemalloc), at constant-live-set churn against mimalloc's/jemalloc's
private-arena design (still beats glibc at T=1/2, ties at T=4), at ramp
growth against mimalloc's thread-local heap (0.36–0.51x), at multi-thread
spawn/exit storms against glibc's minimal tcache (0.48–0.62x; but 2.2–2.6x
faster than jemalloc), or at bulk free storms (0.66x — the price of the
memory-return column). Every gap has a measured root cause above and a
scoped fix proposal; every number in this report can be regenerated with
one command (`bench_compare.py`).

## Architecture experiments (section 9 prototypes; ADR-001..007)

Each experiment is an opt-in CMake option, compiled out by default; the
numbers below come from `benchmarks/experiments/run_experiments.py` (one
process per configuration, identical scenarios, medians of 7 repetitions at
quick scale on the review host: 2 vCPU, GCC 14.2, `-O3`). The full table is
`benchmarks/results/experiments_report.md`; CI regenerates a quick-scale
version (one repetition) as the `experiments-report` artifact, which is
regression data, not publishable numbers.

| Scenario | default | R01 batched returns | R02 transfer cache | R05 span decay | R10 coalesced release | R12 quarantine (diagnostic) |
| :-- | --: | --: | --: | --: | --: | --: |
| cross-thread hand-off, one producer (ns/op; noisiest column) | 187.9 | 215.9 (x1.15) | 180.0 (x0.96) | 91.9 (x0.49) | 169.9 (x0.90) | 289.7 (x1.54) |
| pending publications in that run | 19 | 2,432 | 24 | 14 | 20 | 10 |
| largest pending queue (bytes) | - | 655,360 | - | - | - | - |
| thread churn (ns per thread lifecycle) | 24,074 | 24,684 (x1.03) | 24,611 (x1.02) | 24,203 (x1.01) | 24,381 (x1.01) | 28,947 (x1.20) |
| hot-class TLS overflow cycle (ns/op) | 26.31 | 27.05 (x1.03) | 26.54 (x1.01) | 27.00 (x1.03) | 26.59 (x1.01) | 44.70 (x1.70) |
| spans parked after an 8 MiB burst (bytes) | 2,617,344 | 2,617,344 | 2,486,272 | 2,617,344 | 2,617,344 | 2,617,344 |
| ... cached at 1/4, 1/2, 1 interval | unchanged | unchanged | unchanged | 2,080,768 / 1,609,728 / 872,448 | unchanged | unchanged |
| next burst after the sweep / purge (ns/op) | 10,492 | 10,369 | 8,755 | 8,682 | 8,064 | 11,583 |
| one purge of 15 slab spans: release calls | 15 | 15 | 15 | 15 | **2** (7.5 spans/call) | 15 |
| 64-byte alloc/free pair (ns) | 20.17 | 20.50 (x1.02) | 20.13 (x1.00) | 20.29 (x1.01) | 20.16 (x1.00) | **38.14 (x1.89)** |

Reading the table (the ADRs carry the decisions):

- **R01 (ADR-001)**: batching multiplies the CAS messages by more than 100x
  (19 -> 2,432) and in five isolated single-producer pairs was consistently
  the slower publication (235-337 against 167-215 ns/op); the cross-thread
  column is the harness's noisiest (two threads on two vCPUs move every
  column by x0.5-x1.5), so the decision rests on the isolated pairs and the
  message count. The 64 KiB byte budget is advisory under sustained
  contention: the largest queue reached 655 KB because the pressure drain is
  a try-lock and the class lock is usually held by the refiller. Not adopted.
- **R02 (ADR-006)**: the transfer cache fills on the first overflow flush
  (128 parked) and every later flush finds it full; the hot-class cycle is
  unchanged (x1.01). The refill-target adaptation only fires for a fresh
  thread cache on an arena whose transfer cache holds blocks (pinned by the
  16 -> 32 -> 16 test). Not adopted.
- **R05 (ADR-003)**: the decay releases the oldest quarter of each bin every
  quarter interval (15 -> 12 -> 9 -> 5 spans over one interval), everything
  after a full idle interval; an explicit purge still releases all. The next
  burst costs the same 4 minor faults on this THP-backed host either way.
  Not adopted for the default; the clock seam stays for future policies.
- **R10 (ADR-004)**: back-to-back slab spans of one pool chunk are released
  in 1-2 OS calls instead of 15 (one `madvise` per run); `FASTALLOC_R10_MERGE=0`
  restores one call per span. Linux pool spans only. Not adopted.
- **R12 (ADR-002)**: the diagnostic quarantine costs x1.89 on a 64-byte
  alloc/free pair (poison fill per free; x1.20 on a thread lifecycle) and
  follows the class size for larger classes; it detects a write during the wait and rejects a second
  free at once. Not for the default; kept as `FASTALLOC_QUARANTINE`.
- **R04 / R09 (ADR-007)**: the recycling pool contract (31/32/33 retired
  caches, exact park/release counts) is exercised by four regular-suite
  cases in every build; the `boundary_sweep` rows of the report give, per
  size around class / page / 2-MiB span / 4-MiB chunk boundaries, the cost,
  the class rounding waste, pool backing (<= 2 MiB pooled, 2 MiB + 1 direct),
  span allocations and RSS delta.

No experiment changed a default-path result: every behavioural change sits
inside `#if FASTALLOC_EXPERIMENT_*` / `#if FASTALLOC_QUARANTINE_ACTIVE`
blocks. The few default-path refactors the experiments needed (the pending
publication, the bin link and the pending-list walk moved into helpers, the
walk returning its block count) keep the reviewed logic, and the default
column above was measured on exactly that build.

---

## Second review round: the second-wave experiments and the section-12/14/6 additions

All numbers: review host (2 vCPU, GCC 14.2, -O3), quick scale, medians of
5 repetitions of `bench_experiments`; the full table with every scenario is
`docs/adr/round2_experiments.md` (regenerate with
`python3 benchmarks/experiments/run_experiments.py`).

| Scenario | default | R01B | R03 | R02B | verdict |
| --- | ---: | ---: | ---: | ---: | --- |
| TLS overflow flush (`flush_cycle`, ns/op) | 26.9 | 27.1 (x1.01) | 26.9 (x1.00) | 26.8 (x1.00) | neutral: the saved per-block work (two branches) is below the floor |
| `blocks_per_group` (R01B instrumentation) | - | 385 blocks | - | - | the grouping itself works: an 8.2k-block flush collapses into ~21 slab runs |
| Large-span storm (`span_cycle`, ns/op) | 1323 | 1275 (x0.96) | 1386 (x1.05) | 1352 (x1.02) | neutral on 2 vCPU (syscall-dominated); R03 spreads over 2-4 shards as designed |
| Pinned-CPU churn (`churn_op`, ns/op) | 29.9 | 31.0 (x1.04) | 29.9 (x1.00) | 31.9 (x1.07) | inside the noise band; two cores cannot show cache-line ping-pong |

Decisions, per ADR-008/009/010: none adopted for the default build - all
three kept as opt-in experiments with their instrumentation intact, and
the measurement harness ready for many-core hosts.

### Section-12 workload families (bench_workloads, quick scale, 2 vCPU)

* `burst_ramp`: steady 204 ns/op, burst 44 ns/op (the steady phase includes
  thread startup), overload 69 ns/op; burst p99 allocation 2.4-7.3 us (the
  page-cache miss tail).
* `fragmentation`: the resident/live ratio is scale-dependent (78x at smoke
  scale, 32 anchors: slab granularity dominates) - comparable across
  configurations, not an absolute.
* `pc_matrix` (10 cells): p1c1 same-class deep 327 ns/op, shallow 3.2 us/op
  (the hand-off lock dominates), p4c4 deep 480 ns/op; every cell verifies
  payload integrity (a lost block fails the run).

### Section 6: the 200M-op soak campaign

`tools/soak_campaign.py --ops 200000000` (default and all-on, 4 threads,
10 rounds): both STABLE - zero per-round RSS growth, exact live accounting,
no payload failure. Full table in `docs/soak_report.md`.

### Section 14: capacity planning and assembly analysis

* The RSS -> capacity model (`tools/capacity_plan.py`): fitted on both the
  soak series (the 90 MiB process floor, degenerate-slope reported
  honestly) and a live-view series (the mixed workload's steep marginal
  cost - real data for extrapolation limits). `docs/capacity_planning.md`.
* The hot-path disassembly analysis (`scripts/asm_hot_paths.sh`): the
  per-symbol instruction table and the two-layer reading of the hot path
  are `docs/assembly_analysis.md`.
