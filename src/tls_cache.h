#pragma once
#include "slab.h"
#include "fast_alloc_config.h"
#include "global_heap.h"
#include "debug_aid.h"
#include <array>
#include <cstdint>

#if FASTALLOC_EXPERIMENT_R02_ENABLED || FASTALLOC_QUARANTINE_ACTIVE ||                             \
    FASTALLOC_EXPERIMENT_R02B_ENABLED
#include "experiments.h"
#endif

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <intrin.h>
#else
#include <pthread.h>
#endif

// Requires _WIN32_WINNT >= 0x0600 for FLS APIs on Windows.

#if defined(_MSC_VER)
#define FAST_THREAD_LOCAL __declspec(thread)
#elif defined(__GNUC__) || defined(__clang__)
#define FAST_THREAD_LOCAL __thread
#else
#define FAST_THREAD_LOCAL thread_local
#endif

namespace FastAlloc {

class TLSCache;
extern FAST_THREAD_LOCAL TLSCache* fast_path_cache;

// Diagnostic for a free the thread cache refused: reported once per process.
void ReportRejectedFree(std::size_t class_index, const void* block, const char* reason);

// Logs diagnostic information once if a bin head contains an invalid pointer.
void ReportBinHeadCorruption(std::size_t class_index, std::uintptr_t bad_head);

// Logs diagnostic information once if a freelist link fails pointer plausibility.
void ReportWildFreelistLink(const char* where, std::size_t class_index, std::uintptr_t bad_link);

// Diagnostic scan: inspect calling thread's TLSCache and pool for pointers in [lo, hi).
std::size_t AuditCurrentThreadCache(const void* lo, const void* hi);

class TLSCache {
public:
    // Deleted special members are public so overload resolution sees them
    // consistently (clang-tidy modernize-use-equals-delete).
    TLSCache(const TLSCache&) = delete;
    TLSCache& operator=(const TLSCache&) = delete;
    TLSCache(TLSCache&&) = delete;
    TLSCache& operator=(TLSCache&&) = delete;

    static inline TLSCache& GetFast() {
        if (fast_path_cache)
            return *fast_path_cache;
        return GetSlow();
    }
    static TLSCache& GetSlow();

    inline void* AllocateBlock(std::size_t class_index) {
        CacheBin& bin = bins_[class_index];
        FreeBlock* block = bin.head;
        // Verify head pointer plausibility before dereferencing next pointer.
        if (FAST_LIKELY(IsPlausibleHeapPtr(block))) {
            bin.head = block->next;
            bin.count--;
#if !FASTALLOC_DEBUG_ENABLED
            block->canary = live_stamp_; // user handoff: mark live
#endif
            return block;
        }
        if (FAST_UNLIKELY(block != nullptr)) {
            // Reset bin and route to slow path if bin head holds an invalid pointer.
            ReportBinHeadCorruption(class_index, reinterpret_cast<std::uintptr_t>(block));
            bin.head = nullptr;
            bin.count = 0;
            bin.next_refill = 0;
        }
        return AllocateBlockSlow(class_index);
    }

    void* AllocateBlockSlow(std::size_t class_index);

    // Links a block into the bin of its size class. Returns false, having
    // changed nothing, when the block is not live - it already sits on a
    // free list, or was never issued - so that the caller does not account
    // for a free that did not happen.
    inline bool DeallocateBlock(std::size_t class_index, FreeBlock* block) {
        // Validate block pointer plausibility before linking into bin.
        if (FAST_UNLIKELY(!IsPlausibleHeapPtr(block))) {
            ReportWildFreelistLink("DeallocateBlock(push)", class_index,
                                   reinterpret_cast<std::uintptr_t>(block));
            return false;
        }
#if !FASTALLOC_DEBUG_ENABLED
        // The canary dword carries the live/free state: a block is stamped
        // live when it is handed out and free when it is linked into any
        // free container. Only a live block may be freed, wherever it sits
        // on the list; a block that is not live is dropped and reported, and
        // the bin stays intact. The debug registry makes the same decision.
        if (FAST_UNLIKELY(block->canary != live_stamp_)) {
            ReportRejectedFree(class_index, block,
                               "the block is not live (already freed, or never "
                               "issued)");
            return false;
        }
        block->canary = free_stamp_;
#endif
#if FASTALLOC_QUARANTINE_ACTIVE
        // R12: the block carries the FREE stamp already, so a second
        // free while it waits is rejected above. It waits in this thread's
        // bounded quarantine and rejoins a free list only when it leaves
        // (delayed reuse); with the quarantine disabled it links at once.
        if (QuarantinePush(class_index, block))
            return true;
#endif
        CacheBin& bin = bins_[class_index];
        if (FAST_UNLIKELY(bin.head == block)) {
            // Unreachable for a block that passed the state check, because
            // the head of a bin is free, not live. Kept as a second line of
            // defence.
            ReportRejectedFree(class_index, block,
                               "the block already heads the free list of its "
                               "class");
            return false;
        }
        return LinkFreeBlockIntoBin(class_index, block);
    }

