// ============================================================================
// Statistics balance across realloc grow/shrink (current_live_bytes /
// current_live_blocks must net to zero over a balanced alloc/free battery).
// ============================================================================
#include <gtest/gtest.h>
#include "fast_alloc.h"
#include "test_hooks.h"
#include "test_slab_helpers.h"

#include <algorithm>
#include <cstring>
#include <vector>
#include <thread>

using namespace FastAlloc;

// Ensure the in-place large-realloc paths (mremap grow / mremap or decommit shrink)
// adjust large alloc/free byte counters so current_live_bytes remains balanced.
// A grow-then-shrink-then-free cycle must net live bytes and blocks back to zero.
TEST(StatsBalanceTest, ReallocGrowShrinkFreeNetsToZero) {
    // Warm the thread cache first so refill batches don't add noise.
    {
        std::vector<void*> warm;
        warm.reserve(64);
        for (int i = 0; i < 64; ++i)
            warm.push_back(fast_malloc(1000));
        for (void* p : warm)
            fast_free(p);
    }

    FastAllocStats before = fast_alloc_stats();

    // Battery 1: large grow + shrink + free.
    // Sizes chosen so both transitions change the page count: 3,000,000 ->
    // grow 6,000,005 -> shrink 1,500,001 -> free, verifying live-bytes balance.
    {
        void* p = fast_malloc(3000000);
        ASSERT_NE(p, nullptr);
        p = fast_realloc(p, 6000005); // grow: page count increases
        ASSERT_NE(p, nullptr);
        p = fast_realloc(p, 1500001); // shrink: >= 1 page released
        ASSERT_NE(p, nullptr);
        fast_free(p);
    }
    // Battery 2: small realloc churn (class transitions).
    for (std::size_t sz : {100u, 1000u, 8000u}) {
        void* p = fast_malloc(sz);
        ASSERT_NE(p, nullptr);
        p = fast_realloc(p, sz * 2 + 5);
        ASSERT_NE(p, nullptr);
        p = fast_realloc(p, sz / 2 + 1);
        ASSERT_NE(p, nullptr);
        fast_free(p);
    }
    // Battery 3: plain large/small pairs (control: known-balanced).
    for (std::size_t sz : {100u, 8176u, 8177u, 100000u, 3000000u}) {
        void* p = fast_malloc(sz);
        ASSERT_NE(p, nullptr);
        fast_free(p);
    }
    // Battery 4: aligned alloc/free pairs (control).
    for (std::size_t align = 32; align <= 4096; align <<= 1) {
        void* p = fast_aligned_alloc(align, 1000);
        ASSERT_NE(p, nullptr);
        fast_free(p);
    }

    FastAllocStats after = fast_alloc_stats();
    EXPECT_EQ(after.current_live_blocks, before.current_live_blocks)
        << "live blocks drifted over a balanced battery";
    EXPECT_EQ(after.current_live_bytes, before.current_live_bytes)
        << "live bytes drifted over a balanced battery: "
        << "current_live_bytes before=" << before.current_live_bytes
        << " after=" << after.current_live_bytes;
}

