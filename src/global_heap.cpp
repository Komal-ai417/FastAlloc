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
#if FASTALLOC_EXPERIMENT_R05_ENABLED
#include <chrono>
#endif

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
    std::atomic_flag lock = ATOMIC_FLAG_INIT;
    PageNode* head = nullptr; // guarded by 'lock'
    std::size_t count = 0;    // guarded by 'lock'
};

// R03 (page-local sharding): each bin index holds this many PageBins next to
// each other. The default build keeps one (index math folds away: the array
// layout and every code path are the reviewed design, unchanged). An R03
// build addresses bin (pages, shard) as page_bins_[pages * kR03Bins + shard]
// with shard = first_page_number % FASTALLOC_R03_SHARDS (runtime, <= max).
constexpr std::size_t kR03Bins =
#if FASTALLOC_EXPERIMENT_R03_ENABLED
    experiments::kR03MaxShards;
#else
    1;
#endif

// Runtime shard count of this build: 1 in the default build, else the value
// of FASTALLOC_R03_SHARDS (default 4).
inline std::size_t PageShardCount() {
#if FASTALLOC_EXPERIMENT_R03_ENABLED
    return experiments::R03ShardCount().load(std::memory_order_relaxed);
#else
    return 1;
#endif
}
std::array<PageBin, (MAX_CACHED_PAGES + 1) * kR03Bins> page_bins_{};

// Shard of a span: its own first page number modulo the shard count, so
// spans of one region share a shard (locality) and unrelated regions spread
// (contention). 'span' may be any address of the run it belongs to; callers
// pass the run base.
inline std::size_t SpanShard(const void* span, std::size_t page_size) {
#if FASTALLOC_EXPERIMENT_R03_ENABLED
    const std::size_t shards = PageShardCount();
    if (shards <= 1)
        return 0;
    return (reinterpret_cast<std::uintptr_t>(span) / page_size) % shards;
#else
    (void)span;
    (void)page_size;
    return 0;
#endif
}

// The bin that owns a span of 'pages' pages starting at 'span'. Insert path
// (PageHeapFree, split remainder): one lock of the right shard, no scan.
inline PageBin& PageBinFor(std::size_t pages, const void* span, std::size_t page_size) {
    return page_bins_[pages * kR03Bins + SpanShard(span, page_size)];
}
// The s-th shard of bin 'pages'. Default build: s is always 0.
inline PageBin& PageBinShard(std::size_t pages, std::size_t s) {
    return page_bins_[pages * kR03Bins + (s < kR03Bins ? s : 0)];
}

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

void AcquireBinLock(std::atomic_flag& lock) {
    if (lock.test_and_set(std::memory_order_acquire)) {
        int spins = 0;
        while (lock.test_and_set(std::memory_order_acquire)) {
            if (++spins > 64) {
                std::this_thread::yield();
                spins = 0;
            } else {
                FAST_CPU_PAUSE();
            }
        }
    }
}

// R03 pop path: every shard of bin 'pages' in turn until one yields a span.
// Default build: exactly the old single-bin pop (one iteration, shard 0).
// Returns true and sets 'node' when a span was taken; on miss every shard
// was empty, so the caller may clear the per-size hint.
inline bool AllShardsEmptyFrom(std::size_t pages, std::size_t first);

inline bool PageBinPopAny(std::size_t pages, PageNode*& node) {
    const std::size_t shards = PageShardCount();
    for (std::size_t s = 0; s < shards; ++s) {
        PageBin& bin = PageBinShard(pages, s);
        AcquireBinLock(bin.lock);
        if (bin.head) {
            node = bin.head;
            bin.head = node->next;
            bin.count--;
            if (!bin.head && AllShardsEmptyFrom(pages, s + 1))
                MarkMaybeEmpty(pages);
            bin.lock.clear(std::memory_order_release);
            return true;
        }
        bin.lock.clear(std::memory_order_release);
    }
    node = nullptr;
    return false;
}

// Every shard of 'pages' from 'first' up is empty. Called with the s-th
// shard's lock held by PageBinPopAny, so it may not take that lock again
// (the earlier shards were already found empty under their own locks).
// Runs only when a shard just emptied, so the extra lock round-trip is on a
// cold path; every read of a shard we do not hold is under that shard's lock
// (no racy plain reads of guarded fields).
inline bool AllShardsEmptyFrom(std::size_t pages, std::size_t first) {
    const std::size_t shards = PageShardCount();
    for (std::size_t s = first; s < shards; ++s) {
        PageBin& bin = PageBinShard(pages, s);
        AcquireBinLock(bin.lock);
        const bool empty = bin.head == nullptr;
        bin.lock.clear(std::memory_order_release);
        if (!empty)
            return false;
    }
    return true;
}

#if FASTALLOC_EXPERIMENT_R05_ENABLED
// ---------------------------------------------------------------------------
// R05: time-based decay of the span cache.
//
// Every bin is LIFO: its tail holds the spans parked longest ago. A sweep
// releases the oldest floor(cached * elapsed / interval) spans of every bin
// and all of them once a full interval has elapsed. Sweeps run when a
// page-cache insert or miss finds that a quarter interval passed since the
// last sweep (one sweeper at a time, try-flag) and on the explicit test hook,
// which ignores the cadence. The clock is the steady clock, or a manual reading
// a test installed. A clock that went backwards rolls the last-sweep reading
// back and releases nothing.
// ---------------------------------------------------------------------------
std::atomic<std::uint64_t> g_decay_clock_manual{0};
std::atomic<bool> g_decay_clock_manual_mode{false};
std::atomic<std::uint64_t> g_decay_last_sweep{0};
std::atomic<bool> g_decay_sweep_valid{false};
std::atomic_flag g_decay_sweep_flag = ATOMIC_FLAG_INIT;
std::atomic<std::uint64_t> g_decay_sweeps{0};

