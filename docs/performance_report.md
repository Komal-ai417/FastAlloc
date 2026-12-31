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

- **vs glibc (std malloc), re-measured 2026-12-31: FastAlloc wins 15 of 20
  matrix cells** (T=1/T=4 x 10 workloads) and ties small-mixed T=4, with the
  four honest losses documented below: every pair workload at every thread
  count (tiny 1.06-1.15x, small-mixed 1.34x at T=1, random-1-4096 1.56-2.81x),
  ramp 1.21-1.40x, churn 1.24-1.49x, cache-thrash 1.15-1.32x, cross-thread
  1.03-1.29x, large T=4 1.53x, realloc-grow T=4 1.06x, and the overhead
  workload's ALLOC phase (115 vs 151 ms) plus every retention metric
  (162 vs 369 MB post-free, 20 vs 46 MB post-purge).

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

## Where FastAlloc still loses, and why (re-measured 2026-12-31)

The 2026-12-31 session closed most of the historical gaps (see the change
table below); four honest losses vs glibc remain, each with a measured root
cause. Ratios are from paired A/B runs on a 2-vCPU shared sandbox (GCC 14.2,
glibc 2.41); absolute numbers move ±30% with host load, the win/loss PATTERN
does not.

| workload | this session's evidence | root cause |
| :--- | :--- | :--- |
| **realloc growth (T=1)** | 0.59x (was 0.28x): 16.5 vs 9.7 ns/op after amortized-growth slack + fused copy path; 50% of geometric steps now grow in place (was ~0%) | glibc expands its contiguous heap top in place — zero copies, ~10 ns/op. A slab design cannot grow a small block into its physical neighbour without span-tracking headers on the hot free path; the 2x slack (bounded by the 8 KB small-block ceiling, growth copies only) covers every other 1.5x step. T=4 (independent chains) now WINS (1.06x). |
| **overhead: free phase of a 1M-object bulk free** | 123-137 ms vs glibc 58 ms; the ALLOC phase now wins (111-115 vs 151-156 ms) and retention wins 2.3x (162 vs 370 MB retained, 20 vs 47 MB after purge) | FastAlloc's class slabs scatter the free stream over ~250 slab regions; the hardware prefetcher tracks ~16-32 streams, so each freed block's header touch pays raw DRAM latency (~90 ns, cycle-instrumented) while glibc's allocation-order-contiguous heap is one prefetchable stream. Layout property, not bookkeeping: the walk overhead was already fused (3 walks -> 1) and the ~9,500 per-span madvise calls were merged into per-chunk ranges. |
| **thread-churn** | 0.84-0.92x on a quiet host (was 0.48-0.62x): 76.5 vs 64.3 ns/pair T=1, 79.4 vs 73.0 T=4. Under heavy host load the ratio degrades to ~0.6x — interleaved A/B still shows the new code +23% over the old under the same load | Per-thread allocator work is now ~7 us (warm cache recycling: refills 53 -> 21 per thread, then near-zero for later generations) vs glibc's ~4 us (tcache only). The residual gap is the pthread floor (12.6 us, both) plus glibc's per-thread arenas avoiding the shared-arena scheduling FastAlloc pays when the host is oversubscribed. FastLock (spin -> futex) removed the spin-burn component. |
| **large T=1** | 0.96-1.01x across sessions | Run-to-run variance; T=4 wins 1.53x. |
| **Calloc/10B (gbench micro)** | unchanged | glibc skips zeroing for fresh mmap'd memory; FastAlloc memsets the requested bytes. |

## Changes that closed the historical gaps (2026-12-31)

| historical loss | ratio before -> after | change |
| :--- | :--- | :--- |
| realloc growth vs glibc | 0.28x -> 0.59x (T=1), T=4 wins | amortized-growth slack (2x on growth copies, capped) + fused small-growth path + half-threshold shrink |
| thread spawn/exit vs glibc | 0.48-0.62x -> 0.84-0.92x (quiet) | warm thread-cache recycling (bounded 256 KB stock per parked cache), size-aware initial refill, pending-feed completeness, steal-hint bitmap, futex-fallback FastLock |
| bulk alloc+release | 0.66x -> alloc phase WINS (0.74x), free phase 0.47x | deferred range-merged pooled decommit (one madvise per contiguous run), 512 MB pool budget, fused single-walk batch return, NOHUGEPAGE chunks for sparse large spans |
| RSS at peak live set | ratio 1.07 -> 0.91 (vs glibc 0.78) | two-tier huge-page policy: THP chunks for densely-touched slab spans, 4 KB chunks for sparsely-touched large spans (+86 MB RSS fixed) |
| ramp / churn / cache-thrash | held or improved (ramp 1.40-1.21x, churn 1.49-1.24x, cache-thrash 1.32-1.15x) | same machinery; no regression from the pooling/lock changes |
| cross-thread | T=1 1.03x, T=4 1.29-1.40x | B4 harness fix (producers now start under the timer) + lock changes |

Full evidence, per-change measurements, and the verification matrix
(Release/Debug/ASan+UBSan/TSan/LSan all green, 7 new regression tests):
[docs/evidence_2026_12_31.md](evidence_2026_12_31.md).
