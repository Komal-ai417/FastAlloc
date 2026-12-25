# FastAlloc — Public API Reference (v2.0.0)

## Allocation

```cpp
namespace FastAlloc {

void* fast_malloc(std::size_t size);
void  fast_free(void* ptr);
void  fast_free_sized(void* ptr, std::size_t size);
void* fast_calloc(std::size_t num, std::size_t size);
void* fast_realloc(void* ptr, std::size_t new_size);
void* fast_aligned_alloc(std::size_t alignment, std::size_t size);

}
```

### `fast_malloc(size)`
Allocates `size` bytes, 16-byte aligned, from the calling thread's cache.
Returns `nullptr` (with `errno = ENOMEM`) on overflow or memory exhaustion. **`fast_malloc(0)`
returns a unique non-null pointer** (glibc-compatible policy) — free it with
`fast_free`.

### `fast_free(ptr)`
Returns a block to the allocator. `fast_free(nullptr)` is a no-op. Passing
a pointer that FastAlloc did not allocate, or freeing a pointer twice, is
undefined behaviour by contract. The allocator nevertheless checks what it
can: `FASTALLOC_DEBUG` builds detect it through the allocation registry and
**abort with a diagnostic**; release builds recognise a pointer outside the
allocator's address range, a large block that was already returned, a small
block that is already on a free list, and a block the slab it names does not
own, and drop it without touching a free list (a `[fastalloc-invariant]`
line is printed). A small block counts as live because its header carries
this process's live stamp, a value that differs between runs and cannot be
written from knowledge of the source. What release builds do not detect is a
stamp copied from a live block, or a whole header forged inside live
allocator memory.

### `fast_free_sized(ptr, size)`
Same as `fast_free` but uses the caller's size hint to skip header parsing
on the hot path. The `size` must be the value originally requested (the
sized `operator delete` receives this automatically). A wrong hint is
routed safely to the general path.

### `fast_calloc(num, size)`
Zero-initialized allocation. Returns `nullptr` when `num * size` would
overflow. Zero-size operands yield a unique non-null pointer.

### `fast_realloc(ptr, new_size)`
- `ptr == nullptr` → behaves as `fast_malloc`.
- `new_size == 0` → frees `ptr`, returns `nullptr` (C11 semantics).
- Growth within page slack or the same size class keeps the pointer.
- Large growth first attempts `mremap` (Linux) in place before copying; in a
  build under ThreadSanitizer the span is moved to a fresh mapping instead,
  which keeps the contents without copying (see `docs/qa_report.md` §3).
- Large shrink of ≥ 1 page releases tail pages **in place** (same pointer).
- Data is always preserved up to `min(old, new)` bytes.
- If `ptr` is not a live FastAlloc block (never allocated, or already
  returned), nothing is freed, `nullptr` is returned and `errno` is `EINVAL`.
- On allocation failure the original block stays valid, `nullptr` is returned
  and `errno` is `ENOMEM`.

### `fast_aligned_alloc(alignment, size)`
`alignment` must be a power of two in `[16, 4096]` (values below 16 are
promoted to the natural alignment). Over-aligned blocks are freed with
`fast_free` and `fast_realloc` preserves the alignment. Invalid alignments
return `nullptr` with `errno = EINVAL`; a size that cannot be represented
returns `nullptr` with `errno = ENOMEM`.

## Diagnostics

```cpp
struct FastAllocStats { /* see include/fast_alloc.h */ };

FastAllocStats fast_alloc_stats();
void fast_alloc_dump_leaks();
void fast_alloc_purge();
void fast_alloc_purge_thread_cache();
void fast_alloc_audit_pointers(const void* lo, const void* hi); // forensics
void fast_alloc_log_set_level(int level);   // 0=off .. 5=trace
```

### `fast_alloc_stats()`
Snapshot of allocator counters: allocation counts by kind, live/peak blocks
and bytes, OS page allocations, page-cache bytes/hits/evictions, TLS-cache
misses, pending-queue pushes, thread-cache lifecycle counts. Live counters
are **exact** in `FASTALLOC_DEBUG` builds (registry-backed) and approximate
(±256 ops, TLS-batched) otherwise.

### `fast_alloc_dump_leaks()`
Prints every still-live allocation (pointer, size, sequence, thread id) to
stderr. Exact in debug builds; prints a notice otherwise.

### `fast_alloc_purge()` / `fast_alloc_purge_thread_cache()`
Release cached memory back to the OS: the thread-level call flushes the
calling thread's block and large caches to the global heap; the global call
unmaps every cached page span. Useful before RSS measurements.

### `fast_alloc_log_set_level(level)`
Runtime log level. Requires `FASTALLOC_LOGGING` (implied by
`FASTALLOC_DEBUG`); otherwise a silent no-op. The initial level can also be
set with the `FASTALLOC_LOG_LEVEL` environment variable: a fully-parsed
decimal integer, clamped into 0–5 (a value beyond the range, including one
no integer can hold, clamps to the nearest bound; any other text is the
build default).