std::uint64_t DecayClockNow() {
    if (g_decay_clock_manual_mode.load(std::memory_order_relaxed))
        return g_decay_clock_manual.load(std::memory_order_relaxed);
    const std::chrono::steady_clock::duration since =
        std::chrono::steady_clock::now().time_since_epoch();
    return static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(since).count());
}

std::size_t ReleaseDetachedSpans(PageNode* list, std::size_t pages, std::size_t count);

std::size_t SweepDecay(std::uint64_t now) {
    const std::uint64_t interval =
        experiments::R05DecayIntervalNs().load(std::memory_order_relaxed);
    g_decay_sweeps.fetch_add(1, std::memory_order_relaxed);
    if (!g_decay_sweep_valid.load(std::memory_order_relaxed)) {
        g_decay_last_sweep.store(now, std::memory_order_relaxed);
        g_decay_sweep_valid.store(true, std::memory_order_relaxed);
        return 0;
    }
    const std::uint64_t last = g_decay_last_sweep.load(std::memory_order_relaxed);
    g_decay_last_sweep.store(now, std::memory_order_relaxed);
    if (now < last || now == last || interval == 0)
        return 0; // clock regression, zero elapsed or disabled decay
    const std::uint64_t elapsed = now - last;
    const bool all = elapsed >= interval;
    const std::size_t page_size = OSMemory::GetPageSize();
    std::size_t released_bytes = 0;
    // R03: a sweep decays every shard of every bin (each shard keeps its own
    // LIFO; the oldest fraction of each shard leaves). Default build: one
    // shard, exactly the old loop.
    for (std::size_t p = 1; p <= MAX_CACHED_PAGES; ++p) {
        for (std::size_t s = 0; s < PageShardCount(); ++s) {
            auto& bin = PageBinShard(p, s);
            AcquireBinLock(bin.lock);
            PageNode* head = bin.head;
            std::size_t count = bin.count;
            if (!head || count == 0) {
                bin.lock.clear(std::memory_order_release);
                continue;
            }
            std::size_t release_n = count;
            if (!all) {
                const std::uint64_t scaled =
                    (static_cast<std::uint64_t>(count) * elapsed) / interval;
                release_n = scaled < static_cast<std::uint64_t>(count)
                                ? static_cast<std::size_t>(scaled)
                                : count;
            }
            if (release_n == 0) {
                bin.lock.clear(std::memory_order_release);
                continue;
            }
            // The bin is LIFO: reverse, take the oldest 'release_n', restore the
            // remainder to LIFO order.
            bin.head = nullptr;
            bin.count = 0;
            PageNode* reversed = nullptr;
            while (head) {
                PageNode* next = head->next;
                head->next = reversed;
                reversed = head;
                head = next;
            }
            PageNode* released = reversed;
            PageNode* cut = reversed;
            for (std::size_t i = 1; i < release_n; ++i)
                cut = cut->next;
            PageNode* keep = cut->next;
            cut->next = nullptr;
            reversed = nullptr;
            while (keep) {
                PageNode* next = keep->next;
                keep->next = reversed;
                reversed = keep;
                keep = next;
            }
            bin.head = reversed;
            bin.count = count - release_n;
            if (!bin.head)
                MarkMaybeEmpty(p);
            const std::size_t bytes = release_n * p * page_size;
            page_cache_total_bytes.fetch_sub(bytes, std::memory_order_relaxed);
            bin.lock.clear(std::memory_order_release);
            ReleaseDetachedSpans(released, p, release_n);
            released_bytes += bytes;
        }
    }
    return released_bytes;
}

// Amortized sweep: a quarter interval after the last one, at most one
// sweeper at a time. Called from the page-cache insert and miss paths.
void MaybeSweepDecay() {
    const std::uint64_t interval =
        experiments::R05DecayIntervalNs().load(std::memory_order_relaxed);
    if (interval == 0 || page_cache_total_bytes.load(std::memory_order_relaxed) == 0)
        return;
    const std::uint64_t now = DecayClockNow();
    if (!g_decay_sweep_valid.load(std::memory_order_relaxed)) {
        g_decay_last_sweep.store(now, std::memory_order_relaxed);
        g_decay_sweep_valid.store(true, std::memory_order_relaxed);
        return;
    }
    const std::uint64_t last = g_decay_last_sweep.load(std::memory_order_relaxed);
    if (now < last || now - last < interval / experiments::kR05DecaySweepDivisor)
        return;
    if (g_decay_sweep_flag.test_and_set(std::memory_order_acquire))
        return;
    SweepDecay(now);
    g_decay_sweep_flag.clear(std::memory_order_release);
}
#endif

#if FASTALLOC_EXPERIMENT_R01_ENABLED
std::atomic<std::uint64_t> g_r01_high_water{0};
#endif

#if FASTALLOC_EXPERIMENT_R10_ENABLED
// R10 counters: OS release calls made for cached spans, spans they covered,
// and calls the dry-run hook counted without executing.
std::atomic<std::uint64_t> g_r10_calls{0};
std::atomic<std::uint64_t> g_r10_spans{0};
std::atomic<std::uint64_t> g_r10_dry_calls{0};

// 'run_base + run_bytes' is the first byte after the run so far; the next
// span continues it only when both lie in one pool chunk (a run therefore
// never crosses a mapping the pool does not own).
bool ContinuesPoolRun(void* run_base, std::size_t run_bytes, void* next) {
    return reinterpret_cast<std::uintptr_t>(run_base) + run_bytes ==
               reinterpret_cast<std::uintptr_t>(next) &&
           OSMemory::SamePoolChunk(run_base, next);
}
#endif