    void DeallocateBlockSlow(std::size_t class_index);

    // Large Allocation Cache
    void* AllocateLargeCached(std::size_t size);
    void DeallocateLargeCached(void* ptr, std::size_t alloc_size);

    // Flush every cached block and large entry back to the global heap.
    // Used by fast_alloc_purge_thread_cache() and by the destructor.
    void FlushToGlobalHeap();

    // Diagnostic pointer scan: inspect bin and large-cache heads for pointers in [lo, hi).
    std::size_t AuditPointers(const void* lo, const void* hi) const;

    // This thread's per-class TLS bin counts (section-15 tools hook).
    [[nodiscard]] std::size_t BinCountsForTest(std::uint32_t* counts, std::size_t max) const;

#if FASTALLOC_EXPERIMENT_R02_ENABLED
    // Next refill batch size of this thread's bin (R02 test hook).
    [[nodiscard]] std::uint32_t RefillTargetForTest(std::size_t class_index) const {
        return bins_[class_index].next_refill;
    }
#endif
#if FASTALLOC_EXPERIMENT_R02B_ENABLED
    // Arena this thread's cache serves from (R02B test hook): the CPU
    // selection is visible to tests without exposing TLSCache internals.
    [[nodiscard]] std::uint32_t ArenaIndexForTest() const { return arena_index_; }
#endif

#if FASTALLOC_QUARANTINE_ACTIVE
    // Entries and bytes waiting in this thread's quarantine (R12 test hook).
    [[nodiscard]] std::size_t QuarantineCountForTest() const { return quarantine_count_; }
    [[nodiscard]] std::size_t QuarantineBytesForTest() const { return quarantine_bytes_; }
#endif

    // ------------------------------------------------------------------
    // Hot-path statistics batching.
    // Plain member increments (no atomics!) accumulated per thread and
    // flushed to the global counters every kStatsFlushOps operations, at
    // stats() calls and at thread exit. Keeps the alloc/free fast path free
    // of shared cache-line traffic.
    // ------------------------------------------------------------------
    inline void CountSmallAlloc(std::size_t bytes) {
        ++stats_.small_allocs;
        stats_.small_alloc_bytes += bytes;
        if (++stats_.ops >= kStatsFlushOps)
            FlushStats();
    }
    inline void CountSmallFree(std::size_t bytes) {
        ++stats_.small_frees;
        stats_.small_free_bytes += bytes;
        if (++stats_.ops >= kStatsFlushOps)
            FlushStats();
    }
    inline void CountLargeAlloc(std::size_t bytes) {
        ++stats_.large_allocs;
        stats_.large_alloc_bytes += bytes;
        if (++stats_.ops >= kStatsFlushOps)
            FlushStats();
    }
    inline void CountLargeFree(std::size_t bytes) {
        ++stats_.large_frees;
        stats_.large_free_bytes += bytes;
        if (++stats_.ops >= kStatsFlushOps)
            FlushStats();
    }
    inline void CountRealloc() {
        ++stats_.reallocs;
        if (++stats_.ops >= kStatsFlushOps)
            FlushStats();
    }
    void FlushStats();

    ~TLSCache();

private:
    TLSCache();

