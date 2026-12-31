# Deep-Dive Technical Design Document (TDD)
**Project:** FastAlloc

This document outlines the internal architectural decisions, concurrency safety measures, and data layouts that power FastAlloc's capabilities and thread-safe speed guarantees.

---

## 1. Memory Layout & Cache Line Alignment

FastAlloc uses a Slab-based memory layout, leveraging low-level OS utilities (`VirtualAlloc` on Windows, `mmap` on Linux) mapped to heavily-optimized caching structures.

### Adaptive Slab Sizing
OS-level memory mappings scale dynamically based on allocation size. This balances throughput with memory efficiency, saving 50-88% virtual memory versus fixed-density slabs. Actual geometry (verified against `GlobalHeap::AllocateNewSlab`, `sizeof(Slab) == 72` release / `80` debug, 80-byte aligned first block):

- **Blocks up to 1016 B user (class < 64):** 64 KB slab span (1022 blocks at 64 B; 4091 at 16 B)
- **1024–2047 B blocks (classes 64–127):** 128 KB slab span, 127 blocks
- **2048–4095 B blocks (classes 128–255):** 256 KB slab span, 127 blocks
- **4096–8192 B blocks (classes 256–511):** 256 KB slab span, 31 blocks

### Intrusive Free List & Metadata Offset
When a block is free, it acts as a node in an intrusive doubly-linked list. FastAlloc enforces a strict `16-byte` User Offset (`USER_OFFSET = 16`). When a user requests memory, FastAlloc returns a pointer that is exactly 16 bytes forward from the start of the `FreeBlock`. 

By padding the metadata to exactly 16 bytes and allocating slabs at page boundaries, FastAlloc guarantees that every user pointer returned is safe for vectorized operations (SIMD alignment).

### FreeBlock Header Optimization (Cache-Miss Avoidance)
To eliminate pointer chasing on deallocation, the `FreeBlock` structure is defined as:
```cpp
struct FreeBlock {
    Slab* slab;                  // Pointer to the parent Slab (8 bytes)
    uint32_t class_index;        // Pre-computed size class index (4 bytes)
    uint32_t padding;            // Struct alignment padding (4 bytes)
    FreeBlock* next;             // Next free block (only valid when free)
};
```
By storing the `class_index` directly in the block's header padding during Slab creation, `fast_free(ptr)` immediately knows which size bucket to return the block to *without* looking up the parent `Slab` header. This completely avoids L1 data cache misses during deallocation bursts.

---

## 2. Concurrency Strategy

Standard allocators protect their arenas with global mutexes. FastAlloc reduces synchronization via thread-local caching and targeted lock-free structures: the per-class pending-return queues are lock-free MPSC (Treiber-stack handoff, release/acquire CAS), the TLS fast path is wait-free, while arena slab lists use short-held spinlocks with exponential backoff. (Accuracy note: only the pending queues and TLS path are lock-free; the arena lists are spinlock-protected.)

### Wait-Free Fast Path & Native TLS (`FAST_THREAD_LOCAL`)
By utilizing native Thread-Local Storage segment registers (`__declspec(thread)` on Windows/MSVC, `__thread` on GCC/Clang), thread-specific block caches bypass thread-local emulation wrappers (`__emutls_get_address`) and mutex locks completely.

```cpp
#if defined(_MSC_VER)
#define FAST_THREAD_LOCAL __declspec(thread)
#elif defined(__GNUC__) || defined(__clang__)
#define FAST_THREAD_LOCAL __thread
#else
#define FAST_THREAD_LOCAL thread_local
#endif
```

This guarantees 1-cycle pointer offsets for thread-local heaps.

### Cache Line Interleaving (`CacheBin` Layout)
To maximize L1 Cache hit-rates, individual bin pointers and bin counts are interleaved into a contiguous array of 16-byte `CacheBin` structures:
```cpp
struct CacheBin {
    FreeBlock* head{nullptr};
    uint32_t count{0};
    uint32_t padding{0};
};
std::array<CacheBin, NUM_SIZE_CLASSES> bins_{};
```
Interleaving the head pointer and active count ensures both values are fetched from memory in a single 64-byte L1 cache line transfer, halving cache-miss overheads during stack push/pop operations.

