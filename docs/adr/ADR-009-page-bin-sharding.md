# ADR-009: Page-local sharding of the global page bins

## Status

Prototyped behind `FASTALLOC_EXPERIMENT_R03` (compiled out by default).
Not adopted for the default build: on the 2-vCPU review host the large-span
storm shows no gain (the lock is uncontended at two threads), and the
default build must not pay for a sharded layout it does not use. The
experiment proves the mechanism and keeps the measurement harness
(`shards_used`, span-cycle comparison) ready for many-core hosts.

## Question

Section 9, second half (R03): every span park and every reuse takes one of
the `MAX_CACHED_PAGES`+1 page-bin locks; with many threads those locks
serialize. Shard the bins so concurrent traffic spreads, and shard by span
address so a producer's spans stay local to one shard.

## Source of the idea

The audit brief's "page-local sharding": the shard of a span follows its
own first page (address % shards), which is the same locality property that
page-based allocators (mimalloc's page queues, SuperMalloc's per-CPU
magazines) exploit; contrast tcmalloc's single pageheap lock, which is the
contention case the experiment tries to avoid.

## Existing design

`page_bins_` is one `PageBin {lock, head, count}` per page count 1..512;
`PageHeapFree` parks, `PageHeapAllocate` pops (exact bin, then best-fit
split scan through the lock-free `page_nonempty_` hints). All under the
same locks regardless of thread or address.

## What was built

- The storage becomes `page_bins_[pages * kR03Bins + shard]` with
  `kR03Bins` = 1 in the default build (the index math folds away: same
  layout, same code paths) and 8 in an R03 build.
- The shard of a span = its first page number modulo
  `FASTALLOC_R03_SHARDS` (1..8, default 4): spans of one region share a
  shard, unrelated regions spread.
- Insert paths (`PageHeapFree`, the split tail) park in the span's own
  shard with one lock - no scan. Pop paths (`PageBinPopAny`) try every
  shard of the size in turn; the per-size non-empty hint is only cleared
  when the last shard empties (all-shards check under each shard's lock, on
  the cold path). Sweeps (R05), purge, the span-count hook and the
  pointer audit walk every shard.
- Per-shard retention cap: the cap now applies per shard, so a sharded bin
  retains up to `shards x cap` spans of one size; the global byte cap
  (FASTALLOC_PAGE_CACHE_MB) still bounds the whole cache.

## Tests and benchmarks

- `tests/test_experiments.cpp` `R03Test`: eight back-to-back 33-page spans
  spread over the shards and the per-shard counts are observable; the shard
  count clamps to 1..8; pops serve every shard until the bin is empty
  (byte accounting exact); four threads of large-span traffic keep every
  payload.
- `bench_experiments` `page_bin_contention`: threads x large-span
  alloc/free cycles, plus `shards_used`.
- CI: `r03-release` (tests + quick benchmark) and `r03-tsan` (the bin
  locking changed: TSan watches the shard selection and the cross-shard
  hint updates), plus the combined second-wave row.

## Measurements

Quick scale, medians of 5 (docs/adr/round2_experiments.md): the 4-thread
large-span cycle measures 1.32 us/op baseline against 1.39 us/op with R03
(x1.05, within the noise band) on the 2-vCPU host - the bin lock is not
the bottleneck at two cores; the syscall (madvise/munmap on release)
dominates. `shards_used` = 2, and `cached_at_full` shows the per-shard
retention effect the ADR predicted (4 shards x the per-bin cap: 8.7 MB
parked against the baseline's 2.6 MB). The gain the mechanism can deliver
needs a host with more cores than the review sandbox has.

## Decision

Not adopted for the default build; kept as the opt-in for many-core
measurement. The default layout must stay a single bin per size (the
reviewed design).

## Conditions for revisiting

- Measure on >= 8 cores with the same scenario; adopt only if the span
  cycle improves beyond the x0.5-x1.5 noise band AND no small-block
  regression appears (the split scan now iterates shards).
- Consider `shards = cpus` as the default instead of 4 if adopted.

## Rollback

Build without `FASTALLOC_EXPERIMENT_R03`: the array collapses to one bin
per size and every helper returns the reviewed single-bin behaviour.
