#pragma once
#include "slab.h"
#include "fast_alloc_config.h"
#include <atomic>
#include <array>
#include <thread>
#include <cstdint>

#include "debug_aid.h"

#if FASTALLOC_EXPERIMENT_R01_ENABLED || FASTALLOC_EXPERIMENT_R02_ENABLED ||                        \
    FASTALLOC_EXPERIMENT_R05_ENABLED || FASTALLOC_EXPERIMENT_R10_ENABLED ||                        \
    FASTALLOC_EXPERIMENT_R01B_ENABLED || FASTALLOC_EXPERIMENT_R03_ENABLED
#include "experiments.h"
#endif

#if defined(_MSC_VER)
#include <intrin.h>
#endif

namespace FastAlloc {

// Portable pause/yield intrinsic for spin loops.
#if defined(_MSC_VER)
#define FAST_CPU_PAUSE() _mm_pause()
#elif defined(__i386__) || defined(__x86_64__)
#define FAST_CPU_PAUSE() __builtin_ia32_pause()
#elif defined(__aarch64__) || defined(__arm__)
#define FAST_CPU_PAUSE() asm volatile("yield" ::: "memory")
#else
#define FAST_CPU_PAUSE() std::this_thread::yield()
#endif

class ScopedSpinLock {
    std::atomic_flag& flag_;

public:
    explicit ScopedSpinLock(std::atomic_flag& f) : flag_(f) {
        int spins = 0;
        while (flag_.test_and_set(std::memory_order_acquire)) {
            if (++spins > 64) {
                std::this_thread::yield();
                spins = 0;
            } else {
                FAST_CPU_PAUSE();
            }
        }
    }
    ~ScopedSpinLock() { flag_.clear(std::memory_order_release); }
    ScopedSpinLock(const ScopedSpinLock&) = delete;
    ScopedSpinLock& operator=(const ScopedSpinLock&) = delete;
    ScopedSpinLock(ScopedSpinLock&&) = delete;
    ScopedSpinLock& operator=(ScopedSpinLock&&) = delete;
};

class GlobalHeap {
public:
    // Deleted special members are public so overload resolution sees them
    // consistently (clang-tidy modernize-use-equals-delete).
    GlobalHeap(const GlobalHeap&) = delete;
    GlobalHeap& operator=(const GlobalHeap&) = delete;
    GlobalHeap(GlobalHeap&&) = delete;
    GlobalHeap& operator=(GlobalHeap&&) = delete;

    static GlobalHeap& GetInstance();

    uint32_t GetNextArena() {
        return next_arena_.fetch_add(1, std::memory_order_relaxed) % NUM_ARENAS;
    }

    // Number of arenas a slab can belong to; a slab's header carries its
    // index into this range.
    static constexpr std::size_t NUM_ARENAS = 16;

    // Fetch a block from a specific size class. No call site: thread caches
    // refill through AllocateBatch.
    void* AllocateBlock(std::size_t class_index, uint32_t arena_index);

    // Fetch a batch of blocks to re-fill thread cache
    FreeBlock* AllocateBatch(std::size_t class_index, std::size_t target_count,
                             std::size_t& actual_count, uint32_t arena_index
#if FASTALLOC_EXPERIMENT_R02_ENABLED
                             ,
                             // R02: blocks of this batch that came from the
                             // transfer cache (refill-target adaptation).
                             std::size_t* transfer_served = nullptr
#endif
    );

    // Return a block directly to its slab. Declared without a definition:
    // blocks go back through DeallocateBatchClass or DeferBinToPending.
    void DeallocateBlock(Slab* slab, void* ptr);

    // Return a batched linked list of blocks back to their respective slabs.
    // Safe for mixed size classes: blocks are routed by their own slab's
    // class index. No call site: the thread cache uses the single-class
    // variant.
    void DeallocateBatch(FreeBlock* head);

    // Single-class variant used by the TLS overflow flush: every block in
    // 'head' belongs to 'class_index'. Skips the 512-entry per-class split
    // (two 4 KB stack tables) of the general path; only the 16-entry arena
    // split remains because a TLS bin may hold blocks foreign to this
    // thread's arena (cross-thread frees).
    void DeallocateBatchClass(std::size_t class_index, FreeBlock* head);

