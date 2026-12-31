#pragma once
#include <cstddef>
#include <new>

// ============================================================================
// FastAlloc public API
// ============================================================================
// Zero-size semantics:
//   fast_malloc(0)      -> returns a unique non-null pointer (1 byte usable),
//                          matching standard allocator behaviour. Free it with
//                          fast_free.
//   fast_calloc(0, n)   -> unique non-null pointer, same as malloc(0).
//   fast_calloc(n, 0)   -> unique non-null pointer, same as malloc(0).
//   fast_realloc(p, 0)  -> frees p and returns nullptr (C11 semantics).
//   fast_free(nullptr)  -> no-op.
//
// OOM behaviour:
//   fast_malloc / fast_calloc / fast_realloc return nullptr on memory
//   exhaustion and set errno to ENOMEM, as POSIX asks of malloc. A request
//   that cannot be represented (a size whose rounding overflows, or a
//   num*size product that overflows) is refused the same way. Previously
//   allocated memory stays valid. The allocator remains usable afterwards
//   (verified by the OOM injection unit tests).
//
//   A successful call leaves errno alone. fast_realloc additionally reports
//   EINVAL, leaving the block untouched, when ptr is not a live block this
//   allocator issued; fast_aligned_alloc reports EINVAL for an alignment
//   that is not a power of two or exceeds its supported maximum.
//
// Alignment:
//   Every pointer FastAlloc returns is aligned to at least 16 bytes.
//   fast_aligned_alloc() provides alignments up to 4096 bytes.
//
// Pointers that are not live blocks of this allocator (a double free, an
// interior or misaligned address, memory from another allocator, a stack or
// static object):
//   Outside FASTALLOC_DEBUG such a pointer is dropped at free time and at
//   realloc time: nothing is freed or moved, the allocator's state is left
//   intact, and one line per kind of rejection is printed to stderr with the
//   tag [fastalloc-invariant]. A block that is dropped this way is leaked.
//   Under FASTALLOC_DEBUG the same inputs are reported as violations and
//   abort the process. The checks recognise the program's own mistakes. The
//   live/free state stamp is private to the process, so a write that guesses
//   it revives nothing; a writer who can also read the heap copies a stamp
//   or forges a header, and that is not reliably told apart from a valid
//   one (see docs/api_reference.md).
// ============================================================================

namespace FastAlloc {

/** @brief Allocates size bytes of memory from a thread-local cache. */
void* fast_malloc(std::size_t size);

/**
 * @brief Deallocates a block obtained from fast_malloc, fast_calloc,
 *        fast_realloc or fast_aligned_alloc.
 */
void fast_free(void* ptr);

/**
 * @brief Deallocates a block, giving the size it was allocated with.
 *
 * 'size' is checked against the block: a hint that does not match the block
 * is ignored and the block is freed by its header, so a wrong hint never
 * changes which block is freed or how.
 */
void fast_free_sized(void* ptr, std::size_t size);

/** @brief Allocates and zero-initializes memory. */
void* fast_calloc(std::size_t num, std::size_t size);

/**
 * @brief Reallocates memory to a new size, copying existing contents if necessary.
 *
 * Returns nullptr (errno EINVAL) for a pointer that is not a live block of
 * this allocator, leaving it alone; nullptr (ENOMEM) when the memory cannot
 * be obtained, leaving the block untouched.
 *
 * Growth policy (release builds): a growth that cannot happen in place
 * allocates the new block with room for 2x the new request (capped at the
 * 8 KB small-block ceiling), so the next geometric growth (1.5x-2x per
 * step, the pattern of std::vector/std::string and repeated up-sizing)
 * finds room in place instead of copying again. A resize that still fits
 * within that room keeps its pointer and never copies; a block is moved to
 * a smaller class only when the request falls below half its block size.
 * The extra room is bounded internal fragmentation on blocks that GREW
 * through realloc; plain fast_malloc never over-allocates.
 */
void* fast_realloc(void* ptr, std::size_t new_size);

/**
 * @brief Allocates memory aligned to 'alignment' bytes.
 * @param alignment Power of two, 16 <= alignment <= 4096. Smaller values are
 *                  promoted to the natural 16-byte alignment.
 * @param size      Bytes to allocate.
 * @return Aligned pointer, or nullptr: errno is EINVAL for an alignment that
 *         is not a power of two or exceeds 4096, ENOMEM when the memory
 *         cannot be obtained or the size cannot be represented.
 *
 * Aligned blocks are freed with fast_free() like any other block.
 * fast_realloc() on an aligned block preserves the requested alignment.
 */
void* fast_aligned_alloc(std::size_t alignment, std::size_t size);

// ============================================================================
// Diagnostics (zero cost in release builds unless otherwise noted)
// ============================================================================
struct FastAllocStats {
    // Lifetime counters (always maintained).
    std::size_t small_allocs;
    std::size_t small_frees;
    std::size_t large_allocs;
    std::size_t large_frees;
    std::size_t reallocs;

    // Live memory. Exact under FASTALLOC_DEBUG (registry-backed);
    // approximate otherwise (relaxed atomics).
    std::size_t current_live_blocks;
    std::size_t current_live_bytes;
    std::size_t peak_live_blocks;
    std::size_t peak_live_bytes;

    // OS interaction.
    std::size_t os_alloc_calls;
    std::size_t os_free_calls;
    std::size_t os_bytes_live;
    std::size_t page_cache_hits;
    std::size_t page_cache_bytes; // bytes currently parked in the page cache
    std::size_t page_cache_evictions;

