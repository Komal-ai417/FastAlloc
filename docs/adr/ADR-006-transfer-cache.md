# ADR-006: Bounded transfer cache for hot classes and adaptive refill targets

## Status

Prototyped behind `FASTALLOC_EXPERIMENT_R02` (compiled out by default).
**Not adopted for the default build**: the hot-class overflow cycle shows no
measurable gain on the review host (the transfer cache is full after one
overflow flush, so every later flush parks nothing), and the refill-target
adaptation only fires when the transfer cache serves a whole refill, which
needs a fresh thread cache on an arena whose transfer cache holds blocks.
Decision details below; the default path is unchanged.

## Question

Section 9.1 R02 of the audit brief (tcmalloc `cdbb11ce`): prototype a
bounded transfer cache for hot classes, or adapt refill targets using
observed misses and idle capacity; compare with the existing doubling ramp.

## Source of the idea

tcmalloc's `TransferCache` (central free list <-> thread cache: a batch of
pointers moves with one lock, no per-object span work) and its low-water
shrink; mimalloc's `MI_RETIRE_CYCLES`/free-list warm-up idea: keep recently
freed blocks where the next refill finds them without walking slabs.

## Existing design

The TLS overflow flush (`TLSCache::DeallocateBlockSlow` -> `DeallocateBatchClass`)
returns half the bin (up to 8192 blocks) to the slabs when the class lock is
free - per-block `Slab::Deallocate`, slab list moves - or parks the whole list
on the pending queue (one CAS) when the lock is contended. A refill feeds
from the pending queue first, then steals from foreign arenas' pending
queues, then walks slabs and finally carves. The refill target doubles on
every miss up to `CACHE_LIMITS/2` and never shrinks.

## Alternatives considered

1. **Per-CPU transfer cache** (tcmalloc proper): needs CPU identification,
   migration and portability work the brief asks to isolate; rejected here.
2. **Transfer cache per (arena, class) under the class lock** - chosen: no
   new lock, no per-CPU state, the natural home of the arena's free blocks.
3. **Adaptive refill target alone**: halve the target when the arena had idle
   capacity - implemented as the second half of the same experiment, since
   the transfer cache is what makes "idle capacity" observable.

## Implementation (src/global_heap.cpp, src/tls_cache.cpp)

- `Arena::transfer_[class]`: a 128-slot array of `FreeBlock*` + count, for
  the 16 hot classes (block sizes 16-256 B), guarded by the class lock.
- `TransferInsertLocked`: the uncontended TLS overflow flush parks up to
  the free room with no slab work; the remainder goes through
  `ProcessBatchLocked`. A contended flush still publishes to the pending
  queue (unchanged).
- `TransferTakeLocked`: a refill takes up to its target from this arena's
  transfer cache, then from a foreign arena's under the steal's try-lock,
  before any slab walk. `AllocateBatch` reports `transfer_served`.
- `TransferDrainLocked`: `PurgePageCache` drains the transfer caches (step 1,
  under the class lock) so their slabs can empty and reach step 2.
- Adaptive refill (`TLSCache::AllocateBlockSlow`): if the transfer cache
  served the whole batch and the target exceeds the initial 16, the next
  target halves; every other outcome keeps the doubling ramp (the default
  behaviour exactly).

## Correctness argument

Every transfer-cache operation runs under the class lock of its (arena,
class), which is also the lock the slab lists use: a block is either in the
transfer array, on a slab free list, in the pending queue, in a TLS bin or
live - never in two. Parked blocks carry the FREE stamp (set when the TLS bin
released them), so a stale double free is rejected by the regular liveness
check. The refill takes whole blocks with intact headers; `append_batch`
links them with the same plausibility walk as the pending feed. A purge
drains the caches under the lock before the page-cache release, so no
parked block survives a purge. TSan: the full suite passes under
`-fsanitize=thread` (CI row `experiments-r02-tsan`).

## Complexity and memory bound

~90 lines. Static memory: 16 arenas x 16 classes x 128 pointers = 256 KB.
Parked blocks: at most 128 x 256 B per (arena, class) = 8 MiB process-wide
worst case; every parked block is a block that would otherwise sit on a slab
free list or the pending queue, so no memory is added to the system.

## Platform constraints

None; compiled out unless enabled.

## Benchmarks and observed effects (review host: 2 vCPU, GCC 14.2 -O3)

Tests (Release build with the experiment, 26/26 CTest entries incl. the
regular suite): `R02Test.OverflowFlushParksBlocksInTheTransferCache` (128
parked after one overflow flush; the next 8256 allocations draw the cache
down and every payload verifies), `R02Test.TransferCacheStaysBounded` (full
at 128 after each of five rounds), `R02Test.PurgeDrainsTheTransferCache`,
`R02Test.RefillTargetHalvesWhenTheTransferCacheServesTheWholeBatch` (16 ->
32 -> 16 on a fresh cache of the same arena, 128 - 16 - 32 parked after),
`R02Test.HotClassChurnFromFourThreadsKeepsEveryPayload`.

`bench_experiments` `hot_class` (one thread, 80-byte class driven past its
8192-block TLS limit, 30 rounds, quick scale, medians of 7 repetitions):
26.3 ns/op in the default build against 26.5 ns/op with R02 (x1.01) - no
measurable gain. The transfer cache fills on the first flush and every later
flush finds it full, so the per-flush slab work it saves is paid once, not
per round. `transfer_parked` = 128 in the experiment column; the whole table
is `benchmarks/results/experiments_report.md` (regenerated by
`run_experiments.py`).

## Decision

Not adopted for the default build: no measurable hot-class gain, 256 KB of
static memory and one more structure to drain on purge. The adaptive refill
target is sound but needs the transfer cache to be observable; it is kept
inside the experiment.

## Conditions for revisiting

- A workload whose refills are small and frequent on one hot class (many
  short-lived threads, one or two classes): measure with
  `FASTALLOC_EXPERIMENT_R02` and compare `hot_class` and `thread_churn`
  against the baseline in the same report.
- A per-CPU transfer cache becomes viable once a portable CPU id exists
  (sched_getcpu on Linux, GetCurrentProcessorNumber on Windows); revisit
  together with the R01 batching.

## Rollback

Build without `FASTALLOC_EXPERIMENT_R02`: compiled out, default library
unchanged.