    // Lock-free deferred hand-off of a single-class bin list to the
    // per-arena pending queues (thread-exit path). No class lock is taken
    // and no per-block slab work happens here; the next thread that
    // refills one of these (arena, class) pairs pays that cost via
    // DrainPendingReturns. Blocks are routed by their own slab's arena.
    void DeferBinToPending(std::size_t class_index, FreeBlock* head);

    // Bypasses slabs for allocations > MAX_SLAB_SIZE, uses global large block cache
    void* AllocateLarge(std::size_t size);
    void DeallocateLarge(void* ptr, std::size_t size);

    // True once process shutdown has begun. Thread-cache destructors check
    // this and skip reflushing memory back into the global heap, avoiding
    // destruction-order conflicts with late TLS callbacks and lock-holding exits.
    [[nodiscard]] bool IsShuttingDown() const {
        return shutting_down_.load(std::memory_order_acquire);
    }

    // Return every span of the global page cache to the OS, after the
    // pending queues are drained into their slabs so that slabs emptied
    // this way are released too. Thread-safe; takes each class lock and
    // each bin lock in turn. Returns the number of bytes released from the
    // page cache.
    std::size_t PurgePageCache();

    // Reports (stderr) every arena slab-list head, pending queue head, and
    // page-bin head pointing into [lo, hi); returns the hit count.
    // Read-only inspection of internal pointer arrays.
    std::size_t AuditPointers(const void* lo, const void* hi);

    // OOM-injection seam for tests: when set, the next N page allocations
    // fail. Default null. Only consulted on the slow path.
    static bool ShouldFailAllocationForTest();

#if FASTALLOC_EXPERIMENT_R01_ENABLED
    // Bytes parked on one (arena, class) pending queue. Exact once every
    // publisher and drainer has finished (test hook).
    [[nodiscard]] std::size_t PendingBytes(uint32_t arena_index, std::size_t class_index) const;
    // Largest byte count any one queue reached since the process started.
    static std::uint64_t PendingBytesHighWater();
#endif
#if FASTALLOC_EXPERIMENT_R02_ENABLED
    // Blocks parked in one (arena, class) transfer cache (test hook).
    [[nodiscard]] std::size_t TransferCount(uint32_t arena_index, std::size_t class_index) const;
    // Returns every parked transfer block to its slab, leaving the page cache
    // untouched (test hook: measurements that count spans need the slabs
    // empty).
    void DrainTransferCachesForTest();
#endif

private:
    GlobalHeap();
    ~GlobalHeap() = default;

    std::atomic<uint32_t> next_arena_;
    std::atomic<bool> shutting_down_{false};

    // Lock-free pending return queue per size class
    struct alignas(64) PendingList {
        std::atomic<FreeBlock*> head{nullptr};
        char _padding[64 - sizeof(std::atomic<FreeBlock*>)];
    };
    static_assert(sizeof(PendingList) == 64, "PendingList must fill one cache line");

#if FASTALLOC_EXPERIMENT_R02_ENABLED
    // R02: bounded transfer cache per (arena, class) for hot classes. The
    // TLS overflow flush parks blocks here with one lock and no slab work;
    // a refill takes them with the same lock and no slab walk. Guarded by the
    // class lock. Bound: NUM_ARENAS x kTransferClasses x kTransferSlots
    // pointers; at most kTransferSlots x 256 B of blocks parked per
    // (arena, class) = 8 MiB worst case for the whole process.
    static constexpr std::size_t kTransferSlots = 128;
    static constexpr std::size_t kTransferClasses = 256 / ALIGNMENT; // block sizes 16..256
    struct TransferBin {
        std::array<FreeBlock*, kTransferSlots> slots{};
        std::size_t count{0}; // guarded by the class lock
    };
#endif

    struct alignas(64) Arena {
        std::array<std::atomic_flag, NUM_SIZE_CLASSES> class_locks_{};
        std::array<Slab*, NUM_SIZE_CLASSES> partial_slabs_{};
        std::array<Slab*, NUM_SIZE_CLASSES> full_slabs_{};
        std::array<PendingList, NUM_SIZE_CLASSES> pending_returns_{};
#if FASTALLOC_EXPERIMENT_R01_ENABLED
        // R01: bytes parked on each pending queue. Exact at quiescence: a
        // publisher adds its batch's bytes before the CAS that links it, and
        // a drainer subtracts exactly the bytes of the list it took.
        std::array<std::atomic<std::uint64_t>, NUM_SIZE_CLASSES> pending_bytes_{};
#endif
#if FASTALLOC_EXPERIMENT_R02_ENABLED
        std::array<TransferBin, kTransferClasses> transfer_{};
#endif

