#include "global_heap.h"
#include "tls_cache.h"
#include "os_memory.h"
#include "debug_aid.h"
#include "page_cache_limit.h"
#include <algorithm>
#include <cstring>
#include <cstdio>
#include <tuple>
#include <thread>
#include <cstdlib>
#include <new>

namespace FastAlloc {

namespace {

// ===========================================================================
// Page-span cache
//
// Caching policy:
//   - per-bin retention cap        : PAGE_CACHE_PER_BIN_BYTES (2 MB default)
//   - global retention high-water  : PAGE_CACHE_TOTAL_BYTES (64 MB default,
//                                    overridable via FASTALLOC_PAGE_CACHE_MB)
//   - blocks that do not fit are returned to the OS immediately
//   - fast_alloc_purge() can drop the whole cache on demand
//   - every insert/remove maintains the global byte counter so the cap is
//     enforced across bins, not just within one bin
// ===========================================================================
constexpr std::size_t MAX_CACHED_PAGES = 512; // up to 2MB spans
constexpr std::size_t PAGE_CACHE_PER_BIN_BYTES = 2 * 1024 * 1024;

std::size_t PageCacheTotalLimit() {
    // "0 disables the cache" is NOT the contract (docs/api_reference.md):
    // the documented default of 64 MB applies to every value that is not
    // accepted.
    static const std::size_t limit = detail::PageCacheLimitBytes<std::size_t>(
        fast_getenv("FASTALLOC_PAGE_CACHE_MB"), std::size_t(64));
    return limit;
}

struct PageNode {
    PageNode* next;
};
struct PageBin {
    FastLock lock;
    PageNode* head = nullptr; // guarded by 'lock'
    std::size_t count = 0;    // guarded by 'lock'
};
std::array<PageBin, MAX_CACHED_PAGES + 1> page_bins_{};
static_assert(std::tuple_size_v<decltype(page_bins_)> == MAX_CACHED_PAGES + 1);

// Lock-free "bin non-empty" hints (8 words x 64 bins). Written only under the
// owning bin's lock with atomic RMWs; read without any lock during the
// best-fit scan. A stale SET hint is harmless (the pop re-verifies under the
// bin lock); a stale CLEAR hint only costs a fallback mmap. All accesses are
// atomic, so no data races (TSan-clean).
std::array<std::atomic<std::uint64_t>, (MAX_CACHED_PAGES + 64) / 64> page_nonempty_{};

inline void MarkNonEmpty(std::size_t pages) {
    page_nonempty_[pages >> 6].fetch_or(1ull << (pages & 63), std::memory_order_relaxed);
}
inline void MarkMaybeEmpty(std::size_t pages) {
    page_nonempty_[pages >> 6].fetch_and(~(1ull << (pages & 63)), std::memory_order_relaxed);
}
// Smallest hinted bin index > 'pages', or 0 if none (index 0 is unused).
inline std::size_t FirstNonEmptyAbove(std::size_t pages) {
    // The indexing is only in-bounds thanks to the +64 slack in the array
    // bound; pin that coupling with a static_assert and make the 'no bin
    // above the last one' case explicit.
    static_assert((MAX_CACHED_PAGES + 1 + 63) / 64 <= std::tuple_size_v<decltype(page_nonempty_)>,
                  "page_nonempty_ must cover every bit index through "
                  "MAX_CACHED_PAGES + 1");
    if (pages >= MAX_CACHED_PAGES)
        return 0;
    std::size_t need = pages + 1;
    std::size_t w = need >> 6;
    std::uint64_t word = page_nonempty_[w].load(std::memory_order_relaxed) & (~0ull << (need & 63));
    if (word == 0) {
        const std::size_t words = page_nonempty_.size();
        for (++w; w < words; ++w) {
            word = page_nonempty_[w].load(std::memory_order_relaxed);
            if (word != 0)
                break;
        }
    }
    if (word == 0)
        return 0;
    std::size_t p = (w << 6) + (std::size_t)fast_ctzll(word);
    return (p <= MAX_CACHED_PAGES && p > pages) ? p : 0;
}

std::atomic<std::size_t> page_cache_total_bytes{0};

// Test seam for OOM simulation (unit tests set this from the test binary).
// Plain function pointer + relaxed bool: only consulted on the slow path.
std::atomic<int> g_oom_fail_countdown{0}; // > 0: fail that many page allocations
void AcquireBinLock(FastLock& lock) {
    lock.lock();
}

std::size_t BinRetentionCount(std::size_t span_pages) {
    std::size_t span_size = span_pages * OSMemory::GetPageSize();
    std::size_t by_size = PAGE_CACHE_PER_BIN_BYTES / span_size;
    // The floor is 1 so that a span larger than half the per-bin budget (the
    // 2 MB spans of bin[MAX_CACHED_PAGES]) never parks two of them, which
    // would be 4 MB against the 2 MB budget. The ceiling is 64 entries.
    std::size_t cap = by_size < 1 ? 1 : (by_size > 64 ? 64 : by_size);
    return cap;
}

void* PageHeapAllocate(std::size_t size) {
    const std::size_t page_size = OSMemory::GetPageSize();
#if FASTALLOC_DEBUG_ENABLED
    // Assert that size is a non-zero multiple of page size.
    if (FAST_UNLIKELY(size == 0 || (size % page_size) != 0)) {
        ViolationInfo info{};
        info.kind = Violation::InternalInvariant;
        info.where = "PageHeapAllocate: size is not page-aligned";
        info.caller = FAST_RETURN_ADDRESS();
        ReportViolation(info);
    }
#endif
    std::size_t pages = size / page_size;
    if (pages > 0 && pages < page_bins_.size()) {
        // 1) Exact-size bin (common, cheapest).
        {
            auto& bin = page_bins_[pages];
            AcquireBinLock(bin.lock);
            if (bin.head) {
                PageNode* node = bin.head;
                bin.head = node->next;
                bin.count--;
                if (!bin.head)
                    MarkMaybeEmpty(pages);
                bin.lock.unlock();
                page_cache_total_bytes.fetch_sub(size, std::memory_order_relaxed);
                stats::CountPageCacheHit();
                // The popped span leaves the cache: keep the public
                // parked-bytes stat in step with the internal retention
                // counter (every store->hit cycle must be net zero).
                stats::CountPageCacheRemove(size);
                // Scrub the span-base header region. The span retains stale
                // metadata from its
                // previous life (PageNode/Slab/LargeAllocHeader/FreeBlock),
                // and while it sits cached a stale pointer to the span base
                // could otherwise re-validate through the value-only
                // guards. 256 B covers every header type the base region
                // can carry; the caller writes its own header here anyway.
                std::memset(node, 0, 256);
                return node;
            }
            bin.lock.unlock();
        }

        // 2) Best-fit split: no span of the requested size is cached while
        //    a larger one is. Take the smallest cached span >= the request,
        //    use its head, and park the tail pages in the exact-size bin
        //    for the next caller. Lock order is always high bin -> low bin,
        //    so concurrent splits cannot deadlock.
        std::size_t p = FirstNonEmptyAbove(pages);
        while (p != 0) {
            auto& bin = page_bins_[p];
            AcquireBinLock(bin.lock);
            if (bin.head) {
                PageNode* node = bin.head;
                bin.head = node->next;
                bin.count--;
                if (!bin.head)
                    MarkMaybeEmpty(p);
                std::size_t span_bytes = p * page_size;
                page_cache_total_bytes.fetch_sub(span_bytes, std::memory_order_relaxed);
                // The full popped span leaves the cache (the split tail
                // re-parks below and re-adds its bytes via
                // CountPageCacheStore, so the net stat is exact).
                stats::CountPageCacheRemove(span_bytes);

                std::size_t rem_pages = p - pages;
                if (rem_pages > 0) {
                    // Split tail: park it in the exact-size bin ONLY if the
                    // per-bin cap has room. The cap holds for every
                    // insertion, an internal move included: a parked tail
                    // counts against the bin exactly like a freshly freed
                    // span. Cap full -> the tail leaves the cache and is
                    // returned to the OS below.
                    // Lock order is strictly high bin -> low bin
                    // (rem_pages < p), so concurrent splits cannot deadlock.
                    auto& rbin = page_bins_[rem_pages];
                    bool parked = false;
                    AcquireBinLock(rbin.lock);
                    if (rbin.count < BinRetentionCount(rem_pages)) {
                        PageNode* rem =
                            reinterpret_cast<PageNode*>(reinterpret_cast<char*>(node) + size);
                        rem->next = rbin.head;
                        rbin.head = rem;
                        rbin.count++;
                        MarkNonEmpty(rem_pages);
                        parked = true;
                        // Account the tail's bytes while the bin lock is
                        // held: a concurrent exact-size pop of this tail must
                        // not fetch_sub() before our fetch_add() lands, or
                        // the global counter transiently wraps near SIZE_MAX
                        // and PageHeapFree's cap admission
                        // (total + size <= limit) makes garbage decisions.
                        // The lock pairs the list mutation and the counter
                        // update into one critical section; sub/add net to
                        // zero for the move.
                        page_cache_total_bytes.fetch_add(rem_pages * page_size,
                                                         std::memory_order_relaxed);
                        stats::CountPageCacheStore(rem_pages * page_size);
                    }
                    rbin.lock.unlock();
                    if (!parked) {
                        // Retention cap full: the tail never parks, so it
                        // owes no bytes (the whole span's bytes were
                        // subtracted above) - release the pages to the OS.
                        OSMemory::FreePages(reinterpret_cast<char*>(node) + size,
                                            rem_pages * page_size);
                        stats::CountPageCacheBypass();
                    }
                }
                bin.lock.unlock();
                stats::CountPageCacheHit();
                // Same span-base scrub as the exact-bin path above.
                std::memset(node, 0, 256);
                return node;
            }
            MarkMaybeEmpty(p); // stale hint
            bin.lock.unlock();
            p = FirstNonEmptyAbove(p);
        }
    }
    return OSMemory::AllocatePages(size);
}

void PageHeapFree(void* ptr, std::size_t size) {
    const std::size_t page_size = OSMemory::GetPageSize();
#if FASTALLOC_DEBUG_ENABLED
    if (FAST_UNLIKELY(size == 0 || (size % page_size) != 0)) {
        ViolationInfo info{};
        info.kind = Violation::InternalInvariant;
        info.where = "PageHeapFree: size is not page-aligned";
        info.caller = FAST_RETURN_ADDRESS();
        ReportViolation(info);
    }
#endif
    std::size_t pages = size / page_size;
    if (pages > 0 && pages < page_bins_.size()) {
        auto& bin = page_bins_[pages];
        // Global high-water mark: never let the whole cache exceed the cap
        // because of this insertion.
        // Admission must decide against the counter's actual value: a
        // fetch_add-then-roll-back scheme lets concurrent inserters each
        // observe total <= limit from their own post-add snapshot and
        // collectively overshoot the cap (bounded by threads x span), and
        // its rollback window publishes inflated totals to every
        // concurrent admission check. CAS admission avoids both.
        std::size_t total = page_cache_total_bytes.load(std::memory_order_relaxed);
        bool admitted = false;
        while (total + size <= PageCacheTotalLimit()) {
            if (page_cache_total_bytes.compare_exchange_weak(total, total + size,
                                                             std::memory_order_relaxed)) {
                admitted = true;
                break;
            }
        }
        if (admitted) {
            AcquireBinLock(bin.lock);
            if (bin.count < BinRetentionCount(pages)) {
                PageNode* node = static_cast<PageNode*>(ptr);
                node->next = bin.head;
                bin.head = node;
                bin.count++;
                MarkNonEmpty(pages);
                bin.lock.unlock();
                stats::CountPageCacheStore(size);
                return;
            }
            bin.lock.unlock();
            // Retention cap full: undo the admission.
            page_cache_total_bytes.fetch_sub(size, std::memory_order_relaxed);
        }
        // This span never parked any bytes (either the global cap rejected
        // it or the per-bin retention cap was full), so only the eviction
        // counter moves - never subtract bytes that were never stored.
        stats::CountPageCacheBypass();
    }
    OSMemory::FreePages(ptr, size);
}

std::size_t PurgePageCacheLocked() {
    std::size_t released = 0;
    const std::size_t page_size = OSMemory::GetPageSize();
    for (std::size_t p = 1; p < page_bins_.size(); ++p) {
        auto& bin = page_bins_[p];
        AcquireBinLock(bin.lock);
        PageNode* node = bin.head;
        bin.head = nullptr;
        std::size_t detached = bin.count;
        bin.count = 0;
        MarkMaybeEmpty(p);
        // Account the detached spans while the bin lock is still held, so
        // concurrent PageHeapFree admission decisions never count already-
        // detached spans as retained budget. The munmap itself stays
        // outside the bin lock.
        if (detached > 0) {
            page_cache_total_bytes.fetch_sub(detached * p * page_size, std::memory_order_relaxed);
        }
        bin.lock.unlock();
        while (node) {
            PageNode* next = node->next;
            std::size_t span_size = p * page_size;
            OSMemory::FreePages(node, span_size);
            stats::CountPageCacheEvict(span_size);
            released += span_size;
            node = next;
        }
    }
    return released;
}

} // namespace

// ---------------------------------------------------------------------------
// Singleton
//
// The instance uses placement new into static storage and is intentionally
// not destroyed at exit. This avoids destruction-order issues with late
// thread-local destructors and removes heap allocations during bootstrap.
// ---------------------------------------------------------------------------
GlobalHeap& GlobalHeap::GetInstance() {
    alignas(GlobalHeap) static unsigned char storage[sizeof(GlobalHeap)];
    static GlobalHeap* instance = ::new (static_cast<void*>(storage)) GlobalHeap();
    return *instance;
}

GlobalHeap::GlobalHeap() : next_arena_(0) {
    // Mark shutdown at process exit so TLSCache destructors skip
    // reflushing memory into the global heap.
    std::atexit(
        []() { GlobalHeap::GetInstance().shutting_down_.store(true, std::memory_order_release); });
}

bool GlobalHeap::ShouldFailAllocationForTest() {
    int left = g_oom_fail_countdown.load(std::memory_order_relaxed);
    while (left > 0) {
        if (g_oom_fail_countdown.compare_exchange_weak(left, left - 1, std::memory_order_relaxed)) {
            return true;
        }
    }
    return false;
}

// ---------------------------------------------------------------------------
// Test hooks (declared in tests/test_hooks.h). External linkage,
// defined here next to the state they touch. Zero cost when unused.
// ---------------------------------------------------------------------------
void FastAllocTestSetOOMCountdown(int n) {
    g_oom_fail_countdown.store(n, std::memory_order_relaxed);
}
int FastAllocTestGetOOMCountdown() {
    return g_oom_fail_countdown.load(std::memory_order_relaxed);
}
std::size_t FastAllocTestPageCacheBytes() {
    return page_cache_total_bytes.load(std::memory_order_relaxed);
}
std::size_t FastAllocTestPurgePageCache() {
    return GlobalHeap::GetInstance().PurgePageCache();
}

static void PushSlab(Slab*& head, Slab* slab) {
    slab->next = head;
    slab->prev = nullptr;
    if (head)
        head->prev = slab;
    head = slab;
}

static void RemoveSlab(Slab*& head, Slab* slab) {
    if (slab->prev)
        slab->prev->next = slab->next;
    else
        head = slab->next;
    if (slab->next)
        slab->next->prev = slab->prev;
    slab->next = nullptr;
    slab->prev = nullptr;
}

// Returns one validated block to its slab and maintains the slab lists:
// full -> partial on the first returned block, partial -> released (to the
// page cache) when the slab runs empty. Caller holds the arena's class lock.
void GlobalHeap::ReturnBlockToSlab(Arena& arena, std::size_t class_index,
                                          FreeBlock* node) {
    Slab* slab = node->slab;
    const bool was_full = slab->IsFull();
    slab->Deallocate(node);
    if (was_full) {
        RemoveSlab(arena.full_slabs_[class_index], slab);
        PushSlab(arena.partial_slabs_[class_index], slab);
    }
    if (slab->IsEmpty()) {
        RemoveSlab(arena.partial_slabs_[class_index], slab);
        std::size_t freed_size = slab->memory_size; // capture BEFORE unmap
        PageHeapFree(slab, freed_size);
        stats::CountOsFree(freed_size);
    }
}

Slab* GlobalHeap::AllocateNewSlab(std::size_t class_index, uint32_t arena_index) {
    std::size_t block_size = ClassIndexToSize(class_index);
    std::size_t target_blocks = 256;
    if (block_size >= 1024)
        target_blocks = 128;
    if (block_size >= 4096)
        target_blocks = 32;

    std::size_t target_size = block_size * target_blocks;
    if (target_size < 65536)
        target_size = 65536;
    if (target_size > 2 * 1024 * 1024)
        target_size = 2 * 1024 * 1024;

    std::size_t page_size = OSMemory::GetPageSize();
    std::size_t memory_size = (target_size + page_size - 1) & ~(page_size - 1);

    // OOM injection seam (tests only; zero cost otherwise: one relaxed load).
    if (FAST_UNLIKELY(ShouldFailAllocationForTest())) {
        return nullptr;
    }

    void* memory = PageHeapAllocate(memory_size);
    if (!memory)
        return nullptr;

    stats::CountOsAlloc(memory_size);

    Slab* slab = Slab::Create(memory, memory_size, block_size, arena_index);
    if (FAST_UNLIKELY(!slab)) {
        // Slab::Create rejected the geometry (should not happen with our
        // call sites, but be robust): give the span back.
        PageHeapFree(memory, memory_size);
        stats::CountOsFree(memory_size);
        return nullptr;
    }
#if FASTALLOC_LOGGING_ENABLED
    LogEvent(LogLevel::Debug, "slab-create", "slab=%p size=%zu class=%zu arena=%u", (void*)slab,
             memory_size, class_index, arena_index);
#endif
    return slab;
}

// Process a popped single-arena single-class pending list into its slabs.
// Returns memory, moves full->partial, frees empty slabs. Also the fallback
// for over-long pending lists (which keeps the queues short and the slab
// free lists warm with recently-faulted blocks).
namespace {

// Freelist link validation: validates a link before dereferencing.
// Freelist links reside in the user area of free blocks (FreeBlock::next).
// A link that fails the plausibility check (inside the allocator's address
// range, 16-aligned) is treated as the end of the list and dropped to
// prevent corrupt traversals.
inline bool WalkLinkPlausible(FreeBlock* node, const char* where, std::size_t class_index) {
    if (node == nullptr)
        return true; // list end: fine
    if (IsPlausibleHeapPtr(node))
        return true;
    ReportWildFreelistLink(where, class_index, reinterpret_cast<std::uintptr_t>(node));
    return false;
}

// Slab pointer validation: a block is returned through the slab its header
// names, so that header has to describe the block as one of its own
// (BlockSlabProblem). Outside debug builds a block that fails is dropped,
// with a report; debug builds stop with a violation.
inline bool BlockSlabUsable(const FreeBlock* node, const char* where) {
    const char* problem = BlockSlabProblem(node, GlobalHeap::NUM_ARENAS);
    if (FAST_LIKELY(problem == nullptr)) {
        return true;
    }
#if FASTALLOC_DEBUG_ENABLED
    // Readable while the violation handler runs; the handler does not return.
    char site[160];
    std::snprintf(site, sizeof(site), "%s: block %p names %p as its slab, but %s", where,
                  static_cast<const void*>(node), static_cast<const void*>(node->slab), problem);
    ViolationInfo info{};
    info.kind = NamesNoSlab(node) ? Violation::BadSlabMagic : Violation::BadBlockHeader;
    info.ptr = const_cast<FreeBlock*>(node);
    info.size = 0;
    info.where = site;
    info.caller = FAST_RETURN_ADDRESS();
    info.has_record = 0;
    ReportViolation(info);
#else
    ReportForeignSlab(where, node, node->slab, problem);
    return false;
#endif
}

} // namespace

void GlobalHeap::ProcessPendingListLocked(uint32_t arena_index, std::size_t class_index,
                                          FreeBlock* pending) {
    if (!pending)
        return;
    Arena& arena = arenas_[arena_index];
    while (pending) {
        // A link that cannot be read ends the list here: nothing behind it
        // is reachable. A block whose header cannot be trusted is dropped on
        // its own; the blocks behind it are not implicated.
        if (FAST_UNLIKELY(!WalkLinkPlausible(pending, "ProcessPendingList", class_index))) {
            return;
        }
        FreeBlock* next = pending->next;
        if (FAST_UNLIKELY(!WalkLinkPlausible(next, "ProcessPendingList(next)", class_index))) {
            next = nullptr;
        }
        if (FAST_LIKELY(BlockSlabUsable(pending, "ProcessPendingList(slab)"))) {
            ReturnBlockToSlab(arena, class_index, pending);
        }
        pending = next;
    }
}

void GlobalHeap::DrainPendingReturns(uint32_t arena_index, std::size_t class_index) {
    Arena& arena = arenas_[arena_index];
    if (arena.pending_returns_[class_index].head.load(std::memory_order_relaxed) == nullptr)
        return;
    FreeBlock* pending =
        arena.pending_returns_[class_index].head.exchange(nullptr, std::memory_order_acquire);
    if (!pending)
        return;
    // The queue is now empty: a steal hinted here would waste a try-lock.
    steal_hint_[class_index].fetch_and(~(1u << arena_index), std::memory_order_relaxed);
    ProcessPendingListLocked(arena_index, class_index, pending);
}

void* GlobalHeap::AllocateBlock(std::size_t class_index, uint32_t arena_index) {
    Arena& arena = arenas_[arena_index];
    void* ptr = nullptr;

    {
        ScopedSpinLock lock(arena.class_locks_[class_index]);
        DrainPendingReturns(arena_index, class_index);

        Slab* slab = arena.partial_slabs_[class_index];
        if (slab) {
            ptr = slab->Allocate();
            if (slab->IsFull()) {
                RemoveSlab(arena.partial_slabs_[class_index], slab);
                PushSlab(arena.full_slabs_[class_index], slab);
            }
        } else {
            Slab* new_slab = AllocateNewSlab(class_index, arena_index);
            if (new_slab) {
                PushSlab(arena.partial_slabs_[class_index], new_slab);
                ptr = new_slab->Allocate();
                if (new_slab->IsFull()) {
                    RemoveSlab(arena.partial_slabs_[class_index], new_slab);
                    PushSlab(arena.full_slabs_[class_index], new_slab);
                }
            }
        }
    }

    return ptr;
}

FreeBlock* GlobalHeap::ExtractBlocksFromSlab(Slab* slab, std::size_t class_index,
                                             std::size_t target_count, std::size_t& actual_count,
                                             uint32_t arena_index) {
    FreeBlock* head = nullptr;
    FreeBlock* tail = nullptr;

    while (actual_count < target_count && !slab->IsFull()) {
        FreeBlock* block = static_cast<FreeBlock*>(slab->Allocate());
        if (FAST_UNLIKELY(!block || !IsPlausibleHeapPtr(block))) {
            // Stop extraction if slab returns null or an implausible address,
            // returning only valid extracted blocks to the caller.
            if (block) {
                ReportWildFreelistLink("ExtractBlocksFromSlab", class_index,
                                       reinterpret_cast<std::uintptr_t>(block));
            }
            break;
        }
        if (!head) {
            head = block;
            tail = block;
        } else {
            tail->next = block;
            tail = block;
        }
        actual_count++;
    }

    if (slab->IsFull()) {
        RemoveSlab(arenas_[arena_index].partial_slabs_[class_index], slab);
        PushSlab(arenas_[arena_index].full_slabs_[class_index], slab);
    }

    if (tail)
        tail->next = nullptr;
    return head;
}

FreeBlock* GlobalHeap::AllocateBatch(std::size_t class_index, std::size_t target_count,
                                     std::size_t& actual_count, uint32_t arena_index) {
    actual_count = 0;
    Arena& arena = arenas_[arena_index];
    FreeBlock* result = nullptr;

    constexpr std::size_t kFeedMaxList = 64; // bounded pending-walk threshold

    {
        ScopedSpinLock lock(arena.class_locks_[class_index]);

        // ------------------------------------------------------------------
        // 1) Direct-feed from this arena's pending queue.
        //
        // Blocks parked in pending (thread-exit defers / contended flushes)
        // are already free, single-class, single-arena: feed them straight
        // to the caller with zero slab work. Short remainders are re-parked
        // (bounded walk); OVER-LONG remainders are drained into the slabs
        // instead, which (a) keeps every pending queue O(64) and (b) puts
        // recently-faulted WARM blocks back on the slab free list, so the
        // extraction path below stops carving virgin (page-faulting) space.
        // ------------------------------------------------------------------
        PendingList& pl = arena.pending_returns_[class_index];
        FreeBlock* pending = pl.head.exchange(nullptr, std::memory_order_acquire);
        if (pending) {
            // Validate popped pending head before dereferencing; reject invalid
            // pointers to prevent traversing corrupted queues.
            if (FAST_UNLIKELY(!IsPlausibleHeapPtr(pending))) {
                ReportWildFreelistLink("AllocateBatch(pending head)", class_index,
                                       reinterpret_cast<std::uintptr_t>(pending));
                pending = nullptr;
            }
        }
        if (pending) {
            FreeBlock* split = pending;
            std::size_t taken = 1;
            while (taken < target_count && split->next) {
                // Validate link before chasing it to ensure list integrity.
                FreeBlock* nxt = split->next;
                if (FAST_UNLIKELY(!IsPlausibleHeapPtr(nxt))) {
                    ReportWildFreelistLink("AllocateBatch(feed walk)", class_index,
                                           reinterpret_cast<std::uintptr_t>(nxt));
                    break;
                }
                split = nxt;
                ++taken;
            }
            FreeBlock* rest_head = split->next;
            if (FAST_UNLIKELY(rest_head != nullptr && !IsPlausibleHeapPtr(rest_head))) {
                rest_head = nullptr; // wild tail: cut here, drop the rest
            }
            split->next = nullptr;
            result = pending;
            actual_count = taken;
            if (rest_head) {
                // Measure the remainder with a hard cap.
                FreeBlock* tail = rest_head;
                std::size_t len = 1;
                while (tail->next && len < kFeedMaxList) {
                    if (FAST_UNLIKELY(!IsPlausibleHeapPtr(tail->next))) {
                        ReportWildFreelistLink("AllocateBatch(remainder walk)", class_index,
                                               reinterpret_cast<std::uintptr_t>(tail->next));
                        break;
                    }
                    tail = tail->next;
                    ++len;
                }
                if (tail->next == nullptr) {
                    // Short: re-park via the lock-free CAS protocol.
                    FreeBlock* old_head = pl.head.load(std::memory_order_relaxed);
                    do {
                        tail->next = old_head;
                    } while (!pl.head.compare_exchange_weak(
                        old_head, rest_head, std::memory_order_release, std::memory_order_relaxed));
                    steal_hint_[class_index].fetch_or(1u << arena_index,
                                                      std::memory_order_relaxed);
                } else {
                    // Over-long: drain into the slabs (warm free lists).
                    ProcessPendingListLocked(arena_index, class_index, rest_head);
                }
            }
        }

        // ------------------------------------------------------------------
        // 2) Cross-arena steal. Arena assignment rotates round-robin, so the
        // next owner of arena A appears 16 spawns later; with random class
        // sets the LOCAL pending queue for a class is often empty while
        // another arena holds a stock of freed blocks for it. Without the
        // steal, ~half of all first-misses carve virgin slab pages (first-
        // touch faults ~1.5-3 us each on this VM). A single try-lock per
        // foreign arena cannot deadlock (never retried while holding A).
        //
        // A partial local pending feed (taken > 0 but < target) already
        // satisfies this refill: the blocks are in hand and the next miss
        // will pop whatever the queue holds by then. Running the steal for
        // the last few blocks would scan up to 15 foreign arenas under
        // try-locks per miss - the measured cost driver of short-lived
        // thread churn (every first miss of every spawned thread). Only a
        // local queue that gave NOTHING steals.
        // ------------------------------------------------------------------
        if (actual_count == 0) {
            // Steal hint: one word per class, bit i set when arena i's
            // pending queue for this class may hold blocks. Pushes set the
            // bit; a steal that finds the queue empty clears it (the next
            // push re-sets it). A stale set bit costs one wasted try-lock;
            // a stale clear bit costs one fallback to slab extraction.
            const std::uint32_t hint =
                steal_hint_[class_index].load(std::memory_order_relaxed);
            for (uint32_t bit = 1; bit < NUM_ARENAS && actual_count < target_count; ++bit) {
                const uint32_t off = (bit) % NUM_ARENAS;
                const std::uint32_t a2 = (arena_index + off) % NUM_ARENAS;
                if (!(hint & (1u << a2)))
                    continue; // hinted empty
                auto& lk = arenas_[a2].class_locks_[class_index];
                if (!lk.try_lock())
                    continue; // busy: skip
                PendingList& pl2 = arenas_[a2].pending_returns_[class_index];
                FreeBlock* p2 = pl2.head.exchange(nullptr, std::memory_order_acquire);
                if (FAST_UNLIKELY(!p2)) {
                    // Queue drained by someone else: clear the stale hint.
                    const std::uint32_t mask = ~(1u << a2);
                    steal_hint_[class_index].fetch_and(mask, std::memory_order_relaxed);
                    lk.unlock();
                    continue;
                }
                if (FAST_UNLIKELY(!IsPlausibleHeapPtr(p2))) {
                    ReportWildFreelistLink("AllocateBatch(steal head)", class_index,
                                           reinterpret_cast<std::uintptr_t>(p2));
                    lk.unlock();
                    continue;
                }
                {
                    FreeBlock* split2 = p2;
                    std::size_t taken2 = 1;
                    while (actual_count + taken2 < target_count && split2->next) {
                        FreeBlock* nxt2 = split2->next;
                        if (FAST_UNLIKELY(!IsPlausibleHeapPtr(nxt2))) {
                            ReportWildFreelistLink("AllocateBatch(steal walk)", class_index,
                                                   reinterpret_cast<std::uintptr_t>(nxt2));
                            break;
                        }
                        split2 = nxt2;
                        ++taken2;
                    }
                    FreeBlock* rest2 = split2->next;
                    if (FAST_UNLIKELY(rest2 != nullptr && !IsPlausibleHeapPtr(rest2))) {
                        rest2 = nullptr; // wild tail: cut, drop the rest
                    }
                    split2->next = nullptr;
                    // Append the stolen batch to the result (result is short).
                    if (!result) {
                        result = p2;
                        actual_count = taken2;
                    } else {
                        FreeBlock* tailr = result;
                        while (tailr->next) {
                            if (FAST_UNLIKELY(!IsPlausibleHeapPtr(tailr->next))) {
                                ReportWildFreelistLink(
                                    "AllocateBatch(append walk)", class_index,
                                    reinterpret_cast<std::uintptr_t>(tailr->next));
                                break;
                            }
                            tailr = tailr->next;
                        }
                        // If the append walk stopped on an invalid link, cut
                        // the result there and append the stolen batch after
                        // the cut.
                        tailr->next = p2;
                        actual_count += taken2;
                    }
                    if (rest2) {
                        ProcessPendingListLocked(a2, class_index, rest2);
                    }
                }
                lk.unlock();
            }
        }

        // ------------------------------------------------------------------
        // 3) Slab extraction: warm freelist blocks first (returned by the
        // drain above), virgin carving only as the last resort.
        //
        // Partial slabs are tried in turn: one whose free list could not be
        // trusted yields nothing (see Slab::Allocate) and must not turn this
        // refill into a failure while other slabs, or virgin memory, are
        // available. A slab that stays at the head of the list without
        // yielding ends the pass: trying it again cannot end differently.
        // ------------------------------------------------------------------
        if (!result) {
            while (!result) {
                Slab* slab = arena.partial_slabs_[class_index];
                if (!slab)
                    break;
                result = ExtractBlocksFromSlab(slab, class_index, target_count, actual_count,
                                               arena_index);
                if (!result && arena.partial_slabs_[class_index] == slab)
                    break;
            }
            if (!result) {
                Slab* new_slab = AllocateNewSlab(class_index, arena_index);
                if (new_slab) {
                    PushSlab(arena.partial_slabs_[class_index], new_slab);
                    result = ExtractBlocksFromSlab(new_slab, class_index, target_count,
                                                   actual_count, arena_index);
                }
            }
        }
    }

    return result;
}

void GlobalHeap::DeallocateBlock(Slab* slab, void* ptr) {
    (void)slab;
    FreeBlock* block = static_cast<FreeBlock*>(ptr);
    // Validate block address and slab metadata before modifying block fields.
    if (FAST_UNLIKELY(!IsPlausibleHeapPtr(block) ||
                      !BlockSlabUsable(block, "GlobalHeap::DeallocateBlock(slab)"))) {
        return;
    }
    block->next = nullptr;
    DeallocateBatchClass(block->class_index, block);
}

// ---------------------------------------------------------------------------
// Single-class batch return (TLS overflow flush) and lock-free deferred
// return (thread exit).
//
// Both share the arena split: blocks in one TLS bin usually belong to the
// owning thread's arena, but cross-thread frees can mix arenas in, so the
// split is per-block via each block's own slab. Only a 16-entry stack table
// is touched - the 512-entry per-class tables of the general path are
// unnecessary because the class is known.
// ---------------------------------------------------------------------------
void GlobalHeap::SplitListByArena(FreeBlock* head, FreeBlock** heads, FreeBlock** tails) {
    for (uint32_t i = 0; i < NUM_ARENAS; ++i) {
        heads[i] = nullptr;
        tails[i] = nullptr;
    }
    while (head) {
        // A link that cannot be read ends the list here: nothing behind it
        // is reachable. A block whose header cannot be trusted is dropped on
        // its own; the blocks behind it are not implicated.
        if (FAST_UNLIKELY(!WalkLinkPlausible(head, "SplitListByArena", 0))) {
            return;
        }
        FreeBlock* next = head->next;
        if (FAST_UNLIKELY(!WalkLinkPlausible(next, "SplitListByArena(next)", 0))) {
            next = nullptr;
        }
        if (FAST_UNLIKELY(!BlockSlabUsable(head, "SplitListByArena(slab)"))) {
            head = next;
            continue;
        }
        uint32_t arena_index = head->slab->arena_index;
        if (!heads[arena_index]) {
            heads[arena_index] = head;
            tails[arena_index] = head;
        } else {
            tails[arena_index]->next = head;
            tails[arena_index] = head;
        }
        head->next = nullptr;
        head = next;
    }
}

void GlobalHeap::DeferBinToPending(std::size_t class_index, FreeBlock* head) {
    if (!head)
        return;
    FreeBlock* heads[NUM_ARENAS];
    FreeBlock* tails[NUM_ARENAS];
    SplitListByArena(head, heads, tails);

    for (uint32_t i = 0; i < NUM_ARENAS; ++i) {
        FreeBlock* list = heads[i];
        if (!list)
            continue;
        FreeBlock* tail = tails[i];
        // Lock-free MPSC hand-off (same protocol as the contended path of
        // DeallocateBatch; established by the TSan soak evidence).
        PendingList& pl = arenas_[i].pending_returns_[class_index];
        FreeBlock* old_head = pl.head.load(std::memory_order_relaxed);
        do {
            tail->next = old_head;
        } while (!pl.head.compare_exchange_weak(old_head, list, std::memory_order_release,
                                                std::memory_order_relaxed));
        steal_hint_[class_index].fetch_or(1u << i, std::memory_order_relaxed);
        stats::CountPendingPush();
    }
}

void GlobalHeap::DeallocateBatchClass(std::size_t class_index, FreeBlock* head) {
    if (!head)
        return;

    // Fast path (the dominant one): every block of one TLS bin usually
    // belongs to a single arena - the owning thread's - because the bin was
    // filled by this thread's refills. Read the first block's arena, take
    // that arena's class lock once, and validate + return every block to its
    // slab in ONE walk. Blocks that name a foreign arena (cross-thread frees
    // parked in this bin) are collected into per-arena runs and routed by
    // the general logic afterwards. This replaces the previous three passes
    // (bin split-walk, arena-split walk, locked processing walk) with two.
    if (FAST_LIKELY(IsPlausibleHeapPtr(head->slab))) {
        const uint32_t home = head->slab->arena_index;
        if (FAST_LIKELY(home < NUM_ARENAS) &&
            arenas_[home].class_locks_[class_index].try_lock()) {
            FreeBlock* foreign_heads[NUM_ARENAS] = {};
            FreeBlock* foreign_tails[NUM_ARENAS] = {};
            FreeBlock* curr = head;
            while (curr) {
                if (FAST_UNLIKELY(!WalkLinkPlausible(curr, "DeallocateBatchClass", class_index))) {
                    curr = nullptr;
                    break;
                }
                FreeBlock* next = curr->next;
                if (FAST_UNLIKELY(!WalkLinkPlausible(next, "DeallocateBatchClass(next)",
                                                     class_index))) {
                    next = nullptr;
                }
                if (FAST_LIKELY(BlockSlabUsable(curr, "DeallocateBatchClass(slab)"))) {
                    const uint32_t arena_index = curr->slab->arena_index;
                    if (FAST_LIKELY(arena_index == home)) {
                        ReturnBlockToSlab(arenas_[home], class_index, curr);
                    } else if (FAST_LIKELY(arena_index < NUM_ARENAS)) {
                        // Seal the run: curr->next must not keep pointing
                        // into the original (mixed) list - the traversal
                        // continues through the saved 'next', and the run's
                        // consumer walks ->next to its end.
                        curr->next = nullptr;
                        if (!foreign_heads[arena_index]) {
                            foreign_heads[arena_index] = curr;
                        } else {
                            foreign_tails[arena_index]->next = curr;
                        }
                        foreign_tails[arena_index] = curr;
                    } // else: dropped (BlockSlabUsable already reported)
                }
                curr = next;
            }
            DrainPendingReturns(home, class_index);
            arenas_[home].class_locks_[class_index].unlock();

            // Foreign-arena runs: exactly the general path's per-arena
            // routing (try process under the owner's lock, else park on its
            // pending queue).
            for (uint32_t i = 0; i < NUM_ARENAS; ++i) {
                FreeBlock* list = foreign_heads[i];
                if (!list)
                    continue;
                Arena& arena = arenas_[i];
                if (!arena.class_locks_[class_index].try_lock()) {
                    FreeBlock* tail = foreign_tails[i];
                    PendingList& pl = arena.pending_returns_[class_index];
                    FreeBlock* old_head = pl.head.load(std::memory_order_relaxed);
                    do {
                        tail->next = old_head;
                    } while (!pl.head.compare_exchange_weak(old_head, list,
                                                            std::memory_order_release,
                                                            std::memory_order_relaxed));
                    steal_hint_[class_index].fetch_or(1u << i, std::memory_order_relaxed);
                    stats::CountPendingPush();
                } else {
                    ProcessBatchLocked(i, class_index, list);
                    arena.class_locks_[class_index].unlock();
                }
            }
            return;
        }
    }

    // General path (lock contended, or the first header is not readable):
    // split by arena first, then route each arena's list.
    FreeBlock* heads[NUM_ARENAS];
    FreeBlock* tails[NUM_ARENAS];
    SplitListByArena(head, heads, tails);

    for (uint32_t i = 0; i < NUM_ARENAS; ++i) {
        FreeBlock* list = heads[i];
        if (!list)
            continue;
        Arena& arena = arenas_[i];

        if (!arena.class_locks_[class_index].try_lock()) {
            // Contended: lock-free MPSC hand-off.
            FreeBlock* tail = tails[i];
            PendingList& pl = arena.pending_returns_[class_index];
            FreeBlock* old_head = pl.head.load(std::memory_order_relaxed);
            do {
                tail->next = old_head;
            } while (!pl.head.compare_exchange_weak(old_head, list, std::memory_order_release,
                                                    std::memory_order_relaxed));
            steal_hint_[class_index].fetch_or(1u << i, std::memory_order_relaxed);
            stats::CountPendingPush();
        } else {
            ProcessBatchLocked(i, class_index, list);
            arena.class_locks_[class_index].unlock();
        }
    }
}

// ---------------------------------------------------------------------------
// DeallocateBatch
//
// The incoming list is split by (arena, class) using each block's own slab
// metadata. Routing tables are stack-resident (NUM_ARENAS * 2 pointers)
// plus a per-arena 512-entry bucket pass without heap allocation.
// ---------------------------------------------------------------------------
void GlobalHeap::ProcessBatchLocked(uint32_t arena_index, std::size_t class_index,
                                    FreeBlock* list) {
    Arena& arena = arenas_[arena_index];
    FreeBlock* curr = list;
    while (curr) {
        // A link that cannot be read ends the list here: nothing behind it
        // is reachable. A block whose header cannot be trusted is dropped on
        // its own; the blocks behind it are not implicated.
        if (FAST_UNLIKELY(!WalkLinkPlausible(curr, "ProcessBatchLocked", class_index))) {
            return;
        }
        FreeBlock* next = curr->next;
        if (FAST_UNLIKELY(!WalkLinkPlausible(next, "ProcessBatchLocked(next)", class_index))) {
            next = nullptr;
        }
        if (FAST_LIKELY(BlockSlabUsable(curr, "ProcessBatchLocked(slab)"))) {
            ReturnBlockToSlab(arena, class_index, curr);
        }
        curr = next;
    }
    DrainPendingReturns(arena_index, class_index);
}

void GlobalHeap::DeallocateBatch(FreeBlock* head) {
    if (!head)
        return;

    // Phase 1: split into per-arena lists (stack tables, no allocation).
    std::array<FreeBlock*, NUM_ARENAS> arena_heads{};
    std::array<FreeBlock*, NUM_ARENAS> arena_tails{};

    while (head) {
        // Validate node and slab metadata before dereferencing head->slab->arena_index.
        if (FAST_UNLIKELY(!WalkLinkPlausible(head, "DeallocateBatch", 0) ||
                          !BlockSlabUsable(head, "DeallocateBatch(slab)"))) {
            return;
        }
        FreeBlock* next = head->next;
        if (FAST_UNLIKELY(!WalkLinkPlausible(next, "DeallocateBatch(next)", 0))) {
            next = nullptr;
        }
        uint32_t arena_index = head->slab->arena_index;

        if (!arena_heads[arena_index]) {
            arena_heads[arena_index] = head;
            arena_tails[arena_index] = head;
        } else {
            arena_tails[arena_index]->next = head;
            arena_tails[arena_index] = head;
        }
        head->next = nullptr;
        head = next;
    }

    // Phase 2: within each arena, split by size class using per-block metadata,
    // then push each class run to the pending queue or process directly
    // if the class lock is free.
    for (uint32_t i = 0; i < NUM_ARENAS; ++i) {
        if (!arena_heads[i])
            continue;

        std::array<FreeBlock*, NUM_SIZE_CLASSES> cls_heads{};
        std::array<FreeBlock*, NUM_SIZE_CLASSES> cls_tails{};
        std::array<uint16_t, NUM_SIZE_CLASSES> present_idx{}; // classes seen (pack class list)
        std::size_t present_count = 0;

        FreeBlock* curr = arena_heads[i];
        while (curr) {
            // Validate link and slab metadata before indexing class tables.
            if (FAST_UNLIKELY(!WalkLinkPlausible(curr, "DeallocateBatch(class)", 0) ||
                              !BlockSlabUsable(curr, "DeallocateBatch(class slab)"))) {
                curr = nullptr;
                break;
            }
            FreeBlock* next = curr->next; // save: we rewire curr below
            if (FAST_UNLIKELY(!WalkLinkPlausible(next, "DeallocateBatch(class next)", 0))) {
                next = nullptr;
            }
            std::size_t cls = SizeToClassIndex(curr->slab->block_size);
            if (!cls_heads[cls]) {
                cls_heads[cls] = curr;
                cls_tails[cls] = curr;
                if (present_count < NUM_SIZE_CLASSES) {
                    present_idx[present_count] = static_cast<uint16_t>(cls);
                    ++present_count;
                }
            } else {
                cls_tails[cls]->next = curr;
                cls_tails[cls] = curr;
            }
            curr->next = nullptr;
            curr = next;
        }

        for (std::size_t pi = 0; pi < present_count; ++pi) {
            std::size_t class_index = present_idx[pi];
            FreeBlock* list = cls_heads[class_index];
            Arena& arena = arenas_[i];

            if (!arena.class_locks_[class_index].try_lock()) {
                // Contended: lock-free MPSC handoff (unchanged protocol).
                FreeBlock* tail = cls_tails[class_index];
                FreeBlock* old_head =
                    arena.pending_returns_[class_index].head.load(std::memory_order_relaxed);
                do {
                    tail->next = old_head;
                } while (!arena.pending_returns_[class_index].head.compare_exchange_weak(
                    old_head, list, std::memory_order_release, std::memory_order_relaxed));
                stats::CountPendingPush();
            } else {
                ProcessBatchLocked(i, class_index, list);
                arena.class_locks_[class_index].unlock();
            }
        }
    }
}

void* GlobalHeap::AllocateLarge(std::size_t size) {
    std::size_t page_size = OSMemory::GetPageSize();
    std::size_t alloc_size = (size + page_size - 1) & ~(page_size - 1);
    if (FAST_UNLIKELY(ShouldFailAllocationForTest()))
        return nullptr;
    void* p = PageHeapAllocate(alloc_size);
    if (p) {
        stats::CountOsAlloc(alloc_size);
#if FASTALLOC_DEBUG_ENABLED
        // A page-cache span may have previously served as a SLAB: its first
        // and last pages then carry slab/block metadata (pointers, counts,
        // free-list links), which the large-allocation reuse check would
        // misread as a use-after-free write. Pre-fill the sampled windows
        // with the FRESH pattern so the check stays exact for user data.
        // (Spans served from the thread-local large cache were poisoned at
        // free time and do not take this path.)
        {
            unsigned char* base = static_cast<unsigned char*>(p);
            std::size_t window = alloc_size < 1024 ? alloc_size : 1024;
            std::memset(base, debug::FRESH, window);
            std::memset(base + alloc_size - window, debug::FRESH, window);
        }
#endif
    }
    return p;
}

void GlobalHeap::DeallocateLarge(void* ptr, std::size_t size) {
    std::size_t page_size = OSMemory::GetPageSize();
    std::size_t alloc_size = (size + page_size - 1) & ~(page_size - 1);
    PageHeapFree(ptr, alloc_size);
    stats::CountOsFree(alloc_size);
}

std::size_t GlobalHeap::PurgePageCache() {
    // Step 1: drain every pending-return queue first. Deferred (lock-free)
    // hand-offs park freed blocks without doing slab work; if nobody ever
    // refills those classes again the blocks - and the slabs they came
    // from, which cannot empty while the blocks are "out" - stay resident.
    // Draining here returns them to the slabs, so the slabs it empties
    // reach the page cache and step 2 releases them.
    for (uint32_t a = 0; a < NUM_ARENAS; ++a) {
        Arena& arena = arenas_[a];
        for (std::size_t c = 0; c < NUM_SIZE_CLASSES; ++c) {
            ScopedSpinLock lock(arena.class_locks_[c]);
            DrainPendingReturns(a, c);
        }
    }
    // Step 2: return every span of the global page cache to the OS. Blocks
    // and large spans parked in thread caches are not touched; that is
    // fast_alloc_purge_thread_cache(), for the calling thread only.
    std::size_t released = PurgePageCacheLocked();
    // Step 3: pooled spans released above (and by cache-rejected frees
    // since the last purge) decommit through deferred, range-merged
    // MADV_DONTNEED; a purge must return those pages in this same call.
    OSMemory::FlushPendingReleases();
    return released;
}

// ===========================================================================
// Pointer-array diagnostic scan (see fast_alloc.h).
// Reads head arrays across arena slab lists, pending queues, and page bins.
// Performs read-only inspections without foreign dereferences.
// ===========================================================================
std::size_t GlobalHeap::AuditPointers(const void* lo, const void* hi) {
    const std::uintptr_t low = reinterpret_cast<std::uintptr_t>(lo);
    const std::uintptr_t high = reinterpret_cast<std::uintptr_t>(hi);
    std::size_t hits = 0;
    for (uint32_t a = 0; a < NUM_ARENAS; ++a) {
        Arena& arena = arenas_[a];
        for (std::size_t c = 0; c < NUM_SIZE_CLASSES; ++c) {
            const Slab* partial = arena.partial_slabs_[c];
            if (reinterpret_cast<std::uintptr_t>(partial) >= low &&
                reinterpret_cast<std::uintptr_t>(partial) < high) {
                std::fprintf(
                    stderr,
                    "[fastalloc-audit] arena %u class %zu partial_slabs head=%p -> IN RANGE\n", a,
                    c, const_cast<Slab*>(partial));
                ++hits;
            }
            const Slab* full = arena.full_slabs_[c];
            if (reinterpret_cast<std::uintptr_t>(full) >= low &&
                reinterpret_cast<std::uintptr_t>(full) < high) {
                std::fprintf(
                    stderr, "[fastalloc-audit] arena %u class %zu full_slabs head=%p -> IN RANGE\n",
                    a, c, const_cast<Slab*>(full));
                ++hits;
            }
            const FreeBlock* pending =
                arena.pending_returns_[c].head.load(std::memory_order_relaxed);
            if (reinterpret_cast<std::uintptr_t>(pending) >= low &&
                reinterpret_cast<std::uintptr_t>(pending) < high) {
                std::fprintf(stderr,
                             "[fastalloc-audit] arena %u class %zu pending head=%p -> IN RANGE\n",
                             a, c, static_cast<void*>(const_cast<FreeBlock*>(pending)));
                ++hits;
            }
        }
    }
    for (std::size_t p = 1; p < page_bins_.size(); ++p) {
        const PageNode* node = page_bins_[p].head;
        if (reinterpret_cast<std::uintptr_t>(node) >= low &&
            reinterpret_cast<std::uintptr_t>(node) < high) {
            std::fprintf(stderr, "[fastalloc-audit] page bin %zu head=%p -> IN RANGE\n", p,
                         static_cast<void*>(const_cast<PageNode*>(node)));
            ++hits;
        }
    }
    return hits;
}

} // namespace FastAlloc