// Regression: cross-thread batched stats must never wrap the live counters
// or poison the peaks. Threads allocate and free in overlapping waves so
// free batches can land before the matching alloc batches; a transient
// wrap of g_live_bytes near SIZE_MAX must never ratchet peak_live_bytes
// to a garbage value. Post-condition: peaks are sane (< 2^63),
// current_live returns exactly to baseline.
TEST(StatsBalanceTest, CrossThreadPeakSanity) {
    FastAllocStats before = fast_alloc_stats();
    // static storage duration: a static constant needs no lambda capture on
    // any compiler — MSVC C3493 demands a capture for uncaptured constexpr
    // locals, clang -Wunused-lambda-capture (in -Werror builds) rejects the
    // same capture as unneeded. Referencing static constants avoids both.
    static constexpr int kThreads = 8;
    static constexpr int kRounds = 40;
    {
        // Scoped so the vector's own buffer (routed through FastAlloc when
        // new/delete are overridden) is freed before the after-snapshot.
        std::vector<std::thread> threads;
        for (int t = 0; t < kThreads; ++t) {
            threads.emplace_back([t] {
                for (int r = 0; r < kRounds; ++r) {
                    std::vector<void*> live;
                    live.reserve(64);
                    std::size_t sz = 32 + (t * 7 + r * 13) % 4000;
                    for (int i = 0; i < 64; ++i)
                        live.push_back(fast_malloc(sz));
                    if ((t + r) % 2 == 0) {
                        for (void* p : live)
                            fast_free(p);
                    } else {
                        // Interleaved pattern: free two thirds, allocate a
                        // fresh wave while the rest are still live, then free
                        // the remainder. Every block is freed EXACTLY once
                        // (double frees are dropped by the release stamp guard
                        // but still count free bytes, breaking balance).
                        for (std::size_t i = 0; i < live.size(); ++i)
                            if (i % 3 != 0)
                                fast_free(live[i]);
                        std::vector<void*> second;
                        second.reserve(16);
                        for (int i = 0; i < 16; ++i)
                            second.push_back(fast_malloc(sz));
                        for (std::size_t i = 0; i < live.size(); ++i)
                            if (i % 3 == 0)
                                fast_free(live[i]);
                        for (void* p : second)
                            fast_free(p);
                    }
                }
            });
        }
        for (auto& th : threads)
            th.join();
    }
    FastAllocStats after = fast_alloc_stats();
    // Peaks must stay under the sanity ceiling (a wrapped snapshot would
    // have ratcheted a peak to ~SIZE_MAX).
    EXPECT_LT(after.peak_live_blocks, (std::size_t)1 << 63);
    EXPECT_LT(after.peak_live_bytes, (std::size_t)1 << 63);
    // Live counters return exactly to baseline after a balanced battery.
    EXPECT_EQ(after.current_live_blocks, before.current_live_blocks);
    EXPECT_EQ(after.current_live_bytes, before.current_live_bytes);
}

// ============================================================================
// Counter movement. The suite runs its cases one after another on one thread
// and fast_alloc_stats() flushes the calling thread's batch first, so the
// deltas asserted below are exact. The bookkeeping of these cases lives on
// the C library heap (fastalloc_test::OwnedBlocks): with the global operator
// new replaced, the buffer of a std::vector would be a block of the allocator
// under test as well.
// ============================================================================

TEST(StatsBalanceTest, AllocFreeCountersBalance) {
    // 5000 small blocks spread over 13 size classes, then every one of them
    // freed: the alloc counter and the free counter move by the same amount.
    const FastAllocStats before = fast_alloc_stats();
    std::size_t allocs_at_mid = 0;
    {
        fastalloc_test::OwnedBlocks ptrs;
        for (std::size_t i = 0; i < 5000; ++i) {
            void* p = fast_malloc(16 + (i % 13) * 32);
            ASSERT_NE(p, nullptr);
            ptrs.push_back(p);
        }
        const FastAllocStats mid = fast_alloc_stats();
        EXPECT_EQ(mid.small_allocs - before.small_allocs, 5000u);
        EXPECT_EQ(mid.large_allocs, before.large_allocs);
        allocs_at_mid = mid.small_allocs;

        for (void* p : ptrs)
            fast_free(p);
    }
    const FastAllocStats after = fast_alloc_stats();
    // Freeing takes nothing back out of the allocator.
    EXPECT_EQ(after.small_allocs, allocs_at_mid);
    EXPECT_EQ(after.small_frees - before.small_frees, 5000u);
    EXPECT_EQ(after.current_live_blocks, before.current_live_blocks);
    EXPECT_EQ(after.current_live_bytes, before.current_live_bytes);
}