        Arena() {
            for (auto& lock : class_locks_)
                lock.clear();
        }
    };

    std::array<Arena, NUM_ARENAS> arenas_;

    // Drain pending returns into slabs
    void DrainPendingReturns(uint32_t arena_index, std::size_t class_index);

    // Process one popped single-arena single-class pending list into its
    // slabs (the loop body of DrainPendingReturns). Also used to fold
    // over-long pending lists back into warm slab free lists. Returns the
    // number of blocks that left the queue (processed or dropped).
    std::size_t ProcessPendingListLocked(uint32_t arena_index, std::size_t class_index,
                                         FreeBlock* pending);

    // The classic per-block walk over one single-arena single-class list:
    // per block, one IsFull()/list-move test, one Deallocate, one
    // IsEmpty()/release test. Returns the number of blocks that left.
    std::size_t ProcessListPerBlockLocked(uint32_t arena_index, std::size_t class_index,
                                          FreeBlock* list);

#if FASTALLOC_EXPERIMENT_R01B_ENABLED
    // R01B: bucket the list by home slab first (up to
    // FASTALLOC_R01B_BUCKETS runs), then pay each slab's transitions once.
    // A full table hands the rest to ProcessListPerBlockLocked; both paths
    // keep identical invariants. Returns the number of blocks that left.
    std::size_t ProcessListGroupedLocked(uint32_t arena_index, std::size_t class_index,
                                         FreeBlock* list);
#endif

    // Lock-free MPSC hand-off of a single-class, single-arena list whose
    // last node is 'tail'. Default: one CAS for the whole list. R01
    // R01: batches of at most FASTALLOC_R01_BATCH blocks, one CAS per
    // batch, under the (arena, class) byte budget; see the definition.
    void PublishPending(uint32_t arena_index, std::size_t class_index, FreeBlock* list,
                        FreeBlock* tail);

    // A drainer took 'blocks' off a pending queue (R01 accounting).
    void PendingTaken(uint32_t arena_index, std::size_t class_index, std::size_t blocks) {
#if FASTALLOC_EXPERIMENT_R01_ENABLED
        if (blocks == 0)
            return;
        const std::size_t bytes = blocks * ClassIndexToSize(class_index);
        std::atomic<std::uint64_t>& parked = arenas_[arena_index].pending_bytes_[class_index];
        const std::uint64_t left = parked.fetch_sub(bytes, std::memory_order_relaxed);
        if (FAST_UNLIKELY(left < bytes))
            parked.store(0, std::memory_order_relaxed); // corrupt list: reset
#else
        (void)arena_index;
        (void)class_index;
        (void)blocks;
#endif
    }

    // Split a single-class free list by each block's own slab arena.
    // heads/tails are caller-provided arrays of NUM_ARENAS entries.
    void SplitListByArena(FreeBlock* head, FreeBlock** heads, FreeBlock** tails);

    Slab* AllocateNewSlab(std::size_t class_index, uint32_t arena_index);

    // Helper to extract blocks and advance slab pointers
    FreeBlock* ExtractBlocksFromSlab(Slab* slab, std::size_t class_index, std::size_t target_count,
                                     std::size_t& actual_count, uint32_t arena_index);

    // Shared logic of the two deallocation paths (locked processing of a
    // single-class, single-arena list).
    void ProcessBatchLocked(uint32_t arena_index, std::size_t class_index, FreeBlock* list);

#if FASTALLOC_EXPERIMENT_R02_ENABLED
    // All three require the class lock of (arena, class).
    // Park 'list' up to the free room of the transfer cache; returns the
    // blocks that did not fit.
    FreeBlock* TransferInsertLocked(uint32_t arena_index, std::size_t class_index, FreeBlock* list);
    // Take up to 'target' blocks; links them and reports the count.
    FreeBlock* TransferTakeLocked(uint32_t arena_index, std::size_t class_index, std::size_t target,
                                  std::size_t& taken);
    // Return every parked block to its slab (purge).
    void TransferDrainLocked(uint32_t arena_index, std::size_t class_index);
#endif
};

} // namespace FastAlloc