### Out-of-Lock OS Allocation & Aggressive Unmapping
Critical OS-memory calls inside the arena layer are bounded: page-span inserts/removes go through the in-memory page cache, so `mmap`/`munmap`/`VirtualAlloc`/`VirtualFree` are reached only on a cache miss or overflow (slow paths). Note: slab-span allocation and empty-slab release DO occur while holding a per-class arena spinlock (`AllocateBatch`/`ProcessBatchLocked` call `AllocateNewSlab`/`PageHeapFree` under `class_locks_`), so a slow OS call can stall that one (class, arena) stripe; other classes/arenas remain available, and the page cache absorbs most release traffic. FastAlloc returns empty slabs aggressively; the measured footprint after purge is often smaller than `malloc`.

### Exponential Spinlock Backoff
Global stripe locks implement exponential backoff with `std::this_thread::yield()`, drastically reducing cache-line bouncing and improving stability under extreme multi-core contention.

### Per-Stripe Lock-Free Handoff
Dying threads and heavily contended thread queues return memory via 16 isolated, per-stripe lock-free MPSC `pending_returns_` queues, eliminating O(N^2) overhead.

---

## 3. Link-Time Optimization (LTO)

Function call boundaries are a notable bottleneck for lightweight memory allocation routines. How whole-program optimization is switched on differs by compiler, and none of it applies to a build with `FASTALLOC_SANITIZE` set.

**MSVC.** A Release build compiles every target with `/GL` and links it with `/LTCG`, through the compiler-specific options at the top of `CMakeLists.txt`.

**GCC and Clang.** `CMakeLists.txt` asks CMake whether interprocedural optimization is available and, when it is, sets it on the library and on the five benchmark binaries:

```cmake
include(CheckIPOSupported)
check_ipo_supported(RESULT lto_supported)
if(lto_supported AND NOT FASTALLOC_SANITIZE)
    set_property(TARGET fast_alloc PROPERTY INTERPROCEDURAL_OPTIMIZATION TRUE)
endif()
```

This lets the compiler optimize across the library's own translation units. The test binaries are left out of it, so that the instrumented paths stay easy to debug.

Whether `lto_supported` is true depends on what else the configure enables. The project asks for C++ only (`project(FastAlloc ... LANGUAGES CXX)`), and googletest's own `project()` commands enable C as well, inside its directory. `check_ipo_supported` examines every enabled language in the top-level directory, finds no record of the C compiler there, and answers no. The consequence:

- With `FASTALLOC_BUILD_TESTS=ON` (the default, and what the build and sanitizer jobs of the workflow use) no target is built with LTO.
- With the tests switched off (how the benchmark jobs configure) the library and the benchmark binaries are.
- A configure that enables C at the top level as well (`project(... LANGUAGES C CXX)`) gets LTO in every build without a sanitizer, on the library and the benchmark binaries only.

Every executable built in a configure where the library has LTO has to carry the property as well: a library built this way holds intermediate code, and a link without the LTO flag cannot always read it. Clang rejects it (`libfast_alloc.a: error adding symbols: file format not recognized`). GCC accepts it where the system linker loads the compiler's LTO plugin by itself. That is why the test executables of a configure with both the tests and C at the top level still link with GCC and do not with Clang.

The flags a build really carries are in `CMakeFiles/fast_alloc.dir/flags.make` of the build directory: `-flto=auto` with GCC 14, `-flto=thin` with Clang 19.


---

## 4. Debug & Safety Instrumentation (v2.0.0)

All of the following is gated behind `FASTALLOC_DEBUG` and costs nothing in
release builds.

### Defense-in-depth on every block
- **Front canary** — the `_padding` dword of `FreeBlock` holds
  `0xC8C8C8C8`, written at allocation and validated at free; catches buffer
  underflows into the header.
- **Rear red zone** — every byte from `user + requested_size` to the end of
  the block is filled with `0xBB` at allocation and fully re-validated at
  free; catches overflows of any size, including a single byte. A
  `RED_ZONE_RESERVE` of 8 tail bytes (debug-only) guarantees the zone is
  never empty even for requests that exactly fill their size class.
- **Slab magic & large-header magic** — provenance checks that make
  freeing a foreign or already-corrupted pointer fail loudly instead of
  corrupting the arena.