TEST(StatsBalanceTest, LargeAllocFreeBalance) {
    // 16 large blocks, each one page larger than the one before it, so that
    // they spread over several large classes: 16 large allocs, 16 large frees.
    const FastAllocStats before = fast_alloc_stats();
    {
        fastalloc_test::OwnedBlocks ptrs;
        for (std::size_t i = 0; i < 16; ++i) {
            void* p = fast_malloc(64 * 1024 + i * 4096);
            ASSERT_NE(p, nullptr);
            ptrs.push_back(p);
        }
        const FastAllocStats mid = fast_alloc_stats();
        EXPECT_EQ(mid.large_allocs - before.large_allocs, 16u);
        EXPECT_EQ(mid.small_allocs, before.small_allocs);

        for (void* p : ptrs)
            fast_free(p);
    }
    const FastAllocStats after = fast_alloc_stats();
    EXPECT_EQ(after.large_frees - before.large_frees, 16u);
    EXPECT_EQ(after.large_allocs - before.large_allocs, 16u);
    EXPECT_EQ(after.current_live_blocks, before.current_live_blocks);
    EXPECT_EQ(after.current_live_bytes, before.current_live_bytes);
}

TEST(StatsBalanceTest, CallocCountsAsSmallOrLargeAlloc) {
    // calloc is one allocation of num * size bytes: counted where that size
    // lands, in the small or in the large counter.
    const FastAllocStats before = fast_alloc_stats();
    unsigned char* small = static_cast<unsigned char*>(fast_calloc(100, 1));
    unsigned char* large = static_cast<unsigned char*>(fast_calloc(100, 1024));
    ASSERT_NE(small, nullptr);
    ASSERT_NE(large, nullptr);
    const FastAllocStats mid = fast_alloc_stats();
    EXPECT_EQ(mid.small_allocs - before.small_allocs, 1u);
    EXPECT_EQ(mid.large_allocs - before.large_allocs, 1u);

    // The memory is zeroed: fill it, free it, calloc again and find zeros.
    std::memset(small, 0xFF, 100);
    std::memset(large, 0xFF, 100 * 1024);
    fast_free(small);
    fast_free(large);

    unsigned char* again = static_cast<unsigned char*>(fast_calloc(100, 1024));
    ASSERT_NE(again, nullptr);
    for (std::size_t i = 0; i < 100 * 1024; ++i) {
        ASSERT_EQ(again[i], 0) << "calloc handed out dirty memory at " << i;
    }
    fast_free(again);

    const FastAllocStats after = fast_alloc_stats();
    EXPECT_EQ(after.large_allocs - mid.large_allocs, 1u);
    EXPECT_EQ(after.small_frees - mid.small_frees, 1u);
    EXPECT_EQ(after.large_frees - mid.large_frees, 2u);
}

