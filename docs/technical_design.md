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

Standard allocators protect their arenas with global mutexes. FastAlloc reduces synchronization via thread-local caching and targeted lock-free structures: the per-class pending-return queues are lock-free MPSC (Treiber-stack handoff, release/acquire CAS), the TLS fast path is wait-free, while arena slab lists use short-held adaptive locks (`FastLock`: one compare-exchange when uncontended, a brief spin when the holder is running, and a futex wait on Linux when it is not). (Accuracy note: only the pending queues and TLS path are lock-free; the arena lists are lock-protected.)

`FastLock` exists because a pure spin-then-`sched_yield` loop degrades
catastrophically when the OS deschedules a lock holder on an oversubscribed
machine: every other thread burns whole scheduling quanta retrying. The
futex fallback sleeps the waiters through exactly that window. A refill's
cross-arena steal additionally consults a per-class hint word (bit i set
while arena i's pending queue may hold stock), so a miss touches the few
arenas that actually hold blocks instead of trying up to 15 locks.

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

### Out-of-Lock OS Allocation, Deferred Span Release
Critical OS-memory calls inside the arena layer are bounded: page-span inserts/removes go through the in-memory page cache, so `mmap`/`munmap`/`VirtualAlloc`/`VirtualFree` are reached only on a cache miss or overflow (slow paths). Note: slab-span allocation and empty-slab release DO occur while holding a per-class arena lock (`AllocateBatch`/`ProcessBatchLocked` call `AllocateNewSlab`/`PageHeapFree` under `class_locks_`), so a slow OS call can stall that one (class, arena) stripe; other classes/arenas remain available, and the page cache absorbs most release traffic. FastAlloc returns empty slabs aggressively; the measured footprint after purge is often smaller than `malloc`.

Pooled span releases are additionally deferred and range-merged (Linux span
pool): because the pool carves spans bump-style, spans freed in roughly
allocation order are adjacent, so each chunk keeps one pending decommit
range that a freed span extends. A bulk free therefore issues one
`madvise(MADV_DONTNEED)` per contiguous run instead of one per span (the
1M-object overhead workload's free phase previously issued ~9,500). The
pending bytes are bounded (64 MB) and `fast_alloc_purge()` flushes every
range in the same call. Chunks serving slab spans (>= 64 KB, densely
touched: every block writes a header) keep transparent huge pages; chunks
serving large-object spans (< 64 KB, sparsely touched) are
MADV_NOHUGEPAGE, so an 8-byte touch of an 8 KB span does not fault a
resident 2 MB huge page (measured +86 MB RSS on the overhead workload
when all chunks were THP-enabled).

### Adaptive Locks (spin -> futex)
Global stripe locks (`FastLock`) take the fast path with a single
compare-exchange, spin briefly (the critical sections are tens of
nanoseconds when the holder is running), and then wait on a futex (Linux),
so a descheduled holder no longer burns the other threads' quanta. On
platforms without futex support the previous spin-then-yield behaviour is
kept.

### Per-Stripe Lock-Free Handoff
Dying threads and heavily contended thread queues return memory via 16 isolated, per-stripe lock-free MPSC `pending_returns_` queues, eliminating O(N^2) overhead.

### Warm Thread-Cache Recycling
A retiring thread's cache is parked in a 32-slot pool and re-used by a
later thread. A parked cache admitted to the pool KEEPS a bounded stock of
free blocks (<= 64 per class, <= 256 KB per cache): the next owner starts
with warm bins and typically never refills - the dominant per-thread cost
of short-lived thread churn (~53 class refills per spawned thread, each a
lock plus a batch walk). A cache that gets no pool slot fully flushes
first, because munmap'ing storage that still references free blocks would
strand them: their slabs could never empty again. The size-aware initial
refill (16 blocks for small classes, 4 for >= 1 KB, 2 for >= 4 KB) keeps a
first-touch of a large class from yanking 32-64 KB through the refill for
one or two uses.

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
