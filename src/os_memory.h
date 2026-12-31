#pragma once
#include <cstddef>

namespace FastAlloc {

class OSMemory {
public:
    /**
     * @brief Allocates raw memory pages from the OS.
     * Guaranteed to be page-aligned.
     * @param size Size in bytes. Must be a multiple of page size.
     * @return Pointer to allocated memory, or nullptr on failure.
     */
    static void* AllocatePages(std::size_t size);

    /**
     * @brief Returns memory pages to the OS.
     *
     * The resident memory of the span is gone after this call. A span that
     * is unmapped keeps its first page mapped as a zero page for a while,
     * see KeptHeaderPages().
     *
     * @param ptr Pointer previously returned by AllocatePages.
     * @param size Size in bytes allocated.
     */
    static void FreePages(void* ptr, std::size_t size);

    /**
     * @brief Partial in-place release (realloc shrink path).
     *
     * Windows: VirtualFree(ptr, size, MEM_DECOMMIT) - drops the physical
     * pages but keeps the VA reserved (touch faults until re-committed).
     * Other platforms: no-op (the shrink falls back to the copy path).
     * Under FASTALLOC_WINVA_EMULATION this routes through the emulator so
     * the same code path is exercised on Linux.
     */
    static void DecommitPages(void* ptr, std::size_t size);

    /**
     * @brief Retrieves the OS page size (typically 4096 bytes).
     * @return The system page size.
     */
    static std::size_t GetPageSize();

    /**
     * @brief True if 'ptr' lies inside a pooled span chunk (Linux span pool).
     *
     * Spans carved from 4 MB pool chunks are released with
     * madvise(MADV_DONTNEED) instead of munmap, so in-place mremap
     * grow/shrink must NOT be attempted on them (it could consume or punch
     * holes in bump-allocator space the pool does not track). Callers fall
     * back to the copy path for pooled spans. Always false where no pool
     * exists (non-Linux).
     */
    static bool IsPoolBacked(void* ptr);

    /**
     * @brief Releases a pooled span's pages (Linux span pool).
     *
     * MADV_DONTNEED on the span, deferred and range-merged per chunk: a
     * span freed adjacent to the chunk's pending decommit range extends it,
     * so bulk frees issue one madvise per contiguous run instead of one per
     * span. The pending bytes are bounded (64 MB); fast_alloc_purge()
     * flushes everything via FlushPendingReleases(). No-op where no pool
     * exists (non-Linux).
     */
    static void DecommitPooledSpan(void* ptr, std::size_t size);

    /**
     * @brief Immediately decommits every pending pooled release range.
     *
     * Called by fast_alloc_purge() so a purge returns all deferred pages in
     * the same call. No-op where no pool exists (non-Linux).
     */
    static void FlushPendingReleases();

    /**
     * @brief Pages that stay readable after their span was returned to the OS.
     *
     * Freeing a pointer whose span is gone reads the block header in front of
     * it; that page is therefore kept mapped (zero-filled, no resident
     * memory) for the most recent KeptHeaderPageLimit() spans released.
     * Test/diagnostic introspection; never more than KeptHeaderPageLimit().
     */
    static std::size_t KeptHeaderPages();
    static std::size_t KeptHeaderPageLimit();
};

} // namespace FastAlloc
