#include "tls_cache.h"
#include "global_heap.h"
#include "os_memory.h"
#include "debug_aid.h"
#include <atomic>
#include <cstdlib>
#include <cinttypes>
#include <cstdio>
#include <new>

namespace FastAlloc {

FAST_THREAD_LOCAL TLSCache* fast_path_cache = nullptr;

// ===========================================================================
// Invariant checking and telemetry for TLS bins
// ===========================================================================
namespace {

std::atomic<std::uint64_t> g_rejected_frees{0};
std::atomic<std::uint64_t> g_bin_heal_events{0};

void PrintInvariantEvent(const char* kind, std::size_t class_index, std::uint32_t claimed,
                         std::size_t actual) {
    std::fprintf(stderr,
                 "[fastalloc-invariant] %s: class=%zu count=%u list=%zu. The "
                 "bin's count disagrees with its list; the list is flushed to "
                 "the global heap and the count reset. Total rejected "
                 "frees=%llu, heals=%llu\n",
                 kind, class_index, claimed, actual,
                 (unsigned long long)g_rejected_frees.load(std::memory_order_relaxed),
                 (unsigned long long)g_bin_heal_events.load(std::memory_order_relaxed));
    std::fflush(stderr);
}

} // namespace

void ReportRejectedFree(std::size_t class_index, const void* block, const char* reason) {
    const std::uint64_t n = g_rejected_frees.fetch_add(1, std::memory_order_relaxed) + 1;
    if (n == 1) {
        std::fprintf(stderr,
                     "[fastalloc-invariant] free of %p rejected: %s "
                     "(class=%zu). The pointer is left alone and the free "
                     "list is intact. Total rejected frees=%llu, "
                     "heals=%llu\n",
                     block, reason, class_index, (unsigned long long)n,
                     (unsigned long long)g_bin_heal_events.load(std::memory_order_relaxed));
        std::fflush(stderr);
    }
}

// Logs diagnostic information once when an invalid bin head pointer is encountered.
void ReportBinHeadCorruption(std::size_t class_index, std::uintptr_t bad_head) {
    static std::atomic<bool> reported{false};
    if (!reported.exchange(true, std::memory_order_relaxed)) {
        std::fprintf(stderr,
                     "[fastalloc-invariant] corrupt TLS bin head: class=%zu "
                     "head=%#" PRIxPTR " (not a plausible block address). Bin "
                     "re-derived from a fresh batch, allocator state "
                     "protected.\n",
                     class_index, bad_head);
        std::fflush(stderr);
    }
}

// Logs diagnostic information once when an invalid freelist pointer is encountered.
void ReportWildFreelistLink(const char* where, std::size_t class_index, std::uintptr_t bad_link) {
    static std::atomic<bool> reported{false};
    if (!reported.exchange(true, std::memory_order_relaxed)) {
        std::fprintf(stderr,
                     "[fastalloc-invariant] wild freelist value at %s: "
                     "class=%zu value=%#" PRIxPTR " (not a plausible block address: "
                     "outside the address range of the allocator's memory, "
                     "or not 16-byte aligned). Dropped, allocator state "
                     "protected.\n",
                     where, class_index, bad_link);
        std::fflush(stderr);
    }
}

// ===========================================================================
// TLSCache recycling pool (thread lifecycle)
//
// A fresh cache is a page-rounded 12 KB mapping: three first-touch page
// faults to initialise and a munmap to release. Retired caches are parked
// in a small lock-guarded pool instead and re-used by new threads, so a
// thread lifecycle normally costs two lock-guarded pointer moves and no
// syscall at all. The pool is capped (kCachePoolCap x 12 KB = 384 KB worst
// case); a cache that does not fit, or that arrives during process
// shutdown, is returned to the OS.
// ===========================================================================
namespace {

constexpr std::size_t kCachePoolCap = 32;

struct CachePool {
    FastLock lock;
    TLSCache* slots[kCachePoolCap]{};
    // Number of reserved slots: parked caches plus in-flight reservations
    // (a retiring thread that reserved a slot but has not parked its cache
    // yet). A null entry below 'count' is an in-flight reservation.
    std::atomic<std::size_t> count{0}; // relaxed: fast-path emptiness hint + locked truth