    // Links an already-FREE-stamped block into its bin (the TLS LIFO) and
    // runs the overflow flush when the bin reaches its limit. The liveness
    // check is the caller's.
    inline bool LinkFreeBlockIntoBin(std::size_t class_index, FreeBlock* block) {
        CacheBin& bin = bins_[class_index];
        block->next = bin.head;
        bin.head = block;
        bin.count++;
        if (FAST_UNLIKELY(bin.count >= CACHE_LIMITS[class_index])) {
            DeallocateBlockSlow(class_index);
        }
        return true;
    }

#if FASTALLOC_QUARANTINE_ACTIVE
    // R12: bounded FIFO of freed small blocks, per thread. An entry waits until
    // a newer free evicts it (both limits apply: entries and bytes). Bounds:
    // kR12Capacity pointers of state, at most min(slots, bytes) of delayed
    // blocks per thread (defaults: 256 entries / 64 KiB).
    struct QuarantineEntry {
        FreeBlock* block;
        std::size_t bytes;
    };
    // True if the block was queued; false if the quarantine is disabled.
    bool QuarantinePush(std::size_t class_index, FreeBlock* block);
    // Oldest entry out: poison verified, then linked into its bin.
    void QuarantineEvictOne();
    // Every entry out (thread exit, purge of this thread's cache).
    void QuarantineDrain();

    static constexpr std::size_t kQuarantineCapacity = experiments::kR12Capacity;
    std::array<QuarantineEntry, kQuarantineCapacity> quarantine_{};
    std::size_t quarantine_head_{0}; // next slot to write
    std::size_t quarantine_count_{0};
    std::size_t quarantine_bytes_{0};
#endif

    // ------------------------------------------------------------------
    // CacheBin: head + count + adaptive refill sizing.
    //
    // 'next_refill' is the batch size for the next refill of this bin.
    // Starts small and ramps up on consecutive misses to optimize for both short-
    // and long-lived thread allocations.
    // ------------------------------------------------------------------
    struct CacheBin {
        FreeBlock* head{nullptr};
        uint32_t count{0};
        uint32_t next_refill{0};
    };
    std::array<CacheBin, NUM_SIZE_CLASSES> bins_{};
    uint32_t arena_index_{0};
#if !FASTALLOC_DEBUG_ENABLED
    // The live and free state stamps of this process, resolved once per
    // thread: the hot paths then compare against a word kept beside the
    // bins instead of deriving the stamp on every call.
    uint32_t live_stamp_{0};
    uint32_t free_stamp_{0};
#endif

    struct LargeFreeEntry {
        LargeFreeEntry* next;
        std::size_t alloc_size;
    };

    static inline std::size_t GetMaxLargeCacheSize(std::size_t size) {
        // Per-class retention cap: about 2 MB of spans per large class per
        // thread, between 4 and 64 entries. 'size' is the page-rounded span
        // size. The floor of 4 holds whatever the span size: a thread that
        // freed blocks of 1 MB keeps four of them, 4 MB, in this cache until
        // it exits or flushes.
        std::size_t count = (2 * 1024 * 1024) / (size ? size : 1);
        if (count < 4)
            return 4;
        if (count > 64)
            return 64;
        return count;
    }

    std::array<LargeFreeEntry*, NUM_LARGE_CLASSES> large_free_bins_{};
    std::array<std::size_t, NUM_LARGE_CLASSES> large_counts_{};

    // ------------------------------------------------------------------
    // Per-thread stats accumulation (see Count* methods above).
    // ------------------------------------------------------------------
    static constexpr uint64_t kStatsFlushOps = 256;
    struct LocalStats {
        uint64_t small_allocs = 0, small_alloc_bytes = 0;
        uint64_t small_frees = 0, small_free_bytes = 0;
        uint64_t large_allocs = 0, large_alloc_bytes = 0;
        uint64_t large_frees = 0, large_free_bytes = 0;
        uint64_t reallocs = 0;
        uint64_t ops = 0;
    };
    LocalStats stats_{};

#ifdef _WIN32
    static DWORD tls_key_;
#else
    static pthread_key_t tls_key_;
    static void TlsDestructor(void* ptr);
#endif
    static void InitTlsKey();

#if FASTALLOC_DEBUG_ENABLED
    // Debug invariants: verifies bin count matches actual list length.
    void AuditBin(std::size_t class_index) const;
#endif
};

} // namespace FastAlloc
