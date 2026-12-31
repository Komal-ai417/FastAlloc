# ADR-002: Delayed reuse / bounded quarantine for freed blocks (diagnostic build)

## Status

Prototyped behind `FASTALLOC_QUARANTINE` (compiled out by default, and
inactive in a `FASTALLOC_DEBUG` build where the registry already detects
double frees exactly). **Rejected for the default path, kept as a
diagnostic configuration**: the quarantine delays reuse (a freed block
cannot be handed out again until 256 newer frees have passed), so a write
through a dangling pointer leaves evidence in the poison and is reported
when the block leaves - at the price of a poison fill on every free
(measured below) and up to 256 x 8 KiB of delayed blocks per thread.

## Question

Section 9.2 R12: evaluate an optional bounded quarantine, delayed reuse and
separated metadata for the diagnostic configuration; test correct freeing,
reuse delay, independent size/alignment checks, memory limits and
diagnostics using supported API contracts; quantify memory and latency
costs; avoid silently imposing debug instrumentation on Release.

## Source of the idea

mimalloc (`page.c`, `MI_SECURE_REUSE_DELAY`) delays the reuse of locally
freed blocks; hardened_malloc quarantines freed blocks in a bounded FIFO per
size class and tests the delayed double-free pattern (`free(p); free(q);
free(p)`).

## Existing design

Release builds stamp every block LIVE at hand-out and FREE when it enters
any free container (`src/slab.h`, process-private key), so a second free of a
freed block is rejected wherever it sits; the debug registry
(`FASTALLOC_DEBUG`) detects double frees exactly and aborts. Reuse is LIFO
and immediate: the next allocation of a class returns the most recently
freed block.

## Alternatives considered

1. **Quarantine inside the debug build**: redundant with the registry.
2. **Randomized FIFO per size class** (hardened_malloc): more state; a single
   per-thread FIFO over all small classes gives the same delayed-reuse
   property with one ring.
3. **Bounded per-thread FIFO, single ring, entry and byte limits** -
   chosen; poison at entry, verify at exit, link into the block's own bin
   by its header.

## Implementation (src/tls_cache.cpp, src/experiments.h)

- `TLSCache::DeallocateBlock` (release path): after the liveness check the
  block is stamped FREE, poisoned over its usable bytes and pushed into the
  ring (`QuarantinePush`); it is linked into its bin only when it leaves
  (`QuarantineEvictOne`), after the poison is verified byte by byte - a
  mismatch is reported once per process (`[fastalloc-quarantine] ... use-after-
  free write`) and counted (`FastAllocTestQuarantineUafReports`).
- Limits: `FASTALLOC_QUARANTINE_SLOTS` (0-256, default 256) and
  `FASTALLOC_QUARANTINE_KB` (1-4096, default 64); the oldest entry leaves
  until a new one fits both (an empty ring takes any single entry).
  Slots 0 disables the wait (the block links at once).
- `QuarantineDrain()` runs first in `FlushToGlobalHeap`, so thread exit and
  `fast_alloc_purge_thread_cache()` never leave entries behind with a
  retiring cache. Large blocks are not quarantined (the TLS large cache
  keeps its own path); debug builds compile the quarantine out.
- Tests that pin recycling ROUTING call `DrainQuarantineForTest()` first;
  eight existing cases were adapted to delayed reuse (their intent kept:
  routing to the true class, exactly {A, B} after a guarded double free,
  the block still comes back, LIFO replaced by "not before the ring turns
  over").

## Correctness argument

A quarantined block carries the FREE stamp from entry on, so a second free
is rejected by the regular liveness check without the ring's help (the
hardened_malloc delayed double-free is here an immediate rejection). It is
in no free list, so no refill can hand it out; its header (`slab`,
`class_index`, stamp) lies in front of the user area and stays intact, which
is what routes it to its own class bin at eviction. Live-byte accounting is
unchanged: the free is counted when the block is accepted (it is no longer
the user's), and the delayed blocks are free memory, not live. The ring is
per-thread and needs no atomics. ASan+UBSan: the full suite passes (CI row
`experiments-r12-asan`).

## Complexity and memory bound

~80 lines. Per thread: 256 x 16 B of ring (4 KiB) plus the delayed blocks,
at most min(256 entries, 64 KiB by default; the byte limit bounds the 8 KiB
classes to 8 entries) - worst case 256 x 8 KiB = 2 MiB per thread if the
byte limit is raised to 4 MiB.

## Platform constraints

Release(stamp) builds only; Windows/FLS and pthread paths drain the ring
through the same `FlushToGlobalHeap`.

## Benchmarks and observed effects (review host: 2 vCPU, GCC 14.2 -O3)

Tests (Release build with the experiment, 26/26 CTest entries incl. the
regular suite; 9 `QuarantineTest` cases): `FreedBlockIsNotReusedWhileItWaits`,
`OldestEntryRejoinsItsBinWhenTheRingIsFull` (the evicted block is the next
hand-out and still carries its 0xDD poison), `SecondFreeOfAWaitingBlockIsRejected`
(the second free is not accounted), `WriteDuringTheWaitIsReportedWhenTheBlockLeaves`
(exactly one report), `SlotLimitBoundsTheWaitingEntries` (7 entries at a
limit of 7), `ByteLimitBoundsTheWaitingBytes` (<= 42 entries of a 48-byte
usable class under 2048 B), `DisabledQuarantineLinksTheBlockAtOnce`,
`PurgeOfThisThreadDrainsTheQuarantine`, `ThreadExitAccountsEveryQuarantinedFree`
(100 waiting entries at exit, live bytes back to the baseline after join).

`bench_experiments` `quarantine_cost` (one thread, 64-byte requests, 300,000
alloc/free pairs, quick scale, medians of 7 repetitions): **38.1 ns/op
against 20.2 ns/op in the default build (x1.89)**; a short-lived thread's
lifecycle (its frees fill the ring) costs x1.20 - the poison fill of 48
bytes per free plus the ring bookkeeping; `quarantine_slots` = 256 at the end.
In the `boundary_sweep` rows the cost follows the class size (17 -> 27-32
ns/op for 16-byte requests, where the fill is small, and about 2.5 us/op
for an 8 KiB request, whose 8 KiB fill dominates); this is a diagnostic-build
cost by design. The whole table is `benchmarks/results/experiments_report.md`.

## Decision

Rejected for the default path (perf-focused arena; the state stamp already
rejects double frees exactly); adopted as the diagnostic configuration
`FASTALLOC_QUARANTINE` with explicit memory and latency bounds.

## Conditions for revisiting

- A hardened deployment that accepts a diagnostic build's free cost: the
  quarantine plus the kept-header pages and the debug registry form the
  hardening story; measure the application's own free-heavy paths first.
- A per-class ring (hardened_malloc) if the single-ring eviction order is
  ever observed to delay a hot class behind cold classes.

## Rollback

Build without `FASTALLOC_QUARANTINE` (default): compiled out; or set
`FASTALLOC_QUARANTINE_SLOTS=0` at run time to disable the wait.
