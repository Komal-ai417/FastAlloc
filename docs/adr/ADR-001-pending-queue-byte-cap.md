# ADR-001: Batched cross-thread returns with a pending-queue byte budget

## Status

Prototyped behind `FASTALLOC_EXPERIMENT_R01` (compiled out by default).
**Not adopted for the default build**: batching and the byte budget cost a
measurable cross-thread hand-off overhead and, under sustained contention,
the budget is advisory (a busy class lock defers the drain). The default
path stays selectable at run time: `FASTALLOC_R01_BATCH=64` with
`FASTALLOC_R01_PENDING_KB=65536` reproduces the default single-CAS
publication for every realistic bin (one message, budget never reached).

## Question

Should FastAlloc publish cross-thread deferred returns in bounded batches
under a byte budget, as snmalloc (`remotecache.h`,
`RemoteDeallocCache::reserve_space`) and mimalloc (`free.c`,
`MI_FREE_BATCH_BYTES`) do, instead of one CAS for a whole thread-exit bin?

## Source of the idea

Section 9.1 R01 of the audit brief (snmalloc `28004f0`, mimalloc `2ee7ccf`):
bound the deferred-return cache by bytes as well as by count, batch by
destination, measure messages and blocks per publication.

## Existing design

The thread-exit hand-off (`TLSCache::FlushToGlobalHeap` -> `DeferBinToPending`)
and the contended flush paths (`DeallocateBatchClass`, `DeallocateBatch`) push
a single-class, single-arena list onto the destination arena's pending queue
with ONE CAS. A refill (`AllocateBatch`) feeds the whole queue to the caller,
re-parks a short remainder and drains an over-long one into the slabs; the
63/64/65 cutoff at thread exit and the 255/256/257 stats boundary are covered
by existing tests. Nothing bounds the queue by bytes.

## Alternatives considered

1. **Byte cap only** (the original ADR-001 text): add the per-queue byte
   budget but keep single-CAS publication. Rejected: the count cutoff is
   already exact at the thread-exit boundary, and the stranded-memory case
   that matters is the *contended* flush of a large TLS bin, where the whole
   half-bin (up to 8192 blocks) parks on the queue.