#if FASTALLOC_EXPERIMENT_R01B_ENABLED
// R01B instrumentation: blocks grouped, groups applied, and the
// blocks that took the classic walk because the run table was full. Defined
// early so both the test hooks and ProcessListGroupedLocked see them.
std::atomic<std::uint64_t> g_r01b_blocks{0};
std::atomic<std::uint64_t> g_r01b_groups{0};
std::atomic<std::uint64_t> g_r01b_fallback{0};
#endif

// Release 'count' cached spans of 'pages' pages each. Default: one OS call
// per span. R10 (merge on, R10MergeEnabled): the list is sorted by address
// and adjacent spans of one pool chunk are released as one run with a single
// call; the dry-run hook walks and counts identically but makes no OS call.
std::size_t ReleaseDetachedSpans(PageNode* list, std::size_t pages, std::size_t count) {
    const std::size_t span_bytes = pages * OSMemory::GetPageSize();
    std::size_t released = 0;
#if FASTALLOC_EXPERIMENT_R10_ENABLED
    const bool merge = experiments::R10MergeEnabled().load(std::memory_order_relaxed) && count > 1;
    if (merge) {
        // Insertion sort by address: a bin holds at most 64 entries.
        PageNode* sorted = nullptr;
        while (list) {
            PageNode* next = list->next;
            PageNode** at = &sorted;
            while (*at &&
                   reinterpret_cast<std::uintptr_t>(*at) < reinterpret_cast<std::uintptr_t>(list))
                at = &(*at)->next;
            list->next = *at;
            *at = list;
            list = next;
        }
        list = sorted;
    }
    const bool dry = experiments::R10DryRun().load(std::memory_order_relaxed);
    while (list) {
        PageNode* run = list;
        std::size_t run_spans = 1;
        PageNode* prev = run;
        list = list->next;
        while (merge && list && ContinuesPoolRun(run, run_spans * span_bytes, list)) {
            prev = list;
            ++run_spans;
            list = list->next;
        }
        prev->next = nullptr;
        g_r10_calls.fetch_add(1, std::memory_order_relaxed);
        g_r10_spans.fetch_add(run_spans, std::memory_order_relaxed);
        released += run_spans * span_bytes;
        if (dry) {
            g_r10_dry_calls.fetch_add(1, std::memory_order_relaxed);
            continue;
        }
        stats::CountPageCacheEvict(run_spans * span_bytes);
        if (run_spans > 1 && OSMemory::ReleaseMergedPoolSpans(run, run_spans * span_bytes))
            continue;
        PageNode* span = run;
        while (span) {
            PageNode* next = span->next;
            OSMemory::FreePages(span, span_bytes);
            span = next;
        }
    }
#else
    while (list) {
        PageNode* next = list->next;
        OSMemory::FreePages(list, span_bytes);
        stats::CountPageCacheEvict(span_bytes);
        released += span_bytes;
        list = next;
    }
    (void)count;
#endif
    return released;
}

// Test seam for OOM simulation (unit tests set this from the test binary).
// Plain function pointer + relaxed bool: only consulted on the slow path.
std::atomic<int> g_oom_fail_countdown{0}; // > 0: fail that many page allocations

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
#if FASTALLOC_EXPERIMENT_R05_ENABLED
    // Amortized decay sweep on the page-cache miss path (page-granular
    // traffic: one check per span, not per block).
    MaybeSweepDecay();