    void AcquirePoolLock() {
        lock.lock();
    }

    // Reserves one pool slot. The caller MUST later park its cache with
    // ParkReserved(); a cache parked with retained free blocks must never
    // reach the "pool full -> munmap" path, so admission is decided BEFORE
    // the retiring cache decides what to keep (see TLSCache::Retire).
    bool TryReserve() {
        AcquirePoolLock();
        const bool ok = count.load(std::memory_order_relaxed) < kCachePoolCap;
        if (ok)
            count.fetch_add(1, std::memory_order_relaxed);
        lock.unlock();
        return ok;
    }

    // Parks the cache into the slot reserved by TryReserve().
    void ParkReserved(TLSCache* c) {
        AcquirePoolLock();
        const std::size_t n = count.load(std::memory_order_relaxed);
        slots[(n > 0 ? n : 1) - 1] = c;
        lock.unlock();
    }

    TLSCache* Pop() {
        if (count.load(std::memory_order_relaxed) == 0)
            return nullptr; // hint, racy-safe
        TLSCache* c = nullptr;
        AcquirePoolLock();
        std::size_t n = count.load(std::memory_order_relaxed);
        while (n > 0) {
            c = slots[n - 1];
            if (c)
                break;
            --n; // in-flight reservation: skip
        }
        if (c) {
            slots[n - 1] = nullptr;
            // Trim the count past popped and in-flight slots.
            std::size_t m = n - 1;
            while (m > 0 && slots[m - 1] == nullptr)
                --m;
            count.store(m == 0 && slots[0] == nullptr ? 0 : m, std::memory_order_relaxed);
        } else {
            count.store(0, std::memory_order_relaxed);
        }
        lock.unlock();
        return c;
    }
};

CachePool& CachePoolInstance() {
    // Static storage placement new removes heap allocations during bootstrap.
    alignas(CachePool) static unsigned char storage[sizeof(CachePool)];
    static CachePool* pool = ::new (static_cast<void*>(storage)) CachePool();
    return *pool;
}

// Retire a cache at thread exit and park it in the pool, or release it.
//
// A cache that gets a pool slot may KEEP a bounded stock of free blocks in
// its bins (TLSCache::Retire): the next owner of the recycled cache starts
// with warm blocks and typically never refills - the measured dominant cost
// of short-lived thread churn. A cache without a slot fully flushes first,
// because munmap'ing storage that still references free blocks would strand
// them: their slabs can never empty again.
//
// shutting_down == true is the shutdown path: the flush is skipped (other
// statics may be mid-teardown) and the raw storage is freed directly.
// VirtualFree / munmap are exit-safe, and the pool is never used - no
// thread will ever recycle this cache again.
void RetireAndRecycleCache(TLSCache* cache, bool shutting_down) {
    std::size_t page_size = OSMemory::GetPageSize();
    std::size_t alloc_size = (sizeof(TLSCache) + page_size - 1) & ~(page_size - 1);
    if (FAST_UNLIKELY(shutting_down)) {
        OSMemory::FreePages(cache, alloc_size);
        return;
    }
    const bool reserved = CachePoolInstance().TryReserve();
    cache->Retire(/*keep_blocks=*/reserved);
    if (FAST_LIKELY(reserved)) {
        CachePoolInstance().ParkReserved(cache);
    } else {
        OSMemory::FreePages(cache, alloc_size);
    }
}

} // namespace

// ===========================================================================
// TLS key management
// ===========================================================================
#ifdef _WIN32
DWORD TLSCache::tls_key_ = FLS_OUT_OF_INDEXES;

static void WINAPI FlsCleanupCallback(PVOID ptr) {
    if (ptr) {
        TLSCache* cache = static_cast<TLSCache*>(ptr);
        const bool process_exiting = GlobalHeap::GetInstance().IsShuttingDown();
        // Shutting down: skip the flush (statics may be mid-teardown); the
        // storage is freed directly by RetireAndRecycleCache. VirtualFree is
        // one of the exit-safe calls; the pool is never parked into (no
        // thread will reuse a cache).
        fast_path_cache = nullptr;
        stats::CountTlsDestroy();
        RetireAndRecycleCache(cache, process_exiting);
    }
}

void TLSCache::InitTlsKey() {
    tls_key_ = FlsAlloc(FlsCleanupCallback);
    if (tls_key_ == FLS_OUT_OF_INDEXES) {
        std::fprintf(stderr, "FastAlloc FATAL: FlsAlloc failed (no FLS slots left). "
                             "Refusing to continue with broken TLS - aborting.\n");
        std::abort();
    }
}
#else
pthread_key_t TLSCache::tls_key_;

void TLSCache::TlsDestructor(void* ptr) {
    if (ptr) {
        TLSCache* cache = static_cast<TLSCache*>(ptr);
        const bool process_exiting = GlobalHeap::GetInstance().IsShuttingDown();
        // Shutting down: skip the flush (statics may be mid-teardown); the
        // storage is freed directly by RetireAndRecycleCache. Pthread key
        // destructors run on the exiting thread itself, so the direct
        // munmap carries no reaper hazard.
        fast_path_cache = nullptr;
        stats::CountTlsDestroy();
        RetireAndRecycleCache(cache, process_exiting);
    }
}

void TLSCache::InitTlsKey() {
    int rc = pthread_key_create(&tls_key_, TlsDestructor);
    if (rc != 0) {
        // tls_key_ may hold a stale/foreign value here; a zero-initialized
        // key is a valid key number that can belong to another library, and
        // pthread_getspecific on it can return foreign data we would
        // reinterpret as TLSCache*. Fail loudly instead of corrupting.
        std::fprintf(stderr,
                     "FastAlloc FATAL: pthread_key_create failed (rc=%d). "
                     "Refusing to continue with broken TLS - aborting.\n",
                     rc);
        std::abort();
    }
}
#endif

TLSCache::TLSCache()
    : arena_index_(GlobalHeap::GetInstance().GetNextArena())
#if !FASTALLOC_DEBUG_ENABLED
      ,
      live_stamp_(BlockLiveStamp()), free_stamp_(BlockFreeStamp())
#endif
{
    stats::CountTlsCreate();
#if FASTALLOC_LOGGING_ENABLED
    LogEvent(LogLevel::Debug, "tls-create", "cache=%p arena=%u", (void*)this, arena_index_);
#endif
}

void TLSCache::RecycleInit() {
    // Re-initialization of a cache from the recycling pool. Retire()
    // already left the cache in a fully consistent state: flushed bins
    // zeroed, KEPT bins holding their bounded stock of free blocks (valid:
    // stamped free, in no other container), large arrays empty, stats
    // published. Re-running the constructor's ~9 KB of default member
    // initializers would zero the kept stock (and is measured cost in the
    // thread-churn path). Only the per-instance decisions are redone: a
    // fresh arena from the rotation, fresh state stamps (process-wide
    // constants today; re-deriving keeps this correct if that changes), and
    // the creation counter.
    arena_index_ = GlobalHeap::GetInstance().GetNextArena();
#if !FASTALLOC_DEBUG_ENABLED
    live_stamp_ = BlockLiveStamp();
    free_stamp_ = BlockFreeStamp();
#endif
    stats::CountTlsCreate();
#if FASTALLOC_LOGGING_ENABLED
    LogEvent(LogLevel::Debug, "tls-recycle", "cache=%p arena=%u", (void*)this, arena_index_);
#endif
}

TLSCache& TLSCache::GetSlow() {
    static bool key_init = [] {
        InitTlsKey();
        return true;
    }();
    (void)key_init;

#ifdef _WIN32
    void* val = FlsGetValue(tls_key_);
    if (val) {
        fast_path_cache = static_cast<TLSCache*>(val);
        return *fast_path_cache;
    }
    std::size_t page_size = OSMemory::GetPageSize();
    std::size_t alloc_size = (sizeof(TLSCache) + page_size - 1) & ~(page_size - 1);
    // Recycle a retired cache when possible: no mmap, no first-touch faults,
    // and no redundant re-initialization of the arrays the destructor
    // already left zeroed (see RecycleInit).
    if (TLSCache* recycled = CachePoolInstance().Pop()) {
        recycled->RecycleInit();
        if (FAST_UNLIKELY(!FlsSetValue(tls_key_, recycled))) {
            std::fprintf(stderr, "FastAlloc ERROR: FlsSetValue failed; thread cache will not "
                                 "be reclaimed at thread exit (memory retention).\n");
        }
        fast_path_cache = recycled;
        return *recycled;
    }
    void* mem = OSMemory::AllocatePages(alloc_size);
    if (FAST_UNLIKELY(!mem)) {
        std::fprintf(stderr, "FastAlloc FATAL: cannot map memory for thread cache - aborting.\n");
        std::abort();
    }
    TLSCache* cache = new (mem) TLSCache();
    if (FAST_UNLIKELY(!FlsSetValue(tls_key_, cache))) {
        // Degrade gracefully: this thread keeps a working cache through
        // fast_path_cache, but the destructor will never run - log it.
        std::fprintf(stderr, "FastAlloc ERROR: FlsSetValue failed; thread cache will not be "
                             "reclaimed at thread exit (memory retention).\n");
    }
    fast_path_cache = cache;
    return *cache;
#else
    void* val = pthread_getspecific(tls_key_);
    if (val) {
        fast_path_cache = static_cast<TLSCache*>(val);
        return *fast_path_cache;
    }
    std::size_t page_size = OSMemory::GetPageSize();
    std::size_t alloc_size = (sizeof(TLSCache) + page_size - 1) & ~(page_size - 1);
    // Recycle a retired cache when possible: no mmap, no first-touch faults,
    // and no redundant re-initialization of the arrays the destructor
    // already left zeroed (see RecycleInit).
    if (TLSCache* recycled = CachePoolInstance().Pop()) {
        recycled->RecycleInit();
        if (FAST_UNLIKELY(pthread_setspecific(tls_key_, recycled) != 0)) {
            std::fprintf(stderr,
                         "FastAlloc ERROR: pthread_setspecific failed; thread cache "
                         "will not be reclaimed at thread exit (memory retention).\n");
        }
        fast_path_cache = recycled;
        return *recycled;
    }
    void* mem = OSMemory::AllocatePages(alloc_size);
    if (FAST_UNLIKELY(!mem)) {
        std::fprintf(stderr, "FastAlloc FATAL: cannot mmap memory for thread cache - aborting.\n");
        std::abort();
    }
    TLSCache* cache = new (mem) TLSCache();
    int rc = pthread_setspecific(tls_key_, cache);
    if (FAST_UNLIKELY(rc != 0)) {
        // Degrade gracefully: this thread keeps a working cache through
        // fast_path_cache, but the destructor will never run - log it.
        std::fprintf(stderr,
                     "FastAlloc ERROR: pthread_setspecific failed (rc=%d); thread cache "
                     "will not be reclaimed at thread exit (memory retention).\n",
                     rc);
    }
    fast_path_cache = cache;
    return *cache;
#endif
}

void TLSCache::FlushStats() {
    if (stats_.ops == 0)
        return;
    stats::CountSmallAlloc(stats_.small_allocs, stats_.small_alloc_bytes);
    stats::CountSmallFree(stats_.small_frees, stats_.small_free_bytes);
    stats::CountLargeAlloc(stats_.large_allocs, stats_.large_alloc_bytes);
    stats::CountLargeFree(stats_.large_frees, stats_.large_free_bytes);
    stats::CountRealloc(stats_.reallocs);
    stats_ = LocalStats{};
}

void TLSCache::Retire(bool keep_blocks) {
    // Thread-exit retirement. Flushing every bin means the next thread that
    // touches these classes refills from scratch: a class lock, a pending
    // feed walk and a re-park walk per class, ~50 classes for a short-lived
    // worker - the measured dominant cost of thread churn. A cache admitted
    // to the recycling pool instead KEEPS a bounded stock of free blocks:
    // the next owner pops them with zero slab work, and its own frees
    // replenish the stock for the generation after it (malloc/free pairs
    // leave the bin count unchanged). The keep is bounded twice - no more
    // than kRecycleKeepBlocks per bin (matching the deferred-return cutoff)
    // and kRecycleKeepBytes per cache - so pooled caches park at most
    // kCachePoolCap * kRecycleKeepBytes (32 * 256 KB = 8 MB) of reusable
    // blocks process-wide. Bins outside the bounds take the usual paths:
    // small remnants to the lock-free pending queues, big bins into their
    // slabs (so those actually drain and empty slabs reach the page cache).
    //
    // Kept blocks stay valid free blocks of live slabs: stamped free, in no
    // other free container, and reachable only through this cache, exactly
    // like the bins of a live thread. fast_alloc_purge() does not touch
    // thread caches, parked ones included (documented in fast_alloc.h).
    constexpr uint32_t kDeferMaxBin = 64;
    constexpr uint32_t kRecycleKeepBlocks = 64;
    constexpr std::size_t kRecycleKeepBytes = 256 * 1024;
    FlushStats();
    std::size_t kept_bytes = 0;
    for (std::size_t i = 0; i < NUM_SIZE_CLASSES; ++i) {
        if (!bins_[i].head)
            continue;
#if FASTALLOC_DEBUG_ENABLED
        AuditBin(i);
#endif
        const bool keep = keep_blocks && bins_[i].count <= kRecycleKeepBlocks &&
                          (static_cast<std::size_t>(bins_[i].count) * ClassIndexToSize(i)) <=
                              kRecycleKeepBytes - kept_bytes;
        if (keep) {
            kept_bytes += static_cast<std::size_t>(bins_[i].count) * ClassIndexToSize(i);
            // The ramp restarts for the next owner (its first miss, if any,
            // asks small again).
            bins_[i].next_refill = 0;
            continue;
        }
        if (bins_[i].count <= kDeferMaxBin) {
            // Lock-free deferred hand-off: the dying thread parks the bin
            // list on the per-arena pending queue without taking any class
            // lock or doing per-block slab work.
            GlobalHeap::GetInstance().DeferBinToPending(i, bins_[i].head);
        } else {
            GlobalHeap::GetInstance().DeallocateBatchClass(i, bins_[i].head);
        }
        bins_[i].head = nullptr;
        bins_[i].count = 0;
        bins_[i].next_refill = 0;
    }
    for (std::size_t i = 0; i < NUM_LARGE_CLASSES; ++i) {
        LargeFreeEntry* entry = large_free_bins_[i];
        while (entry) {
            LargeFreeEntry* next = entry->next;
            GlobalHeap::GetInstance().DeallocateLarge(entry, entry->alloc_size);
            entry = next;
        }
        large_free_bins_[i] = nullptr;
        large_counts_[i] = 0;
    }
}

void TLSCache::FlushToGlobalHeap() {
    // Thread-exit deferral cap: small remnants (the interesting case for
    // thread-churn - a handful of surplus refill blocks per class) take the
    // lock-free pending hand-off. Bigger bins go through the locked path so
    // their slabs actually drain and empty slabs are returned to the page
    // cache: free-heavy patterns (overhead/ramp workloads) must not leave
    // megabytes parked in pending lists that nobody ever refills.
    constexpr uint32_t kDeferMaxBin = 64;
    for (std::size_t i = 0; i < NUM_SIZE_CLASSES; ++i) {
        if (bins_[i].head) {
#if FASTALLOC_DEBUG_ENABLED
            AuditBin(i);
#endif
            if (bins_[i].count <= kDeferMaxBin) {
                // Lock-free deferred hand-off: the dying thread parks the
                // bin list on the per-arena pending queue without taking any
                // class lock or doing per-block slab work (paid instead by
                // the next thread that refills this class). Turns thread
                // exit from O(blocks-with-locks) into O(one CAS).
                GlobalHeap::GetInstance().DeferBinToPending(i, bins_[i].head);
            } else {
                GlobalHeap::GetInstance().DeallocateBatchClass(i, bins_[i].head);
            }
        }
        // Reset all bin fields (head, count, and refill ramp) unconditionally
        // so that any recycled cache instance starts in a clean state.
        bins_[i].head = nullptr;
        bins_[i].count = 0;
        // Reset the adaptive refill ramp: the next owner of this (recycled
        // or fresh) cache starts from the initial small batch. Without
        // this, next_refill doubles on every thread's miss and each
        // short-lived thread carves hundreds of virgin slab blocks
        // (first-touch page faults) it will only hand back at exit.
        // Long-lived threads ramp back up within a few misses, so steady
        // throughput is unaffected.
        bins_[i].next_refill = 0;
    }
    for (std::size_t i = 0; i < NUM_LARGE_CLASSES; ++i) {
        LargeFreeEntry* entry = large_free_bins_[i];
        while (entry) {
            LargeFreeEntry* next = entry->next;
            GlobalHeap::GetInstance().DeallocateLarge(entry, entry->alloc_size);
            entry = next;
        }
        large_free_bins_[i] = nullptr;
        large_counts_[i] = 0;
    }
}

#if FASTALLOC_DEBUG_ENABLED
void TLSCache::AuditBin(std::size_t class_index) const {
    // Debug check: verify bin count matches actual linked list length before flushing.
    const CacheBin& bin = bins_[class_index];
    std::size_t n = 0;
    for (FreeBlock* p = bin.head; p; p = p->next)
        ++n;
    if (n != bin.count) {
        ViolationInfo info{};
        info.kind = Violation::RegistryInconsistency;
        info.where = "TLSCache bin count does not match list length";
        info.size = class_index;
        info.caller = FAST_RETURN_ADDRESS();
        ReportViolation(info);
    }
}
#endif

void* TLSCache::AllocateBlockSlow(std::size_t class_index) {
    stats::CountTlsMisses();
    std::size_t max_cache = CACHE_LIMITS[class_index];

    // Adaptive refill: start at initial refill target and double on consecutive misses, capped at
    // max_cache/2.
    CacheBin& bin = bins_[class_index];
    std::size_t target_count = bin.next_refill;
    if (target_count == 0) {
        // Size-aware initial refill. The size mix of a short-lived thread
        // touches a handful of small classes many times, but one or two
        // blocks of each of dozens of large classes: pulling 16 blocks of
        // 2-4 KB for a single use yanks 32-64 KB through the refill and
        // pushes the surplus back out at exit. Large classes start small;
        // the doubling ramp still reaches the full batch for steady users
        // within a few misses.
        const std::size_t block_size = ClassIndexToSize(class_index);
        target_count = block_size >= 4096 ? 2 : (block_size >= 1024 ? 4 : 16);
    }
    std::size_t hard_cap = max_cache / 2;
    if (hard_cap == 0)
        hard_cap = 1;
    if (target_count > hard_cap)
        target_count = hard_cap;
    bin.next_refill =
        static_cast<uint32_t>((target_count * 2 <= hard_cap) ? target_count * 2 : hard_cap);

    std::size_t actual_count = 0;
    FreeBlock* batch_head = GlobalHeap::GetInstance().AllocateBatch(class_index, target_count,
                                                                    actual_count, arena_index_);

    if (!batch_head)
        return nullptr;

    // Verify batch head plausibility before dereferencing.
    if (FAST_UNLIKELY(!IsPlausibleHeapPtr(batch_head))) {
        ReportWildFreelistLink("AllocateBlockSlow(batch head)", class_index,
                               reinterpret_cast<std::uintptr_t>(batch_head));
        return nullptr;
    }

#if defined(__GNUC__) || defined(__clang__)
    FreeBlock* curr = batch_head;
    for (int i = 0; i < 4 && curr; ++i) {
        __builtin_prefetch(curr, 0, 1);
        // Stop prefetch walk at the first non-plausible pointer.
        FreeBlock* nxt = curr->next;
        curr = IsPlausibleHeapPtr(nxt) ? nxt : nullptr;
    }
#endif

    FreeBlock* block = batch_head;
    // Verify next pointer plausibility before updating bin head.
    FreeBlock* rest = block->next;
    if (FAST_UNLIKELY(rest != nullptr && !IsPlausibleHeapPtr(rest))) {
        ReportWildFreelistLink("AllocateBlockSlow(pop rest)", class_index,
                               reinterpret_cast<std::uintptr_t>(rest));
        rest = nullptr;
        if (actual_count > 1)
            actual_count = 1;
    }
    bins_[class_index].head = rest;
    bins_[class_index].count = static_cast<uint32_t>(actual_count - 1);

#if !FASTALLOC_DEBUG_ENABLED
    block->canary = live_stamp_; // user handoff: mark live
#endif
    return block;
}

void TLSCache::DeallocateBlockSlow(std::size_t class_index) {
    std::size_t max_cache = CACHE_LIMITS[class_index];
    std::size_t batch_size = max_cache / 2;
    if (batch_size == 0)
        batch_size = 1;

    CacheBin& bin = bins_[class_index];
    FreeBlock* head = bin.head;

    // Bounded, plausibility-guarded batch walk.
    FreeBlock* curr = head;
    std::size_t walked = 1; // nodes in [head, curr]
    while (walked < batch_size && curr != nullptr) {
        FreeBlock* nxt = curr->next;
        if (FAST_UNLIKELY(nxt != nullptr && !IsPlausibleHeapPtr(nxt))) {
            ReportWildFreelistLink("DeallocateBlockSlow(walk)", class_index,
                                   reinterpret_cast<std::uintptr_t>(nxt));
            nxt = nullptr; // treat as list end -> self-heal path flushes
        }
        curr = nxt;
        ++walked;
    }

    if (FAST_UNLIKELY(curr == nullptr)) {
        // Invariant broken: the real list length is walked-1 while bin.count
        // claimed >= CACHE_LIMITS[class_index]. Heal: flush the ENTIRE real
        // list, re-derive count from reality, reset the refill ramp, keep
        // this thread cache fully serviceable. (The next refill rewrites
        // count from the batch's true length, so the bin is exact again.)
        if (g_bin_heal_events.fetch_add(1, std::memory_order_relaxed) == 0) {
            PrintInvariantEvent("bin count/list divergence", class_index, bin.count, walked - 1);
        }
        bin.head = nullptr;
        bin.count = 0;
        bin.next_refill = 0;
        GlobalHeap::GetInstance().DeallocateBatchClass(class_index, head);
        return;
    }

    bin.head = curr->next;
    curr->next = nullptr;
    bin.count -= static_cast<uint32_t>(batch_size);

    // Class-aware hand-off: the whole batch is known single-class (it came
    // from one TLS bin), so the 512-entry per-class split (two 4 KB stack
    // arrays zeroed per call) is skipped entirely. The arena split is still
    // per-block because a bin may hold blocks foreign to this thread's arena
    // (cross-thread frees), but it uses a 16-entry table and the per-arena
    // lists go through the lock-free pending queue when contended.
    GlobalHeap::GetInstance().DeallocateBatchClass(class_index, head);
}

void* TLSCache::AllocateLargeCached(std::size_t size) {
    std::size_t cls = LargeSizeToClass(size);
    LargeFreeEntry** pp = &large_free_bins_[cls];
    while (*pp) {
        // Validate the entry with the plausibility predicate before dereferencing.
        if (FAST_UNLIKELY(!IsPlausibleHeapPtr(*pp))) {
            ReportWildFreelistLink("AllocateLargeCached(walk)", cls,
                                   reinterpret_cast<std::uintptr_t>(*pp));
            *pp = nullptr; // cut off wild tail
            continue;
        }
        if ((*pp)->alloc_size >= size) {
            LargeFreeEntry* entry = *pp;
            *pp = entry->next;
            large_counts_[cls]--;

            LargeAllocHeader* header = reinterpret_cast<LargeAllocHeader*>(entry);
            header->slab = reinterpret_cast<void*>(kLargeLiveMagic);
            header->alloc_size = entry->alloc_size;
            return reinterpret_cast<char*>(header) + sizeof(LargeAllocHeader);
        }
        pp = &(*pp)->next;
    }

    void* mem = GlobalHeap::GetInstance().AllocateLarge(size);
    if (mem) {
        LargeAllocHeader* header = static_cast<LargeAllocHeader*>(mem);
        header->slab = reinterpret_cast<void*>(kLargeLiveMagic);
        header->alloc_size = size;
        return reinterpret_cast<char*>(mem) + sizeof(LargeAllocHeader);
    }
    return nullptr;
}

void TLSCache::DeallocateLargeCached(void* ptr, std::size_t alloc_size) {
    std::size_t cls = LargeSizeToClass(alloc_size);
    if (large_counts_[cls] < GetMaxLargeCacheSize(alloc_size)) {
        LargeFreeEntry* entry = reinterpret_cast<LargeFreeEntry*>(ptr);
        entry->alloc_size = alloc_size;
        entry->next = large_free_bins_[cls];
        large_free_bins_[cls] = entry;
        large_counts_[cls]++;
    } else {
        GlobalHeap::GetInstance().DeallocateLarge(ptr, alloc_size);
    }
}

// ===========================================================================
// Diagnostic pointer scan
//
// Scans the fixed head arrays of this thread's cache without foreign dereferences.
// ===========================================================================
std::size_t TLSCache::AuditPointers(const void* lo, const void* hi) const {
    std::size_t hits = 0;
    for (std::size_t c = 0; c < NUM_SIZE_CLASSES; ++c) {
        const FreeBlock* head = bins_[c].head;
        if (reinterpret_cast<std::uintptr_t>(head) >= reinterpret_cast<std::uintptr_t>(lo) &&
            reinterpret_cast<std::uintptr_t>(head) < reinterpret_cast<std::uintptr_t>(hi)) {
            std::fprintf(stderr, "[fastalloc-audit] tls bin class=%zu head=%p -> IN RANGE\n", c,
                         static_cast<void*>(const_cast<FreeBlock*>(head)));
            ++hits;
        }
    }
    for (std::size_t i = 0; i < NUM_LARGE_CLASSES; ++i) {
        const LargeFreeEntry* entry = large_free_bins_[i];
        if (reinterpret_cast<std::uintptr_t>(entry) >= reinterpret_cast<std::uintptr_t>(lo) &&
            reinterpret_cast<std::uintptr_t>(entry) < reinterpret_cast<std::uintptr_t>(hi)) {
            std::fprintf(stderr, "[fastalloc-audit] tls large bin %zu head=%p -> IN RANGE\n", i,
                         static_cast<void*>(const_cast<LargeFreeEntry*>(entry)));
            ++hits;
        }
    }
    return hits;
}

std::size_t AuditCurrentThreadCache(const void* lo, const void* hi) {
    std::size_t hits = TLSCache::GetFast().AuditPointers(lo, hi);
    // The cross-thread recycling pool: retired TLSCache objects. A pool slot
    // pointing into the audited range means a recycled cache was corrupted.
    // Snapshot the slots under the pool lock - Push/Pop write slots[]
    // under it, and an unlocked read can see torn or stale slots (benign
    // for diagnostics, but racy and TSan-visible).
    CachePool& pool = CachePoolInstance();
    TLSCache* snapshot[kCachePoolCap];
    std::size_t n = 0;
    {
        pool.lock.lock();
        n = pool.count.load(std::memory_order_relaxed);
        if (n > kCachePoolCap)
            n = kCachePoolCap;
        for (std::size_t i = 0; i < n; ++i)
            snapshot[i] = pool.slots[i];
        pool.lock.unlock();
    }
    // Report outside the lock: the audit prints to stderr, and holding the
    // pool spinlock across I/O would serialize thread churn against it.
    for (std::size_t i = 0; i < n; ++i) {
        TLSCache* c = snapshot[i];
        if (reinterpret_cast<std::uintptr_t>(c) >= reinterpret_cast<std::uintptr_t>(lo) &&
            reinterpret_cast<std::uintptr_t>(c) < reinterpret_cast<std::uintptr_t>(hi)) {
            std::fprintf(stderr, "[fastalloc-audit] cache pool slot %zu = %p -> IN RANGE\n", i,
                         static_cast<void*>(c));
            ++hits;
        }
    }
    return hits;
}

} // namespace FastAlloc