2. **Batching by destination slab** (snmalloc's same-slab messages): needs a
   per-slab hash set in the publisher; FastAlloc's blocks already carry
   their slab pointer, but the per-block slab work is exactly what the
   pending path defers to the refiller. Deferred (R01 second half).
3. **Batching by destination with a byte budget** - chosen for the
   prototype: the publisher cuts the list into batches of at most
   `FASTALLOC_R01_BATCH` blocks (one CAS each = one message), tracks the
   queue's bytes, and drains the queue itself when a publication pushes it
   past `FASTALLOC_R01_PENDING_KB` (try-lock: a busy class lock leaves the
   surplus for the next refill or purge, as today).

## Implementation (src/global_heap.cpp, `GlobalHeap::PublishPending`)

- Batch cut: a plausibility-guarded walk of at most `batch_limit` links; the
  batch tail is terminated, the batch is published with the established
  release-CAS protocol, and the walk continues with the remainder.
- Byte accounting, exact at quiescence: the publisher adds the batch's
  bytes BEFORE the CAS that links it - a drainer that exchanges the head
  before the link cannot take the batch, so its bytes stay counted - and
  the drainer (`PendingTaken`) subtracts exactly the blocks it processed or
  dropped (`ProcessPendingListLocked` now returns that count).
- Pressure drain: after a publication the publisher compares the queue's
  byte count with the budget and, if over it, try-locks the class and runs
  `DrainPendingReturns` (slab work on the publishing thread, bounded by one
  queue).
- Telemetry: `pending_queue_pushes` now counts messages (one per batch);
  `FastAllocTestPendingBytes(a, c)` and `FastAllocTestPendingBytesHighWater()`
  are test hooks.

## Correctness argument

The batch protocol is the existing MPSC protocol applied per batch: every
batch is a complete, null-terminated list before its CAS, and the retry loop
rewrites only the batch tail's link. A drainer exchanges the head, so it sees
either the old complete list or the new one; no partial batch is observable.
The byte counter is a relaxed atomic: pre-add/subtract-after-take keeps it
exact once every publisher and drainer has finished, which
`R01Test.PendingByteAccountingIsExactAfterThreadExits` pins (eight concurrent
exits, then `fast_alloc_purge()` leaves every queue at exactly zero bytes).
The pressure drain holds the class lock only for one queue and never while
publishing. TSan: the full suite under `-fsanitize=thread` passes (23/23
CTest entries, GCC 14.2).

## Complexity and memory bound

About 60 lines in `PublishPending`, one `uint64` per (arena, class) queue
= 64 KB of static memory (16 arenas x 512 classes). No per-block overhead.

## Platform constraints

None beyond the existing atomics; compiled out entirely unless enabled.

## Benchmarks and observed effects (review host: 2 vCPU, GCC 14.2 -O3)

Tests (Release build with the experiment, 26/26 CTest entries incl. the
regular suite): `R01Test.PublishesInBatchesOfTheConfiguredLimit` (limits
1/8/32/64: pushes == ceil(blocks / limit), blocks derived from the exact
byte count), `R01Test.QueuePastItsByteBudgetIsDrainedByThePublisher` (a
budget below one batch leaves zero parked bytes), the accounting test above.

`bench_experiments` `cross_thread` and `thread_churn` (one producer, one
consumer, 64-byte blocks, 200,000 blocks; 400 short-lived threads of 32
blocks; quick scale, one process per configuration, medians of 7 repetitions
on the review host; the full table is `benchmarks/results/experiments_report.md`,
regenerated by `run_experiments.py`):

| Configuration | hand-off | thread churn (lifecycle) | messages published | largest queue |
| :-- | --: | --: | --: | --: |
| default (one CAS per list) | 187.9 ns/op | 24.1 us/thread | 19 | not tracked |
| R01, batch 32, budget 64 KiB | 215.9 ns/op (x1.15) | 24.7 us/thread (x1.03) | 2,432 | 655,360 bytes |

The hand-off column is the noisiest of the harness even with one producer and
one consumer (run-to-run medians of the unchanged default ranged over
167-216 ns/op across passes, and the unrelated experiments moved it by
x0.5-x1.1); in five isolated single-producer pairs R01 was consistently the
slower one (235-337 against 167-215 ns/op): every batch is one more CAS and
one more byte-accounting step on the freeing thread. The thread-churn column
is stable within a few percent. What the run establishes: batching
multiplies the CAS count by the number of batches (19 whole-list
publications became 2,432 messages) for no hand-off gain, and the byte budget
is advisory under sustained contention - the largest single queue reached 655
KB against a 64 KB budget, because the pressure drain is a try-lock and the
class lock is usually held by the refiller; the queue was drained by the next
refill, as in the default design.

## Decision

Not adopted for the default build. The default single-CAS publication remains
the better trade-off for FastAlloc's bin sizes: batching multiplied the message
count by more than 100x and made the freeing thread's publication slower, and
the budget did not bound the stranded memory under contention. The experiment
stays selectable for workloads that show remote memory stranded past the next
refill.

## Conditions for revisiting

- A workload with many hot large classes (> 1 KiB) and long-lived producer /
  consumer pairs where `pending_bytes_high_water` and RSS show memory stranded
  past the next refill: try batch 64 with a 64 KiB budget first.
- If the batching is revisited, make the pressure drain a blocking lock for
  queues past twice the budget (bounded wait), and re-measure the hand-off
  cost per batch size.

## Rollback

Build without `FASTALLOC_EXPERIMENT_R01` (the default): the code is compiled
out and the library is the reviewed design byte for byte.