- **Free poisoning & fresh fill** — freed blocks are filled with `0xDD`
  (head+tail samples for large blocks); never-touched blocks carry `0xCD`.
  On reuse, a changed pattern is reported as a use-after-free write.
- **Allocation registry** — sharded, mutex-guarded open-addressing hash
  table (tombstone deletion keeps probe chains intact) mapping every live
  pointer to {size, usable, class, thread, sequence}. It is the source of
  truth for double-free, invalid-free and leak reporting.

### Violations
Violations (double free, invalid free, canary damage, poison damage, magic
damage) call a replaceable handler; the default prints the violation,
pointer, size, call site, registry record and a backtrace (glibc), then
aborts. Tests install their own handler or run faults in forked children
(Google Test death tests).

### Release builds: the live/free state stamp
Without the registry, a release build decides whether a small block may be
freed by a stamp in its header. A handed-out block carries the live stamp; a
block on any free list (thread cache, pending queue, slab free list, or not
yet carved) carries the free stamp; a free requires the live stamp and writes
the free stamp. A second free of the same block therefore fails that check
wherever the block sits on its list. Both stamps are mixed with a value that
is made once per process and does not appear in the source, so a write that
guesses the stamp revives nothing. A stamp copied out of a live block of the
same process still passes, as does a complete forged header. Each thread
cache resolves the two stamps when it is created, and the hot paths compare
against that copy.

### Statistics without hot-path atomics
Per-op counters are accumulated in the thread-local cache as plain
increments and flushed to global relaxed atomics every 256 operations (and
at `fast_alloc_stats()` / thread exit). This kept the single-thread fast
path ~2-10x faster than glibc on the reference machine where naive per-op
global atomics had cost ~30 ns per operation.

## 5. Memory Retention Policy (v2.0.0)

The page-span cache is bounded:

- per-bin cap: 2 MB worth of spans (floor 2, ceiling 64 entries)
- global cap: 64 MB (override with `FASTALLOC_PAGE_CACHE_MB`)
- `fast_alloc_purge()` drops everything on demand

Large-block realloc shrinks in place (`mremap` on Linux, `MEM_DECOMMIT`
on Windows) and grows in place when adjacent VA allows (`MREMAP_MAYMOVE`),
instead of always copy+remap.

Builds under ThreadSanitizer take another route for growth: the span is
moved to a fresh mapping with `mmap`, `mremap(MREMAP_DONTUNMAP)` and `munmap`
and then extended in place, and the tail of a shrunk block is released with
`munmap`. ThreadSanitizer observes `mmap` and `munmap`, but not `mremap`, so
pages that change hands through `mremap` alone would be reported as a data
race between two owners that never held them at the same time (see
`qa_report.md` §3).

## 6. Cross-Platform & Correctness Hardening (v2.0.0)

- `_WIN32_WINNT >= 0x0600` is pinned before any `windows.h` include (FLS APIs).
- Large-allocation rounding uses the **runtime** page size
  (`OSMemory::GetPageSize()`), not a compile-time constant, so sizes are right
  on 64 KB-page systems.
- `pthread_key_create` / `FlsAlloc` results are checked; failure aborts loudly
  instead of silently aliasing another library's TLS key 0.
- The `GlobalHeap` singleton is intentionally leaked; an `atexit` flag makes
  thread-cache destructors skip the global heap during process shutdown,
  removing both destruction-order UB and the Windows
  killed-thread-holding-a-lock deadlock.
- ARM/AArch64 spin loops emit `yield`.
- A pointer handed to `fast_free`/`fast_realloc` is judged by the allocator's
  own address range before anything is read through it; large blocks carry a
  live marker in every build; a block is returned only to the slab that owns
  it, and a slab's free-list head is checked before it is read through.
- `FASTALLOC_PAGE_CACHE_MB` is parsed once, in `src/page_cache_limit.h`, into a
  byte count whose product cannot wrap in a 32-bit `size_t`; every value that
  is not a positive integer within the range yields the default.

## 7. Architecture Experiments (opt-in, v2.0.x)