#endif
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
    if (pages <= MAX_CACHED_PAGES && pages > 0) {
        // 1) Exact-size bin (common, cheapest). R03: pops the first
        //    non-empty shard of that size.
        {
            PageNode* node = nullptr;
            if (PageBinPopAny(pages, node)) {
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
        }

        // 2) Best-fit split: no span of the requested size is cached while
        //    a larger one is. Take the smallest cached span >= the request,
        //    use its head, and park the tail pages in the exact-size bin
        //    for the next caller. Lock order is always high bin -> low bin,
        //    so concurrent splits cannot deadlock.
        std::size_t p = FirstNonEmptyAbove(pages);
        while (p != 0) {
            PageNode* node = nullptr;
            if (PageBinPopAny(p, node)) {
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
                    // R03: the tail parks in the shard of its own address
                    // (PageBinFor), so it re-appears for pops of that size.
                    PageNode* rem_span =
                        reinterpret_cast<PageNode*>(reinterpret_cast<char*>(node) + size);
                    PageBin& rbin = PageBinFor(rem_pages, rem_span, page_size);
                    bool parked = false;
                    AcquireBinLock(rbin.lock);
                    if (rbin.count < BinRetentionCount(rem_pages)) {
                        rem_span->next = rbin.head;
                        rbin.head = rem_span;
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
                    rbin.lock.clear(std::memory_order_release);
                    if (!parked) {
                        // Retention cap full: the tail never parks, so it
                        // owes no bytes (the whole span's bytes were
                        // subtracted above) - release the pages to the OS.
                        OSMemory::FreePages(reinterpret_cast<char*>(node) + size,
                                            rem_pages * page_size);
                        stats::CountPageCacheBypass();
                    }
                }
                stats::CountPageCacheHit();
                // Same span-base scrub as the exact-bin path above.
                std::memset(node, 0, 256);
                return node;
            }
            MarkMaybeEmpty(p); // stale hint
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
    if (pages <= MAX_CACHED_PAGES && pages > 0) {
        // R03: the span parks in the shard of its own first page, so the
        // producer that owns its region hits the same lock next time.
        auto& bin = PageBinFor(pages, ptr, page_size);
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
                bin.lock.clear(std::memory_order_release);
                stats::CountPageCacheStore(size);
#if FASTALLOC_EXPERIMENT_R05_ENABLED
                // Amortized decay sweep after an insert: the span just parked
                // is the newest of its bin and is released last.
                MaybeSweepDecay();
#endif
                return;
            }
            bin.lock.clear(std::memory_order_release);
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
    // R03: every shard of every bin empties. Default build: one shard per
    // size, exactly the old loop.
    for (std::size_t p = 1; p <= MAX_CACHED_PAGES; ++p) {
        for (std::size_t s = 0; s < PageShardCount(); ++s) {
            auto& bin = PageBinShard(p, s);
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
                page_cache_total_bytes.fetch_sub(detached * p * page_size,
                                                 std::memory_order_relaxed);
            }
            bin.lock.clear(std::memory_order_release);
            released += ReleaseDetachedSpans(node, p, detached);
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
// Span counts of the page bins, for the layout visualizer and the live
// view (section 15). Fills counts[0..max-1] with the spans parked in the
// bin of 'pages' pages each (index pages-1); returns the highest bin that
// reported a span. Read-only, out-of-line, zero cost when nothing calls it.
std::size_t FastAllocTestPageBinCounts(std::uint64_t* counts, std::size_t max) {
    if (!counts || max == 0)
        return 0;
    const std::size_t bins = max < MAX_CACHED_PAGES ? max : MAX_CACHED_PAGES;
    std::size_t highest = 0;
    for (std::size_t p = 1; p <= bins; ++p) {
        std::size_t n = 0;
        for (std::size_t s = 0; s < PageShardCount(); ++s) {
            PageBin& bin = PageBinShard(p, s);
            AcquireBinLock(bin.lock);
            n += bin.count;
            bin.lock.clear(std::memory_order_release);
        }
        counts[p - 1] = n;
        if (n > 0)
            highest = p;
    }
    for (std::size_t p = bins + 1; p <= max; ++p)
        counts[p - 1] = 0;
    return highest;
}
std::size_t FastAllocTestPurgePageCache() {
    return GlobalHeap::GetInstance().PurgePageCache();
}

#if FASTALLOC_EXPERIMENT_R01_ENABLED
std::size_t FastAllocTestPendingBytes(std::size_t arena_index, std::size_t class_index) {
    return GlobalHeap::GetInstance().PendingBytes(static_cast<uint32_t>(arena_index), class_index);
}
std::uint64_t FastAllocTestPendingBytesHighWater() {
    return GlobalHeap::PendingBytesHighWater();
}
void FastAllocTestSetR01Batch(std::uint32_t batch) {
    experiments::R01BatchLimit().store(
        batch < 1 ? 1 : (batch > experiments::kR01MaxBatch ? experiments::kR01MaxBatch : batch),
        std::memory_order_relaxed);
}
void FastAllocTestSetR01PendingBytes(std::uint64_t bytes) {
    experiments::R01PendingByteBudget().store(bytes, std::memory_order_relaxed);
}
#endif
#if FASTALLOC_EXPERIMENT_R02_ENABLED
std::size_t FastAllocTestTransferCount(std::size_t arena_index, std::size_t class_index) {
    return GlobalHeap::GetInstance().TransferCount(static_cast<uint32_t>(arena_index), class_index);
}
void FastAllocTestDrainTransferCaches() {
    GlobalHeap::GetInstance().DrainTransferCachesForTest();
}
#endif
#if FASTALLOC_EXPERIMENT_R05_ENABLED
void FastAllocTestSetDecayClockNs(std::uint64_t ns) {
    // Pinning the clock switches time sources (real -> manual): on that
    // transition only, re-arm the sweep baseline the same way
    // ClearDecayClock does when switching back. Otherwise a stale baseline
    // recorded on the real clock (which may lie behind the pinned reading,
    // e.g. on a machine with short uptime) makes the next MaybeSweepDecay
    // fire a full sweep on the first insert. Later readings while already
    // pinned (Advance) must keep the baseline so elapsed time survives.
    const bool was_manual = g_decay_clock_manual_mode.exchange(true, std::memory_order_relaxed);
    g_decay_clock_manual.store(ns, std::memory_order_relaxed);
    if (!was_manual)
        g_decay_sweep_valid.store(false, std::memory_order_relaxed);
}
void FastAllocTestClearDecayClock() {
    g_decay_clock_manual_mode.store(false, std::memory_order_relaxed);
    // Back on the steady clock: the manual reading may lie ahead of or behind
    // the real clock, so the next sweep re-arms from the real reading.
    g_decay_sweep_valid.store(false, std::memory_order_relaxed);
}
std::uint64_t FastAllocTestDecayClockNs() {
    return DecayClockNow();
}
void FastAllocTestSetDecayIntervalMs(std::uint64_t ms) {
    experiments::R05DecayIntervalNs().store(ms * 1000000, std::memory_order_relaxed);
}
// Explicit sweep: waits for the amortized sweeper (if any) to finish, then
// runs one sweep at the clock's current reading regardless of cadence.
std::size_t FastAllocTestDecaySweep() {
    while (g_decay_sweep_flag.test_and_set(std::memory_order_acquire))
        FAST_CPU_PAUSE();
    const std::size_t released = SweepDecay(DecayClockNow());
    g_decay_sweep_flag.clear(std::memory_order_release);
    return released;
}
std::uint64_t FastAllocTestDecaySweeps() {
    return g_decay_sweeps.load(std::memory_order_relaxed);
}
#endif
#if FASTALLOC_EXPERIMENT_R05_ENABLED || FASTALLOC_EXPERIMENT_R10_ENABLED
// Number of spans parked in every bin (walks the bins under their locks).
std::size_t FastAllocTestCachedSpanCount() {
    std::size_t n = 0;
    for (std::size_t p = 1; p <= MAX_CACHED_PAGES; ++p) {
        for (std::size_t s = 0; s < PageShardCount(); ++s) {
            PageBin& bin = PageBinShard(p, s);
            AcquireBinLock(bin.lock);
            n += bin.count;
            bin.lock.clear(std::memory_order_release);
        }
    }
    return n;
}
#endif
#if FASTALLOC_EXPERIMENT_R10_ENABLED
void FastAllocTestSetDecommitDryRun(bool on) {
    experiments::R10DryRun().store(on, std::memory_order_relaxed);
}
void FastAllocTestSetDecommitMerge(bool on) {
    experiments::R10MergeEnabled().store(on, std::memory_order_relaxed);
}
void FastAllocTestResetDecommitCounters() {
    g_r10_calls.store(0, std::memory_order_relaxed);
    g_r10_spans.store(0, std::memory_order_relaxed);
    g_r10_dry_calls.store(0, std::memory_order_relaxed);
    OSMemory::ResetFreePagesCalls();
}
std::uint64_t FastAllocTestDecommitCalls() {
    return g_r10_calls.load(std::memory_order_relaxed);
}
std::uint64_t FastAllocTestDecommitSpans() {
    return g_r10_spans.load(std::memory_order_relaxed);
}
std::uint64_t FastAllocTestDryRunCalls() {
    return g_r10_dry_calls.load(std::memory_order_relaxed);
}
std::uint64_t FastAllocTestOsFreeCalls() {
    return OSMemory::FreePagesCalls();
}
#endif

#if FASTALLOC_EXPERIMENT_R01B_ENABLED
std::uint64_t FastAllocTestR01BGroupedBlocks() {
    return g_r01b_blocks.load(std::memory_order_relaxed);
}
std::uint64_t FastAllocTestR01BGroups() {
    return g_r01b_groups.load(std::memory_order_relaxed);
}
std::uint64_t FastAllocTestR01BFallbackBlocks() {
    return g_r01b_fallback.load(std::memory_order_relaxed);
}
void FastAllocTestSetR01BBuckets(std::uint32_t buckets) {
    experiments::R01BBuckets().store(
        buckets < 2
            ? 2
            : (buckets > experiments::kR01BMaxBuckets ? experiments::kR01BMaxBuckets : buckets),
        std::memory_order_relaxed);
}
#endif

#if FASTALLOC_EXPERIMENT_R03_ENABLED
std::size_t FastAllocTestPageBinShards() {
    return PageShardCount();
}
std::size_t FastAllocTestShardSpanCount(std::size_t pages, std::size_t shard) {
    if (pages == 0 || pages > MAX_CACHED_PAGES || shard >= PageShardCount())
        return 0;
    PageBin& bin = PageBinShard(pages, shard);
    AcquireBinLock(bin.lock);
    const std::size_t n = bin.count;
    bin.lock.clear(std::memory_order_release);
    return n;
}
void FastAllocTestSetR03Shards(std::uint32_t shards) {
    experiments::R03ShardCount().store(
        shards < 1 ? 1
                   : (shards > experiments::kR03MaxShards ? experiments::kR03MaxShards : shards),
        std::memory_order_relaxed);
}
#endif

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

// The classic per-block walk: per block one IsFull()/list-move test, one
// Deallocate, one IsEmpty()/release test (the reviewed design). Shared by
// the default build and the R01B overflow tail.
std::size_t GlobalHeap::ProcessListPerBlockLocked(uint32_t arena_index, std::size_t class_index,
                                                  FreeBlock* pending) {
    std::size_t processed = 0;
    if (!pending)
        return 0;
    Arena& arena = arenas_[arena_index];
    while (pending) {
        ++processed;
        // A link that cannot be read ends the list here: nothing behind it
        // is reachable. A block whose header cannot be trusted is dropped on
        // its own; the blocks behind it are not implicated.
        if (FAST_UNLIKELY(!WalkLinkPlausible(pending, "ProcessListPerBlock", class_index))) {
            return processed;
        }
        FreeBlock* next = pending->next;
        if (FAST_UNLIKELY(!WalkLinkPlausible(next, "ProcessListPerBlock(next)", class_index))) {
            next = nullptr;
        }
        if (FAST_UNLIKELY(!BlockSlabUsable(pending, "ProcessListPerBlock(slab)"))) {
            pending = next;
            continue;
        }
        Slab* slab = pending->slab;

        bool was_full = slab->IsFull();
        slab->Deallocate(pending);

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
        pending = next;
    }
    return processed;
}

#if FASTALLOC_EXPERIMENT_R01B_ENABLED
// R01B: one validation walk buckets the list by home slab; every
// group then pays its slab's transitions once and its blocks are linked
// back-to-back for locality. A full table hands the rest to the classic
// walk; instrumentation exposes the grouping ratio.
std::size_t GlobalHeap::ProcessListGroupedLocked(uint32_t arena_index, std::size_t class_index,
                                                 FreeBlock* pending) {
    if (!pending)
        return 0;
    Arena& arena = arenas_[arena_index];
    const std::size_t buckets = experiments::R01BBuckets().load(std::memory_order_relaxed);
    struct SlabRun {
        Slab* slab;
        FreeBlock* head;
        FreeBlock* tail;
    };
    SlabRun runs[experiments::kR01BMaxBuckets];
    std::size_t nruns = 0;
    std::size_t processed = 0;
    FreeBlock* overflow = nullptr;
    FreeBlock* curr = pending;
    while (curr) {
        ++processed;
        // A link that cannot be read ends the list here: nothing behind it
        // is reachable (same contract as the classic walk).
        if (FAST_UNLIKELY(!WalkLinkPlausible(curr, "ProcessListGrouped", class_index)))
            break;
        FreeBlock* next = curr->next;
        if (FAST_UNLIKELY(!WalkLinkPlausible(next, "ProcessListGrouped(next)", class_index)))
            next = nullptr;
        if (FAST_UNLIKELY(!BlockSlabUsable(curr, "ProcessListGrouped(slab)"))) {
            curr = next;
            continue;
        }
        Slab* slab = curr->slab;
        SlabRun* run = nullptr;
        for (std::size_t i = 0; i < nruns; ++i) {
            if (runs[i].slab == slab) {
                run = &runs[i];
                break;
            }
        }
        if (!run) {
            if (nruns < buckets && buckets <= experiments::kR01BMaxBuckets) {
                run = &runs[nruns++];
                run->slab = slab;
                run->head = run->tail = curr;
                curr->next = nullptr;
                curr = next;
                continue;
            }
            // Table full: the rest of the list takes the classic walk; the
            // blocks collected so far are applied first.
            overflow = curr;
            break;
        }
        // Append to the run, keeping list order.
        curr->next = nullptr;
        run->tail->next = curr;
        run->tail = curr;
        curr = next;
    }
    for (std::size_t i = 0; i < nruns; ++i) {
        SlabRun& r = runs[i];
        const bool was_full = r.slab->IsFull();
        for (FreeBlock* b = r.head; b;) {
            FreeBlock* nx = b->next;
            r.slab->Deallocate(b);
            b = nx;
        }
        if (was_full) {
            RemoveSlab(arena.full_slabs_[class_index], r.slab);
            PushSlab(arena.partial_slabs_[class_index], r.slab);
        }
        if (r.slab->IsEmpty()) {
            RemoveSlab(arena.partial_slabs_[class_index], r.slab);
            std::size_t freed_size = r.slab->memory_size; // capture BEFORE unmap
            PageHeapFree(r.slab, freed_size);
            stats::CountOsFree(freed_size);
        }
    }
    g_r01b_blocks.fetch_add(processed, std::memory_order_relaxed);
    g_r01b_groups.fetch_add(nruns, std::memory_order_relaxed);
    if (overflow) {
        // The classic walk counts the overflow tail for the caller's byte
        // accounting (PendingTaken): every block that left the queue must be
        // in the return value, whichever path processed it.
        const std::size_t tail = ProcessListPerBlockLocked(arena_index, class_index, overflow);
        g_r01b_fallback.fetch_add(tail, std::memory_order_relaxed);
        processed += tail;
    }
    return processed;
}
#endif

std::size_t GlobalHeap::ProcessPendingListLocked(uint32_t arena_index, std::size_t class_index,
                                                 FreeBlock* pending) {
#if FASTALLOC_EXPERIMENT_R01B_ENABLED
    return ProcessListGroupedLocked(arena_index, class_index, pending);
#else
    return ProcessListPerBlockLocked(arena_index, class_index, pending);
#endif
}

void GlobalHeap::DrainPendingReturns(uint32_t arena_index, std::size_t class_index) {
    Arena& arena = arenas_[arena_index];
    if (arena.pending_returns_[class_index].head.load(std::memory_order_relaxed) == nullptr)
        return;
    FreeBlock* pending =
        arena.pending_returns_[class_index].head.exchange(nullptr, std::memory_order_acquire);
    if (!pending)
        return;
    PendingTaken(arena_index, class_index,
                 ProcessPendingListLocked(arena_index, class_index, pending));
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
                                     std::size_t& actual_count, uint32_t arena_index
#if FASTALLOC_EXPERIMENT_R02_ENABLED
                                     ,
                                     std::size_t* transfer_served
#endif
) {
    actual_count = 0;
    Arena& arena = arenas_[arena_index];
    FreeBlock* result = nullptr;
#if FASTALLOC_EXPERIMENT_R02_ENABLED
    if (transfer_served)
        *transfer_served = 0;
    // Appends a linked batch to the result (the result is short here).
    const auto append_batch = [&](FreeBlock* batch, std::size_t n) {
        if (!batch || n == 0)
            return;
        if (!result) {
            result = batch;
            actual_count = n;
            return;
        }
        FreeBlock* tail = result;
        while (tail->next) {
            if (FAST_UNLIKELY(!IsPlausibleHeapPtr(tail->next))) {
                ReportWildFreelistLink("AllocateBatch(append walk)", class_index,
                                       reinterpret_cast<std::uintptr_t>(tail->next));
                break;
            }
            tail = tail->next;
        }
        tail->next = batch;
        actual_count += n;
    };
#endif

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
            PendingTaken(arena_index, class_index, taken);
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
                } else {
                    // Over-long: drain into the slabs (warm free lists).
                    PendingTaken(arena_index, class_index,
                                 ProcessPendingListLocked(arena_index, class_index, rest_head));
                }
            }
        }

#if FASTALLOC_EXPERIMENT_R02_ENABLED
        // 1b) This arena's transfer cache (R02): parked blocks of exactly
        // this class, no slab walk, no carving. Shortfalls fall through to
        // the steal and the slabs below.
        if (actual_count < target_count && transfer_served && class_index < kTransferClasses) {
            std::size_t taken_transfer = 0;
            FreeBlock* from_transfer = TransferTakeLocked(
                arena_index, class_index, target_count - actual_count, taken_transfer);
            *transfer_served += taken_transfer;
            append_batch(from_transfer, taken_transfer);
        }
#endif

        // ------------------------------------------------------------------
        // 2) Cross-arena steal. Arena assignment rotates round-robin, so the
        // next owner of arena A appears 16 spawns later; with random class
        // sets the LOCAL pending queue for a class is often empty while
        // another arena holds a stock of freed blocks for it. Without the
        // steal, ~half of all first-misses carve virgin slab pages (first-
        // touch faults ~1.5-3 us each on this VM). A single try-lock per
        // foreign arena cannot deadlock (never retried while holding A).
        // ------------------------------------------------------------------
        if (actual_count < target_count) {
            for (uint32_t off = 1; off < NUM_ARENAS && actual_count < target_count; ++off) {
                uint32_t a2 = (arena_index + off) % NUM_ARENAS;
                auto& lk = arenas_[a2].class_locks_[class_index];
                if (lk.test_and_set(std::memory_order_acquire))
                    continue; // busy: skip
                PendingList& pl2 = arenas_[a2].pending_returns_[class_index];
                FreeBlock* p2 = pl2.head.exchange(nullptr, std::memory_order_acquire);
                if (p2) {
                    if (FAST_UNLIKELY(!IsPlausibleHeapPtr(p2))) {
                        ReportWildFreelistLink("AllocateBatch(steal head)", class_index,
                                               reinterpret_cast<std::uintptr_t>(p2));
                        p2 = nullptr;
                    }
                }
                if (p2) {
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
                    PendingTaken(a2, class_index, taken2);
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
                        PendingTaken(a2, class_index,
                                     ProcessPendingListLocked(a2, class_index, rest2));
                    }
                }
#if FASTALLOC_EXPERIMENT_R02_ENABLED
                // The foreign arena's transfer cache, under the lock we
                // already hold (competing steal).
                if (actual_count < target_count && transfer_served &&
                    class_index < kTransferClasses) {
                    std::size_t taken_transfer = 0;
                    FreeBlock* from_foreign = TransferTakeLocked(
                        a2, class_index, target_count - actual_count, taken_transfer);
                    *transfer_served += taken_transfer;
                    append_batch(from_foreign, taken_transfer);
                }
#endif
                lk.clear(std::memory_order_release);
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
        // Lock-free MPSC hand-off (same protocol as the contended path of
        // DeallocateBatch; established by the TSan soak evidence).
        PublishPending(i, class_index, list, tails[i]);
    }
}

void GlobalHeap::DeallocateBatchClass(std::size_t class_index, FreeBlock* head) {
    if (!head)
        return;
    FreeBlock* heads[NUM_ARENAS];
    FreeBlock* tails[NUM_ARENAS];
    SplitListByArena(head, heads, tails);

    for (uint32_t i = 0; i < NUM_ARENAS; ++i) {
        FreeBlock* list = heads[i];
        if (!list)
            continue;
        Arena& arena = arenas_[i];

        if (arena.class_locks_[class_index].test_and_set(std::memory_order_acquire)) {
            // Contended: lock-free MPSC hand-off.
            PublishPending(i, class_index, list, tails[i]);
        } else {
#if FASTALLOC_EXPERIMENT_R02_ENABLED
            // Uncontended: the transfer cache of a hot class takes up to its
            // free room with no slab work; the rest goes back to the slabs.
            FreeBlock* rest = list;
            if (class_index < kTransferClasses)
                rest = TransferInsertLocked(i, class_index, list);
            if (rest)
                ProcessBatchLocked(i, class_index, rest);
#else
            ProcessBatchLocked(i, class_index, list);
#endif
            arena.class_locks_[class_index].clear(std::memory_order_release);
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
#if FASTALLOC_EXPERIMENT_R01B_ENABLED
    // R01B: the flush path buckets by home slab too.
    ProcessListGroupedLocked(arena_index, class_index, list);
#else
    ProcessListPerBlockLocked(arena_index, class_index, list);
#endif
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

            if (arena.class_locks_[class_index].test_and_set(std::memory_order_acquire)) {
                // Contended: lock-free MPSC handoff (unchanged protocol).
                PublishPending(i, class_index, list, cls_tails[class_index]);
            } else {
#if FASTALLOC_EXPERIMENT_R02_ENABLED
                FreeBlock* rest = list;
                if (class_index < kTransferClasses)
                    rest = TransferInsertLocked(i, class_index, list);
                if (rest)
                    ProcessBatchLocked(i, class_index, rest);
#else
                ProcessBatchLocked(i, class_index, list);
#endif
                arena.class_locks_[class_index].clear(std::memory_order_release);
            }
        }
    }
}

// ---------------------------------------------------------------------------
// Lock-free MPSC hand-off of a single-class, single-arena list.
//
// Default: one CAS publishes the whole list. R01: the list is cut
// into batches of at most FASTALLOC_R01_BATCH blocks, one CAS per batch (one
// message per publication), and the (arena, class) queue carries a byte
// budget; a publication that pushes it past FASTALLOC_R01_PENDING_KB drains
// the queue on the publishing thread (try-lock: a busy class lock leaves the
// surplus for the next refill or purge, as before). The accounting is exact
// at quiescence: bytes are added before the CAS that links a batch (a drainer
// that exchanges the head before the link cannot take it) and subtracted by
// the drainer for exactly the blocks it took.
// ---------------------------------------------------------------------------
void GlobalHeap::PublishPending(uint32_t arena_index, std::size_t class_index, FreeBlock* list,
                                FreeBlock* tail) {
#if FASTALLOC_EXPERIMENT_R01_ENABLED
    (void)tail; // the batch walk re-derives every cut
    const std::size_t block_size = ClassIndexToSize(class_index);
    const std::size_t batch_limit = experiments::R01BatchLimit().load(std::memory_order_relaxed);
    Arena& arena = arenas_[arena_index];
    PendingList& pl = arena.pending_returns_[class_index];
    std::atomic<std::uint64_t>& parked = arena.pending_bytes_[class_index];
    FreeBlock* cursor = list;
    while (cursor) {
        FreeBlock* batch_tail = cursor;
        std::size_t n = 1;
        while (n < batch_limit && batch_tail->next) {
            FreeBlock* nxt = batch_tail->next;
            if (FAST_UNLIKELY(!IsPlausibleHeapPtr(nxt))) {
                ReportWildFreelistLink("PublishPending(batch walk)", class_index,
                                       reinterpret_cast<std::uintptr_t>(nxt));
                break;
            }
            batch_tail = nxt;
            ++n;
        }
        FreeBlock* rest = batch_tail->next;
        if (FAST_UNLIKELY(rest != nullptr && !IsPlausibleHeapPtr(rest)))
            rest = nullptr; // wild tail: cut here, drop the rest
        batch_tail->next = nullptr;
        parked.fetch_add(static_cast<std::uint64_t>(n * block_size), std::memory_order_relaxed);
        FreeBlock* old_head = pl.head.load(std::memory_order_relaxed);
        do {
            batch_tail->next = old_head;
        } while (!pl.head.compare_exchange_weak(old_head, cursor, std::memory_order_release,
                                                std::memory_order_relaxed));
        stats::CountPendingPush(); // one message per batch
        const std::uint64_t seen = parked.load(std::memory_order_relaxed);
        std::uint64_t high = g_r01_high_water.load(std::memory_order_relaxed);
        while (seen > high &&
               !g_r01_high_water.compare_exchange_weak(high, seen, std::memory_order_relaxed)) {
        }
        if (FAST_UNLIKELY(seen >
                          experiments::R01PendingByteBudget().load(std::memory_order_relaxed))) {
            // Pressure: the publisher returns the parked blocks to their
            // slabs now, so remote memory never strands past one budget.
            if (!arena.class_locks_[class_index].test_and_set(std::memory_order_acquire)) {
                DrainPendingReturns(arena_index, class_index);
                arena.class_locks_[class_index].clear(std::memory_order_release);
            }
        }
        cursor = rest;
    }
#else
    PendingList& pl = arenas_[arena_index].pending_returns_[class_index];
    FreeBlock* old_head = pl.head.load(std::memory_order_relaxed);
    do {
        tail->next = old_head;
    } while (!pl.head.compare_exchange_weak(old_head, list, std::memory_order_release,
                                            std::memory_order_relaxed));
    stats::CountPendingPush();
#endif
}

#if FASTALLOC_EXPERIMENT_R01_ENABLED
std::size_t GlobalHeap::PendingBytes(uint32_t arena_index, std::size_t class_index) const {
    return static_cast<std::size_t>(
        arenas_[arena_index].pending_bytes_[class_index].load(std::memory_order_relaxed));
}
std::uint64_t GlobalHeap::PendingBytesHighWater() {
    return g_r01_high_water.load(std::memory_order_relaxed);
}
#endif

#if FASTALLOC_EXPERIMENT_R02_ENABLED
// All three run under the class lock of (arena, class).
FreeBlock* GlobalHeap::TransferInsertLocked(uint32_t arena_index, std::size_t class_index,
                                            FreeBlock* list) {
    TransferBin& bin = arenas_[arena_index].transfer_[class_index];
    FreeBlock* cursor = list;
    while (cursor && bin.count < kTransferSlots) {
        FreeBlock* next = cursor->next;
        if (FAST_UNLIKELY(next != nullptr && !IsPlausibleHeapPtr(next)))
            next = nullptr; // wild tail: park up to here, drop the rest
        bin.slots[bin.count] = cursor;
        ++bin.count;
        cursor = next;
    }
    return cursor; // the blocks that did not fit (nullptr: all parked)
}

FreeBlock* GlobalHeap::TransferTakeLocked(uint32_t arena_index, std::size_t class_index,
                                          std::size_t target, std::size_t& taken) {
    TransferBin& bin = arenas_[arena_index].transfer_[class_index];
    taken = 0;
    FreeBlock* head = nullptr;
    while (taken < target && bin.count > 0) {
        FreeBlock* block = bin.slots[--bin.count];
        block->next = head;
        head = block;
        ++taken;
    }
    return head;
}

void GlobalHeap::TransferDrainLocked(uint32_t arena_index, std::size_t class_index) {
    std::size_t taken = 0;
    FreeBlock* all = TransferTakeLocked(arena_index, class_index, kTransferSlots, taken);
    if (all)
        ProcessBatchLocked(arena_index, class_index, all);
}

std::size_t GlobalHeap::TransferCount(uint32_t arena_index, std::size_t class_index) const {
    // Diagnostic read of a lock-guarded count: call at quiescence.
    return arenas_[arena_index].transfer_[class_index].count;
}

void GlobalHeap::DrainTransferCachesForTest() {
    for (uint32_t a = 0; a < NUM_ARENAS; ++a) {
        for (std::size_t c = 0; c < kTransferClasses; ++c) {
            ScopedSpinLock lock(arenas_[a].class_locks_[c]);
            TransferDrainLocked(a, c);
        }
    }
}
#endif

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
#if FASTALLOC_EXPERIMENT_R02_ENABLED
            // Parked transfer blocks are not on any list a refill must visit
            // first; they go back to their slabs so emptied slabs reach step 2.
            if (c < kTransferClasses)
                TransferDrainLocked(a, c);
#endif
        }
    }
    // Step 2: return every span of the global page cache to the OS. Blocks
    // and large spans parked in thread caches are not touched; that is
    // fast_alloc_purge_thread_cache(), for the calling thread only.
    return PurgePageCacheLocked();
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
    for (std::size_t p = 1; p <= MAX_CACHED_PAGES; ++p) {
        for (std::size_t s = 0; s < PageShardCount(); ++s) {
            const PageNode* node = PageBinShard(p, s).head;
            if (reinterpret_cast<std::uintptr_t>(node) >= low &&
                reinterpret_cast<std::uintptr_t>(node) < high) {
                std::fprintf(stderr,
                             "[fastalloc-audit] page bin %zu shard %zu head=%p -> IN RANGE\n", p, s,
                             static_cast<void*>(const_cast<PageNode*>(node)));
                ++hits;
            }
        }
    }
    return hits;
}

} // namespace FastAlloc
