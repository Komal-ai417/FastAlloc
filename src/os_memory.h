#pragma once
#include "fast_alloc_config.h"
#include <cstddef>
#include <cstdint>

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
     * @brief True if 'a' and 'b' lie inside one pooled span chunk.
     *
     * Adjacent cached spans are merged into one OS call only when
     * every span of the run lies in one pool chunk, so the merged range never
     * crosses into a mapping the pool does not own. False where no pool exists.
     */
    static bool SamePoolChunk(const void* a, const void* b);

    /**
     * @brief Drops the resident pages of a merged run of pooled spans.
     *
     * Precondition: [ptr, ptr + size) lies inside one pool chunk and is a
     * whole number of pages (the R10 merge rule guarantees both). Returns
     * false, having done nothing, where no pool exists; the caller then
     * releases the spans one by one.
     */
    static bool ReleaseMergedPoolSpans(void* ptr, std::size_t size);

#if FASTALLOC_EXPERIMENT_R10_ENABLED
    /**
     * @brief FreePages() calls made so far (R10 test hook; page-granular path).
     */
    static std::uint64_t FreePagesCalls();
    static void ResetFreePagesCalls();
#endif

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