    // Concurrency instrumentation.
    std::size_t tls_cache_misses;
    std::size_t pending_queue_pushes;
    std::size_t thread_caches_created;
    std::size_t thread_caches_destroyed;
};

/**
 * @brief Returns a snapshot of allocator statistics.
 *
 * The calling thread's pending counters are flushed first. Counters of other
 * threads are included as of their last flush, so a value can lag by up to
 * a few hundred operations of each of those threads. See docs/api_reference.md
 * for which fields are exact outside FASTALLOC_DEBUG.
 */
FastAllocStats fast_alloc_stats();

/**
 * @brief Prints every live allocation (leak report) to stderr.
 * Exact only when FASTALLOC_DEBUG; prints a notice otherwise.
 */
void fast_alloc_dump_leaks();

/**
 * @brief Returns the memory of the global page cache to the operating system.
 *
 * Blocks parked in the pending queues go back to their slabs first, so that
 * slabs emptied this way are released too. Blocks and large spans still held
 * in thread caches are not touched, and neither are slabs with live blocks;
 * fast_alloc_purge_thread_cache() flushes the calling thread's caches.
 *
 * Pooled span releases (Linux span pool) are deferred and range-merged - a
 * freed span's pages are dropped with one madvise per contiguous run, not
 * one per span. fast_alloc_purge() flushes every deferred range in the same
 * call, so a purge returns all of it. Retired thread caches parked in the
 * recycling pool (up to 32) may keep a bounded stock of free blocks (up to
 * 256 KB each) for the next thread that recycles the cache; purge does not
 * touch those, like the caches of live threads.
 */
void fast_alloc_purge();

/**
 * @brief Flushes the calling thread's block and large caches to the global heap.
 *
 * Large spans go to the global page cache. A block bin of up to 64 blocks is
 * parked on its arena's pending queue and returns to its slabs when the class
 * is next refilled or fast_alloc_purge() runs; a bigger bin returns to its
 * slabs at once. A slab is released, into the page cache, when it is empty.
 */
void fast_alloc_purge_thread_cache();

/**
 * @brief Diagnostic pointer scan: inspects allocator head arrays for any
 *        internal pointers that fall inside [lo, hi), reporting their locations.
 *
 * Scans the calling thread's TLS bin heads, the thread-cache pool,
 * arena slab lists, pending queues, and page-bin heads.
 * Read-only scan of pointer arrays with no foreign dereferences.
 */
void fast_alloc_audit_pointers(const void* lo, const void* hi);

/**
 * @brief Sets the runtime log level: 0=off 1=error 2=warning 3=info 4=debug 5=trace.
 * Requires a build with FASTALLOC_LOGGING (implied by FASTALLOC_DEBUG);
 * no-op otherwise. The initial level can also be set via the
 * FASTALLOC_LOG_LEVEL environment variable.
 */
void fast_alloc_log_set_level(int level);

} // namespace FastAlloc

// Optional global operator overrides (usually provided in a separate file or
// conditionally enabled). The sized-delete override forwards its size to
// fast_free_sized().
//
// The full replacement set is mandatory: plain forms alone leave gaps that
// turn into cross-allocator frees. `new (std::nothrow) T` would fall back to
// libc while the plain `delete p` on the very same pointer routes here, and
// C++17 over-aligned types (alignas(64), std::vector<alignas(32) T>) select
// the align_val_t family. Every usual allocation and deallocation form is
// therefore replaced, including the nothrow aligned delete forms: the
// compiler calls those itself to release the memory when the constructor of
// a nothrow aligned new throws. Aligned forms support alignments up to
// fast_aligned_alloc's documented maximum (4096); larger align_val_t values
// throw std::bad_alloc (throwing forms) or return nullptr (nothrow forms)
// without consulting the new handler, which cannot provide an alignment.
#ifdef FAST_ALLOC_OVERRIDE_NEW
void* operator new(std::size_t size);
void* operator new[](std::size_t size);
void* operator new(std::size_t size, const std::nothrow_t&) noexcept;
void* operator new[](std::size_t size, const std::nothrow_t&) noexcept;
void operator delete(void* ptr) noexcept;
void operator delete[](void* ptr) noexcept;
void operator delete(void* ptr, std::size_t size) noexcept;
void operator delete[](void* ptr, std::size_t size) noexcept;
void operator delete(void* ptr, const std::nothrow_t&) noexcept;
void operator delete[](void* ptr, const std::nothrow_t&) noexcept;
#if defined(__cpp_aligned_new)
void* operator new(std::size_t size, std::align_val_t alignment);
void* operator new[](std::size_t size, std::align_val_t alignment);
void* operator new(std::size_t size, std::align_val_t alignment, const std::nothrow_t&) noexcept;
void* operator new[](std::size_t size, std::align_val_t alignment, const std::nothrow_t&) noexcept;
void operator delete(void* ptr, std::align_val_t alignment) noexcept;
void operator delete[](void* ptr, std::align_val_t alignment) noexcept;
void operator delete(void* ptr, std::size_t size, std::align_val_t alignment) noexcept;
void operator delete[](void* ptr, std::size_t size, std::align_val_t alignment) noexcept;
void operator delete(void* ptr, std::align_val_t alignment, const std::nothrow_t&) noexcept;
void operator delete[](void* ptr, std::align_val_t alignment, const std::nothrow_t&) noexcept;
#endif
#endif