TEST(StatsBalanceTest, PageCacheParkedBytesBalance) {
    // Store -> hit cycles must net to zero parked bytes: the public
    // page_cache_bytes reading moves together with the retention counter
    // behind the cap, and a purge hands everything parked back to the OS.
    // The thread cache is flushed before every reading, so that all spans
    // freed by then are parked when it is taken.
    fast_alloc_purge_thread_cache();
    FastAllocTestPurgePageCache();
    ASSERT_EQ(FastAllocTestPageCacheBytes(), 0u);
    ASSERT_EQ(fast_alloc_stats().page_cache_bytes, 0u);

    // Eight rounds. Every round's spans are one page larger than the previous
    // round's, so no round can be served from what an earlier round parked.
    std::size_t previous = 0;
    for (std::size_t round = 0; round < 8; ++round) {
        fastalloc_test::OwnedBlocks ptrs;
        for (std::size_t i = 0; i < 8; ++i) {
            void* p = fast_malloc(128 * 1024 + round * 4096);
            ASSERT_NE(p, nullptr);
            ptrs.push_back(p);
        }
        for (void* p : ptrs)
            fast_free(p);
        fast_alloc_purge_thread_cache();

        const std::size_t parked = fast_alloc_stats().page_cache_bytes;
        EXPECT_EQ(parked, FastAllocTestPageCacheBytes()) << "round " << round;
        EXPECT_GT(parked, previous) << "round " << round;
        previous = parked;
    }

    // After the churn, purge: everything parked goes back to the OS and the
    // parked-bytes reading returns to zero.
    const std::size_t parked_before = FastAllocTestPageCacheBytes();
    const std::size_t released = FastAllocTestPurgePageCache();
    EXPECT_EQ(released, parked_before);
    EXPECT_EQ(FastAllocTestPageCacheBytes(), 0u);
    EXPECT_EQ(fast_alloc_stats().page_cache_bytes, 0u);

    // One store -> hit cycle on its own: the span is parked when freed and
    // leaves the cache when the next allocation of the same size takes it.
    void* parked = fast_malloc(128 * 1024);
    ASSERT_NE(parked, nullptr);
    fast_free(parked);
    fast_alloc_purge_thread_cache();
    EXPECT_EQ(fast_alloc_stats().page_cache_bytes, FastAllocTestPageCacheBytes());
    EXPECT_GT(FastAllocTestPageCacheBytes(), 0u);

    const FastAllocStats hit_before = fast_alloc_stats();
    void* hit = fast_malloc(128 * 1024);
    ASSERT_NE(hit, nullptr);
    const FastAllocStats hit_after = fast_alloc_stats();
    EXPECT_EQ(hit, parked) << "the parked span was not recycled";
    EXPECT_EQ(hit_after.page_cache_bytes, 0u);
    EXPECT_EQ(hit_after.page_cache_hits, hit_before.page_cache_hits + 1);
    fast_free(hit);
}

TEST(StatsBalanceTest, PurgeThreadCacheFlushesTlsBins) {
    // A purge hands the free blocks of the calling thread's bins back to the
    // global heap. The next allocation of such a size therefore has to
    // refill its bin instead of being served from it.
    void* warm = fast_malloc(48);
    ASSERT_NE(warm, nullptr);
    const std::size_t misses = fast_alloc_stats().tls_cache_misses;
    fast_free(warm);             // the block goes into this thread's bin
    void* hit = fast_malloc(48); // served from the bin: no refill
    ASSERT_NE(hit, nullptr);
    EXPECT_EQ(fast_alloc_stats().tls_cache_misses, misses);
    fast_free(hit);

    fast_alloc_purge_thread_cache();
    void* refilled = fast_malloc(48); // bin emptied by the purge: refill
    ASSERT_NE(refilled, nullptr);
    EXPECT_EQ(fast_alloc_stats().tls_cache_misses, misses + 1);
    fast_free(refilled);

    // Blocks that are live when the cache is purged are not the cache's to
    // give away: the wave allocated after the purge must not repeat any of
    // them, and the first wave must keep its contents.
    const auto request = [](std::size_t i) { return 16 + (i % 64) * 16; };
    const FastAllocStats before = fast_alloc_stats();
    fastalloc_test::OwnedBlocks first;
    fastalloc_test::OwnedBlocks second;
    for (std::size_t i = 0; i < 256; ++i) {
        void* p = fast_malloc(request(i));
        ASSERT_NE(p, nullptr);
        std::memset(p, static_cast<int>(i + 1), request(i));
        first.push_back(p);
    }
    fast_alloc_purge_thread_cache();
    for (std::size_t i = 0; i < 256; ++i) {
        void* p = fast_malloc(request(i));
        ASSERT_NE(p, nullptr);
        second.push_back(p);
    }

    {
        fastalloc_test::OwnedBlocks all = first;
        all.insert(all.end(), second.begin(), second.end());
        std::sort(all.begin(), all.end());
        for (std::size_t i = 1; i < all.size(); ++i) {
            ASSERT_NE(all[i], all[i - 1]) << "a live block was handed out twice";
        }
    }
    for (std::size_t i = 0; i < first.size(); ++i) {
        const unsigned char* p = static_cast<const unsigned char*>(first[i]);
        for (std::size_t k = 0; k < request(i); ++k) {
            ASSERT_EQ(p[k], static_cast<unsigned char>(i + 1))
                << "block " << i << " changed across the purge at " << k;
        }
    }

    // Free the second wave, then the first.
    for (void* p : second)
        fast_free(p);
    for (void* p : first)
        fast_free(p);
    const FastAllocStats after = fast_alloc_stats();
    EXPECT_EQ(after.small_allocs - before.small_allocs, 512u);
    EXPECT_EQ(after.small_frees - before.small_frees, 512u);
    EXPECT_EQ(after.current_live_blocks, before.current_live_blocks);
}