## Build Options (CMake)

| Option | Effect |
| :--- | :--- |
| `FASTALLOC_BUILD_TESTS` | Google Test suite (default ON) |
| `FASTALLOC_BUILD_BENCHMARKS` | Google Benchmark + memory harness + bench_suite (default ON) |
| `FASTALLOC_BUILD_FUZZ` | Standalone entropy-driven fuzz harness (default OFF; Linux/macOS only) |
| `FASTALLOC_DEBUG` | Canaries, red zones, poisoning, registry, leak dump (default OFF) |
| `FASTALLOC_SANITIZE` | `address`, `thread`, `leak`, `undefined`, or comma lists |
| `FASTALLOC_OVERRIDE_NEW` | Global `operator new/delete` overrides (default OFF) |
| `FASTALLOC_EXPERIMENT_R01` | Architecture experiment R01: batched cross-thread returns under a per-queue byte budget (ADR-001; default OFF, compiled out) |
| `FASTALLOC_EXPERIMENT_R02` | Architecture experiment R02: bounded transfer cache for hot classes + adaptive refill targets (ADR-006; default OFF) |
| `FASTALLOC_EXPERIMENT_R05` | Architecture experiment R05: time-based span-cache decay behind an injectable clock (ADR-003; default OFF) |
| `FASTALLOC_EXPERIMENT_R10` | Architecture experiment R10: coalesced pooled-span release + dry-run decommit hook (ADR-004; default OFF) |
| `FASTALLOC_QUARANTINE` | Diagnostic build R12: bounded per-thread quarantine of freed small blocks (ADR-002; default OFF; inactive together with `FASTALLOC_DEBUG`) |

Every experiment option is compiled out entirely when off, so the default
library is the reviewed design unchanged. Each one keeps the default policy
selectable at run time through the environment variables below; see README
"Architecture experiments" for the build, test and benchmark commands and
`docs/adr/` for the decision records (question, alternatives, correctness
argument, memory bound, measurements, adoption decision, rollback).

## Environment Variables

| Variable | Meaning | Default |
| :--- | :--- | :--- |
| `FASTALLOC_LOG_LEVEL` | Initial log level 0–5. Parsed once, with `strtol`: a fully-parsed decimal integer, clamped into [0, 5] (a value beyond the range, including a saturating one no integer can hold, clamps to the nearest bound); empty text, no digits and trailing garbage fall back to the default | 0 (release) / 2 (debug) |
| `FASTALLOC_PAGE_CACHE_MB` | Global page-cache retention cap in MB. Parsed once, with `strtoull`: a decimal integer with optional leading blanks and sign, in (0, 2^20] MB (at most 4095 MB where `size_t` is 32 bits wide); `0`, negative values, trailing garbage and values out of range all fall back to the default (0 does NOT disable the cache) | 64 |
| `FASTALLOC_R01_BATCH` | R01 builds only: most blocks in one pending-queue publication (one CAS). Parsed once with `strtoull`, in [1, 64]; anything else keeps the default | 32 |
| `FASTALLOC_R01_PENDING_KB` | R01 builds only: byte budget of one (arena, class) pending queue; a publication past it is drained by the publishing thread. Parsed once, in [1, 65536]; anything else keeps the default | 64 |
| `FASTALLOC_R05_DECAY_MS` | R05 builds only: decay interval of the span cache in ms. Parsed once, in [1, 3600000]; anything else keeps the default (an explicit purge always releases everything) | 10000 |
| `FASTALLOC_R10_MERGE` | R10 builds only: `1` joins adjacent pooled spans of one chunk into one OS call on release, `0` releases span by span. Parsed once, `0` or `1`; anything else keeps the default | 1 |
| `FASTALLOC_QUARANTINE_SLOTS` | Quarantine builds only: most freed small blocks waiting in one thread's FIFO, in [0, 256] (`0` disables the wait: blocks link at once). Parsed once; anything else keeps the default | 256 |
| `FASTALLOC_QUARANTINE_KB` | Quarantine builds only: byte budget of one thread's FIFO, in [1, 4096]; the oldest entry makes room for a new one. Parsed once; anything else keeps the default | 64 |

## Error Handling Summary

| Situation | Result |
| :--- | :--- |
| OOM / mmap failure | `nullptr` with `errno = ENOMEM` from `fast_malloc`/`calloc`/`realloc`; allocator remains usable |
| `fast_realloc` of a pointer that is not a live block | `nullptr` with `errno = EINVAL`; nothing is freed |
| `num * size` overflow in `calloc` | `nullptr` |
| Invalid alignment request | `nullptr` with `errno = EINVAL` |
| Double free / invalid free / overflow / underflow / UAF write | debug builds abort with a diagnostic; release builds drop a pointer they recognise as not live (see `fast_free`) and are otherwise undefined |
| TLS key creation failure at startup | loud `abort()` with message (never silent corruption) |
