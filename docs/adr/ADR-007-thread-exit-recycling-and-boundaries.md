# ADR-007: Thread-exit recycling at the pool limit and boundary measurements (R04, R09)

## Status

Adopted as **tests and measurements only**: no allocator code changed for
R04 (the 32-slot cache pool already implemented the contract) and none was
needed for R09 (the boundary sweep is a measurement scenario). Both run in
every build.

## R04 - recycling after bursty thread exits

### Question

Section 9.1 R04: exercise recycling after bursty thread exits, heap adoption
and delayed TLS destructors; at the reviewed 32-cache limit include 31, 32 and
33 retired caches with observed occupancy; confirm a later destructor cannot
keep using a cache now serving a live thread; keep native (pthread keys) and
emulated (Windows FLS) outcomes separate.

### Source of the idea

The brief's reference to mimalloc's `MI_RETIRE_CYCLES`/heap adoption and to
the earlier review's 32-cache limit; no third-party implementation copied.

### Existing design

`TLSCache::~TLSCache` flushes the bins, then `RecycleOrFreeCache` parks the
cache object in a 32-slot pool (`CachePool::Push`) or returns its pages to the
OS when the pool is full. A new thread pops the most recently parked cache
(`CachePool::Pop`) and starts from clean state (bins zeroed, refill ramp reset
in `FlushToGlobalHeap`). pthread key destructors and FLS callbacks run
synchronously on the exiting thread, so a retired cache is never in use by
its former owner when it is parked.

### What was added

Test hooks only (`tests/test_hooks.h`, `src/tls_cache.cpp`):
`FastAllocTestCachePoolCount`, `FastAllocTestCacheAddress`, and two event
counters (`pushes` into the pool, `frees` to the OS) that count only while a
test armed them (`FastAllocTestCountCachePoolEvents`) - one relaxed load per
thread exit otherwise.

`ConcurrencyTest.RetiredCacheIsRecycledByTheNextThread`: one retiring cache is
accounted exactly once (parked or released), the pool never exceeds 32, and
the next thread re-uses the parked object (same address) with clean state.

`ConcurrencyTest.PoolLimitAt31_32_33RetiredCaches`: 31, 32 and 33 threads are
alive together and exit together (sequential threads would not do: each pops
the cache the previous one retired). With `remaining` = what the pool still
holds after the thread creations popped from it, `parked = min(n, 32 -
remaining)` pushes and `n - parked` releases are asserted exactly, as is the
occupancy afterwards.

`ConcurrencyTest.BurstyThreadExitsKeepEveryLiveBlockValid`: 33 short-lived
workers exit while this thread holds tagged blocks; every held payload is
intact and the next allocations are distinct from every live block.

`ConcurrencyTest.LiveThreadKeepsItsCacheWhileOthersRetire`: this thread's
cache object is unchanged while 20 workers retire and recycle.

### Observed (review host)

All four cases pass in the default Release build (25/25 CTest entries) and
in every experiment configuration (26/26 each); the Windows side is
exercised by the existing `build-test` and `msys2-mingw` jobs (FLS path).

### Platform constraints

The pool events are counted identically on both platforms; the "delayed
destructor" question is answered by construction (synchronous destructors),
not by a test that could simulate a delayed one on Linux.

## R09 - sizes around class, page, span and chunk boundaries

### Question

Section 9.2 R02/R09: compare small and large allocations at +/-1 around real
size-class, page, 2-MiB span and 4-MiB chunk boundaries, accounting for
overhead; verify whether a span was actually pooled; measure internal
rounding waste, page traffic and RSS.

### What was added

`bench_experiments` scenario `boundary_sweep` (every build): 18 requests from
15 B to 4 MiB + 1 - each around a class boundary (16, 8176/8177, 8192), the
page size (4095/4096/4097), the 2-MiB pool-span cap and the 4-MiB chunk size.
Per size it reports ns/op (small sizes 40,000 iterations at quick scale,
large 24), the class rounding waste (`ClassIndexToSize(RequestToClass(r)) -
16 - r` for small requests, page rounding for large ones), whether the span
is pool-backed (`OSMemory::IsPoolBacked`), OS span allocations and the RSS
delta over the run. Every payload is written at both ends and verified.

### Observed (review host, quick scale, default build)

The report `benchmarks/results/experiments_report.md` holds the per-size
rows. Structural facts they pin: requests up to 2 MiB (header included) are
pool-backed on Linux, 2 MiB + 1 and above are direct mappings; a request
one byte over a class boundary pays the next class's 16 B of waste; the
span/chunk rows cost microseconds per operation (mapping or page faults),
which is why the boundary comparisons for large sizes are per-span, not
per-byte.

## Rollback

None needed (no production code).