TEST(StatsBalanceTest, OsCountersTrackPageTraffic) {
    // A span too large for the page cache (3 MiB is more than its 512-page
    // cap) is mapped for the one allocation and unmapped again. The thread
    // cache is flushed on both sides: a freed span parks in the thread's
    // large cache first and only reaches the OS when that cache is flushed.
    fast_alloc_purge_thread_cache();
    const FastAllocStats before = fast_alloc_stats();
    void* p = fast_malloc(3 * 1024 * 1024);
    ASSERT_NE(p, nullptr);
    const FastAllocStats mid = fast_alloc_stats();
    EXPECT_EQ(mid.os_alloc_calls, before.os_alloc_calls + 1);
    EXPECT_EQ(mid.os_free_calls, before.os_free_calls);
    EXPECT_GE(mid.os_bytes_live, before.os_bytes_live + 3 * 1024 * 1024);

    fast_free(p);
    fast_alloc_purge_thread_cache();
    const FastAllocStats after = fast_alloc_stats();
    EXPECT_EQ(after.os_free_calls, mid.os_free_calls + 1);
    EXPECT_EQ(after.os_bytes_live, before.os_bytes_live);
}

TEST(StatsBalanceTest, PeakLiveIsMonotoneAndSane) {
    // The peak is a high-water mark: never below the current reading, never
    // beyond the sanity ceiling (a wrapped counter snapshot must not ratchet
    // it) and never lower than an earlier reading.
    const FastAllocStats before = fast_alloc_stats();
    fastalloc_test::OwnedBlocks ptrs;
    for (std::size_t i = 0; i < 1024; ++i) {
        void* p = fast_malloc(32 + (i % 128) * 16);
        ASSERT_NE(p, nullptr);
        ptrs.push_back(p);
    }
    const FastAllocStats mid = fast_alloc_stats();
    EXPECT_GE(mid.peak_live_blocks, mid.current_live_blocks);
    EXPECT_LT(mid.peak_live_bytes, (std::size_t)1 << 63);
    EXPECT_GE(mid.peak_live_blocks, before.peak_live_blocks);
    EXPECT_GE(mid.peak_live_bytes, before.peak_live_bytes);

    for (void* p : ptrs)
        fast_free(p);
    const FastAllocStats after = fast_alloc_stats();
    EXPECT_GE(after.peak_live_blocks, after.current_live_blocks);
    EXPECT_GE(after.peak_live_blocks, mid.peak_live_blocks);
    EXPECT_GE(after.peak_live_bytes, mid.peak_live_bytes);
}

TEST(StatsBalanceTest, ReallocCounterMoves) {
    // Every fast_realloc call is counted once, whatever it ends up doing.
    const FastAllocStats before = fast_alloc_stats();
    void* p = fast_malloc(64);
    ASSERT_NE(p, nullptr);
    void* q = fast_realloc(p, 4096); // grows across several classes
    ASSERT_NE(q, nullptr);
    const FastAllocStats mid = fast_alloc_stats();
    EXPECT_EQ(mid.reallocs, before.reallocs + 1);

    // The early exits count as well: realloc(nullptr, n) is a malloc and
    // realloc(p, 0) is a free.
    void* r = fast_realloc(nullptr, 100);
    ASSERT_NE(r, nullptr);
    EXPECT_EQ(fast_realloc(r, 0), nullptr);
    const FastAllocStats after = fast_alloc_stats();
    EXPECT_EQ(after.reallocs, before.reallocs + 3);
    fast_free(q);
}