Section 9 of the audit brief asked for the allocator's open design questions
to be settled by prototype rather than by argument. Each prototype is a CMake
option (`src/experiments.h`, `docs/adr/ADR-001..007`) and is compiled out
entirely when off; the default library is unchanged, and every experiment
keeps the default policy selectable at run time.

- **R01 - batched cross-thread returns (ADR-001).** `GlobalHeap::PublishPending`
  cuts a single-class, single-arena list into batches of at most
  `FASTALLOC_R01_BATCH` blocks and publishes each with one CAS ("one message
  per batch"). Every (arena, class) queue carries a byte budget
  (`FASTALLOC_R01_PENDING_KB`); a publisher that pushes the queue past it
  drains the queue under a try-lock, so remote memory never strands past one
  budget. The accounting is exact at quiescence: bytes are added before the
  CAS that links a batch (a drainer that exchanges the head before the link
  cannot take it) and subtracted by the drainer for exactly the blocks it
  took. Extra memory: one `uint64` per (arena, class) = 64 KB.
- **R02 - bounded transfer cache (ADR-006).** For the 16 hot classes
  (block sizes 16-256 B) each arena holds a 128-slot array of free blocks,
  guarded by the class lock. The TLS overflow flush parks up to the free room
  with no slab work; a refill takes from the transfer cache (this arena first,
  then a foreign arena under the try-lock of the cross-arena steal) before
  any slab walk. A refill served entirely by the transfer cache halves the
  next refill target (the arena had idle capacity); any other outcome keeps
  the doubling ramp. `PurgePageCache` drains the transfer caches so their
  slabs can empty. Bound: 16 x 16 x 128 pointers = 256 KB; at most 8 MiB of
  blocks parked process-wide.
- **R05 - time-based span decay (ADR-003).** The page bins are LIFO, so their
  tails are the spans parked longest ago. A sweep releases the oldest
  `floor(cached * elapsed / interval)` spans of every bin and all of them
  once a full interval has elapsed (`FASTALLOC_R05_DECAY_MS`). Sweeps run on
  page-cache traffic once a quarter interval has passed (one sweeper at a
  time) and on the explicit hook, which ignores the cadence. The clock is the
  steady clock or a manual reading a test installed; a clock that went
  backwards rolls the last-sweep reading back and releases nothing. The
  retention caps of the default design still apply; an explicit purge still
  releases everything.
- **R10 - coalesced release (ADR-004).** On release (purge or decay sweep)
  the spans of one bin are sorted by address and adjacent spans of one pool
  chunk (`OSMemory::SamePoolChunk`) are released as one run with a single
  `madvise(MADV_DONTNEED)`. Direct mappings keep the per-span path because
  each keeps its header page; Windows keeps the per-span path (reservation
  boundaries). The dry-run hook walks and counts identically but performs no
  OS call (the spans leave the cache either way, as libpas' dry run consumes
  its log). `FASTALLOC_R10_MERGE=0` restores one call per span.
- **R12 - bounded quarantine (ADR-002, diagnostic).** In a Release build with
  `FASTALLOC_QUARANTINE`, `TLSCache::DeallocateBlock` stamps the block FREE
  (so a second free is rejected at once), poisons it and parks it in a
  per-thread FIFO bounded by `FASTALLOC_QUARANTINE_SLOTS` entries and
  `FASTALLOC_QUARANTINE_KB` bytes; the oldest entry leaves when a newer free
  needs room, its poison is verified (a write through a dangling pointer
  during the wait is reported) and it is linked into its bin. Thread exit and
  `fast_alloc_purge_thread_cache()` drain the ring first. Tests that pin
  recycling routing call `DrainQuarantineForTest()` first. Extra memory: 4 KB
  of ring per thread plus the delayed blocks (<= 256 x 8 KB).
- **R04** is exercised by `ConcurrencyTest.*RetiredCache*` (31/32/33 retired
  caches around the 32-slot pool limit, with the pool event counters armed by
  a test hook): every retiring cache is parked or released exactly once, the
  pool never exceeds 32, and a recycled cache serves its new owner from
  clean state. **R09** is the `boundary_sweep` scenario of
  `bench_experiments` (requests around class, page, 2-MiB span and 4-MiB
  chunk boundaries: cost, class rounding waste, pool backing, span
  allocations, RSS delta).
