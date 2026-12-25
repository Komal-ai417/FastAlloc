# ADR-004: Coalesced pooled-span release and the dry-run decommit hook

## Status

Prototyped behind `FASTALLOC_EXPERIMENT_R10` (compiled out by default).
**Not adopted for the default build**: the merge turns one purge's 15
release calls into 1 (15 spans per call) for back-to-back slab spans of one
pool chunk, but the saving only materialises at purge time, which is
page-granular and rare, and the merge rule is Linux-pool-only (Windows
releases per span by reservation). Kept as an experiment with its dry-run
measurement hook; the default stays one call per span.

## Question

Section 9.2 R10: identify the mapping/release calls made under class and
page-bin locks and prototype detaching owned work under the lock; prototype
coalescing adjacent decommits only where provenance, policy, mapping and
reservation boundaries allow; compare syscall counts.

## Source of the idea

libpas (R10, `pas_deferred_decommit_log.c`): adjacent deferred decommit
ranges are merged (address-keyed min-heap, `next.begin == range.end` with a
matching memory flavor) so one decommit covers a contiguous run, and a
`pretend_to_decommit_all` dry-run hook executes the identical logic with
`for_real=false` so tests can assert syscall counts and merge behaviour.

## Existing design

`PurgePageCacheLocked` detaches every bin's list under the bin lock and
releases each span through `OSMemory::FreePages` one at a time: pooled spans
(`madvise(MADV_DONTNEED)`, Linux) or direct mappings (`munmap` + remap of
the kept header page). Spans of one size class are carved from the pool
chunk bump by bump, so consecutive slabs of one class are adjacent in one
chunk - exactly the runs a merge should join. Nothing observed syscall
counts before this experiment (RSS cannot distinguish 10 madvises from 1).

## Alternatives considered

1. **Coalesce everything adjacent by address**: unsafe - two adjacent
   direct mappings may be separate `mmap`s with header pages to keep, and a
   range that crosses from a pool chunk into a neighbouring mapping the
   pool does not own must never be madvised as one.
2. **Same-reservation merge (Windows registry)**: split tails and their head
   spans share a reservation, so they could merge; but every `AllocatePages`
   on Windows is its own reservation, so the common case (slab spans) never
   merges. Left out of this prototype.
3. **Merge within one bin only, pool-backed spans of one chunk only** -
   chosen: sort the detached list by address (at most 64 entries, insertion
   sort), join a span to the current run only when `run_end == next` AND
   `OSMemory::SamePoolChunk(run, next)`, release each run with one call.

## Implementation (src/global_heap.cpp, src/os_memory.cpp)

- `ReleaseDetachedSpans(list, pages, count)` is now the single release path
  of the page cache (purge and R05's decay sweep). Default: one
  `OSMemory::FreePages` per span. R10 (merge on): the sort-and-join above;
  a run of k > 1 spans is released with one
  `OSMemory::ReleaseMergedPoolSpans(run, k * span_bytes)` - a single
  `madvise(MADV_DONTNEED)` over the run, legal because every span of the run
  lies inside one pool chunk. Direct mappings and Windows keep the per-span
  path (header page / reservation semantics), through `SamePoolChunk`'s
  false and `ReleaseMergedPoolSpans`' false.
- Dry run (`FastAllocTestSetDecommitDryRun(true)`): the identical walk,
  sort and count, but no OS call; the spans leave the cache either way (the
  libpas semantics: the log is consumed, the pages are not released).
- Counters: `FastAllocTestDecommitCalls/Spans/DryRunCalls` for the release
  helper and `OSMemory::FreePagesCalls()` (one `uint64` per release, page-
  granular path only) for the real OS calls; `FASTALLOC_R10_MERGE=0`
  restores one call per span at run time.

## Correctness argument

A run is built only from spans of ONE bin (same page count) whose addresses
are contiguous AND lie in one pool chunk, so `[run, run + k * span_bytes)` is a
page-multiple range entirely inside one 4-MiB chunk mapping that the pool
owns: one `MADV_DONTNEED` over it drops exactly the pages the per-span calls
would drop. The spans are detached from every bin and subtracted from
`page_cache_total_bytes` before the release, under the bin lock, as the
default path does; the merge happens after the lock is released, so a
concurrent `PageHeapFree` admission never counts detached spans. No page is
reused while its release is pending: a released span is in no bin and the
pool's bump pointer never revisits carved space. The kept-header-page rule
applies to direct mappings only, which the merge never joins. ASan+UBSan:
the full suite passes (CI row `experiments-r10-asan`).

## Complexity and memory bound

~60 lines plus two `OSMemory` queries; no extra memory (the sort is in-place
on the detached list).

## Platform constraints

Linux span pool only (`SamePoolChunk` false elsewhere); on Windows and under
`FASTALLOC_WINVA_EMULATION` the merge is inert and the tests assert one call
per span.

## Benchmarks and observed effects (review host: 2 vCPU, GCC 14.2 -O3, Linux)

Tests (Release build with the experiment, 26/26 CTest entries incl. the
regular suite; 5 `R10Test` cases): `AdjacentSlabSpansAreReleasedInOneCall`
(15 slab spans carved back to back: dry-run counts 1 call / 15 spans with no
OS call and the cache consumed; the real purge makes exactly
`DecommitCalls` OS calls, 1 for the 15 spans), `MergeOffReleasesOneCallPerSpan`
(`FASTALLOC_R10_MERGE=0`: 15 calls, 15 OS calls), `SpansOfDifferentBinsAreNeverMerged`
(2 slab spans + 1 large span in another bin: 3 calls), `OnlyAdjacentSpansOfOneChunkAreJoined`
(4096 blocks in two groups with a 256-KiB pooled block carved between them:
16 spans, >= 2 calls, some slab spans joined), `SlabSpansArePoolBacked`.

`bench_experiments` `purge_syscalls` (16 x 256 blocks of a 224-byte class,
quick scale, one purge): 15 cached spans -> **2 release calls covering 15
spans** (7.5 spans/call; 1 call in isolated runs - the run of back-to-back
spans is split only by a pool-chunk boundary or an intervening carve) with
the merge, 15 calls (1.0 spans/call) with `FASTALLOC_R10_MERGE=0`. A purge
releases 15 spans in one or two madvise calls instead of one syscall per
64-KiB slab span. The whole table is `benchmarks/results/experiments_report.md`.

## Decision

Not adopted for the default build: the saving is real but confined to purge
time and to Linux pool spans, and the default's per-span release is the
simpler invariant to keep across platforms. The dry-run hook and the
counters stay available inside the experiment for any future decommit work.

## Conditions for revisiting

- A workload that purges often (`fast_alloc_purge()` in a loop, or R05's
  decay sweeps at a short interval) on a many-slab class: measure
  `purge_syscalls` and the sweep duration with the experiment.
- Windows: a same-reservation merge in `WinReservationRegistry` (split
  tails) would make the rule symmetric; revisit with a reservation-boundary
  test.

## Rollback

Build without `FASTALLOC_EXPERIMENT_R10` (default), or set
`FASTALLOC_R10_MERGE=0` at run time.
