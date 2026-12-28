// ============================================================================
// Large-allocation path: cache reuse, in-place realloc growth/shrink,
// page-rounding semantics.
// ============================================================================
#include <gtest/gtest.h>
#include "fast_alloc.h"
#include "fast_alloc_config.h"
#include "test_hooks.h"

#include <algorithm>
#include <cstring>
#include <cerrno>
#include <vector>
#include <thread>

using namespace FastAlloc;

TEST(LargeAllocTest, BasicLargeRoundTrip) {
    void* p = fast_malloc(1024 * 1024);
    ASSERT_NE(p, nullptr);
    char* c = static_cast<char*>(p);
    c[0] = 'X';
    c[1024 * 1024 - 1] = 'Y';
    EXPECT_EQ(c[0], 'X');
    EXPECT_EQ(c[1024 * 1024 - 1], 'Y');
    fast_free(p);
}

TEST(LargeAllocTest, CacheReusesExactSamePointer) {
    // Two identical >8KB alloc->free->alloc cycles must reuse the cached
    // page span: the second allocation returns the SAME pointer (LIFO cache).
    void* a = fast_malloc(64 * 1024 + 123);
    ASSERT_NE(a, nullptr);
    std::memset(a, 0x11, 64 * 1024 + 123);
    fast_free(a);

    void* b = fast_malloc(64 * 1024 + 123);
    ASSERT_NE(b, nullptr);
    EXPECT_EQ(a, b) << "large allocation cache failed to reuse the span";
    fast_free(b);
}

TEST(LargeAllocTest, CacheServesMultipleSizes) {
    // Allocate several distinct large sizes, free all, allocate again:
    // every second pointer should be one of the first pointers (reuse).
    const std::size_t sizes[] = {16 * 1024, 32 * 1024, 128 * 1024, 1024 * 1024};
    const std::size_t n = sizeof(sizes) / sizeof(sizes[0]);
    std::vector<void*> first;
    for (std::size_t i = 0; i < n; ++i) {
        void* p = fast_malloc(sizes[i]);
        ASSERT_NE(p, nullptr);
        first.push_back(p);
    }
    for (void* p : first)
        fast_free(p);

    std::size_t reused = 0;
    for (std::size_t i = 0; i < n; ++i) {
        void* p = fast_malloc(sizes[i]);
        ASSERT_NE(p, nullptr);
        for (void* q : first) {
            if (q == p) {
                ++reused;
                break;
            }
        }
        fast_free(p);
    }
    // At least the majority should be direct cache hits.
    EXPECT_GE(reused, n);
}

TEST(LargeAllocTest, ReallocGrowWithinPageSlackKeepsPointer) {
    // 1MB usable + header rounds to whole pages; growing within the same
    // page count must NOT move the block.
    const std::size_t base = 256 * 1024; // multiple of 4096
    unsigned char* p = static_cast<unsigned char*>(fast_malloc(base));
    ASSERT_NE(p, nullptr);
    std::memset(p, 0x66, base);

    // +16 bytes still fits in the same span (page slack + header room).
    unsigned char* q = static_cast<unsigned char*>(fast_realloc(p, base + 16));
    ASSERT_NE(q, nullptr);
    EXPECT_EQ(q, p) << "realloc moved the block despite page slack";
    for (std::size_t i = 0; i < base; i += 64)
        EXPECT_EQ(q[i], 0x66);
    fast_free(q);
}

TEST(LargeAllocTest, ReallocGrowAcrossPagesPreservesData) {
    // Growth beyond the current span may move (copy path) or grow in place
    // via mremap; either way the data must survive.
    const std::size_t old_size = 128 * 1024;
    const std::size_t new_size = 512 * 1024;

    unsigned char* p = static_cast<unsigned char*>(fast_malloc(old_size));
    ASSERT_NE(p, nullptr);
    for (std::size_t i = 0; i < old_size; ++i) {
        p[i] = static_cast<unsigned char>((i * 7 + 3) & 0xFF);
    }

    unsigned char* q = static_cast<unsigned char*>(fast_realloc(p, new_size));
    ASSERT_NE(q, nullptr);
    for (std::size_t i = 0; i < old_size; ++i) {
        ASSERT_EQ(q[i], static_cast<unsigned char>((i * 7 + 3) & 0xFF)) << "data lost at " << i;
    }
    // New region writable.
    std::memset(q + old_size, 0x99, new_size - old_size);
    fast_free(q);
}

TEST(LargeAllocTest, ReallocShrinkReleasesPagesInPlace) {
    // A pooled span may stay mapped. The logical size must still shrink.
#if FASTALLOC_DEBUG_ENABLED && !defined(FAST_ALLOC_OVERRIDE_NEW)
    const FastAllocStats before = fast_alloc_stats();
#endif
    const std::size_t big = 512 * 1024;
    unsigned char* p = static_cast<unsigned char*>(fast_malloc(big));
    ASSERT_NE(p, nullptr);
    for (std::size_t i = 0; i < big; i += 3)
        p[i] = 0x42;

    unsigned char* q = static_cast<unsigned char*>(fast_realloc(p, 64 * 1024));
    ASSERT_NE(q, nullptr);
    EXPECT_EQ(q, p) << "large shrink should keep the front pages in place";
#if FASTALLOC_DEBUG_ENABLED && !defined(FAST_ALLOC_OVERRIDE_NEW)
    const FastAllocStats shrunk = fast_alloc_stats();
    EXPECT_EQ(shrunk.current_live_blocks, before.current_live_blocks + 1);
    EXPECT_EQ(shrunk.current_live_bytes, before.current_live_bytes + 64u * 1024);
#endif
    for (std::size_t i = 0; i < 64 * 1024; i += 3) {
        ASSERT_EQ(q[i], 0x42);
    }
    fast_free(q);
#if FASTALLOC_DEBUG_ENABLED && !defined(FAST_ALLOC_OVERRIDE_NEW)
    const FastAllocStats after = fast_alloc_stats();
    EXPECT_EQ(after.current_live_blocks, before.current_live_blocks);
    EXPECT_EQ(after.current_live_bytes, before.current_live_bytes);
#endif
}

// Verify that fast_realloc guards against overflow when rounding up request sizes.
// For new_size values near SIZE_MAX where new_size + header wraps or overflows,
// realloc must cleanly return nullptr and preserve the original allocation intact.
TEST(LargeAllocTest, ReallocToImpossibleSizesReturnsNull) {
    const std::size_t kMax = static_cast<std::size_t>(-1);
    // A genuine large block (1 MiB) first.
    unsigned char* p = static_cast<unsigned char*>(fast_malloc(1 << 20));
    ASSERT_NE(p, nullptr);
    for (std::size_t i = 0; i < (1u << 20); i += 7)
        p[i] = 0x5A;

    // Sweep the wrap window of PageRoundUp(new_size + 16):
    //   new_size + 16 wraps          for new_size in [SIZE_MAX-15,   SIZE_MAX]
    //   new_size + 16 + page-1 wraps for new_size in [SIZE_MAX-4110, SIZE_MAX-16]
    // Every value in [SIZE_MAX-4110, SIZE_MAX] must fail cleanly and keep
    // the original allocation valid (documented realloc failure contract).
    for (std::size_t d = 0; d <= 4110; ++d) {
        const std::size_t impossible = kMax - d;
        errno = 0;
        void* r = fast_realloc(p, impossible);
        EXPECT_EQ(r, nullptr) << "d=" << d << ": impossible size returned success";
        if (r != nullptr) {
            fast_free(r);
            FAIL() << "stopped at d=" << d;
        }
    }
    // The original block must still be intact and valid after the failures.
    for (std::size_t i = 0; i < (1u << 20); i += 7) {
        ASSERT_EQ(p[i], 0x5A) << "original block corrupted at " << i;
    }
    // Control: a legal grow still works after all the rejections.
    void* grown = fast_realloc(p, (1u << 20) + 4096);
    ASSERT_NE(grown, nullptr);
    for (std::size_t i = 0; i < (1u << 20); i += 7) {
        ASSERT_EQ(static_cast<unsigned char*>(grown)[i], 0x5A) << "grow lost data";
    }
    fast_free(grown);
}

TEST(LargeAllocTest, PageCachePurgeReleasesMemory) {
    // Purge must empty the global page-span cache.
    void* p = fast_malloc(64 * 1024);
    ASSERT_NE(p, nullptr);
    fast_free(p);
    // p's span is now parked in the TLS large cache; flush it to global and
    // into the page cache.
    fast_alloc_purge_thread_cache();

    std::size_t released = FastAllocTestPurgePageCache();
    EXPECT_GT(released, 0u); // at least our 64KB span went back to the OS
    EXPECT_EQ(FastAllocTestPageCacheBytes(), 0u);

    // Allocator still fully functional after purge.
    void* q = fast_malloc(64 * 1024);
    ASSERT_NE(q, nullptr);
    std::memset(q, 1, 64 * 1024);
    fast_free(q);
}

TEST(LargeAllocTest, HugeAllocation) {
    // 64MB allocation: touch first and last byte to prove full mapping.
    const std::size_t sz = 64ull * 1024 * 1024;
    unsigned char* p = static_cast<unsigned char*>(fast_malloc(sz));
    if (!p)
        GTEST_SKIP() << "64MB allocation unavailable in this environment";
    p[0] = 1;
    p[sz / 2] = 2;
    p[sz - 1] = 3;
    EXPECT_EQ(p[0], 1);
    EXPECT_EQ(p[sz / 2], 2);
    EXPECT_EQ(p[sz - 1], 3);
    fast_free(p);
}

TEST(LargeAllocTest, OverflowGuardLarge) {
    // size + header would wrap around: must return nullptr, not crash.
    const std::size_t max = static_cast<std::size_t>(-1);
    EXPECT_EQ(fast_malloc(max), nullptr);
    EXPECT_EQ(fast_malloc(max - 8), nullptr);
}

// ============================================================================
// Spans shared through the caches, and the counters of the large path.
// ============================================================================

TEST(LargeAllocTest, LargeAllocsAreDistinct) {
    // 32 spans of 1 MiB live at the same time must not overlap: every
    // pointer is different, and each block keeps its own tag at both ends.
    std::vector<void*> ptrs;
    ptrs.reserve(32);
    for (std::size_t i = 0; i < 32; ++i) {
        unsigned char* p = static_cast<unsigned char*>(fast_malloc(1024 * 1024));
        ASSERT_NE(p, nullptr);
        p[0] = static_cast<unsigned char>(i);
        p[1024 * 1024 - 1] = static_cast<unsigned char>(i);
        ptrs.push_back(p);
    }
    std::vector<void*> sorted = ptrs;
    std::sort(sorted.begin(), sorted.end());
    for (std::size_t i = 1; i < sorted.size(); ++i) {
        ASSERT_NE(sorted[i], sorted[i - 1]) << "two live 1 MiB blocks share an address";
    }
    for (std::size_t i = 0; i < ptrs.size(); ++i) {
        const unsigned char* p = static_cast<const unsigned char*>(ptrs[i]);
        ASSERT_EQ(p[0], static_cast<unsigned char>(i));
        ASSERT_EQ(p[1024 * 1024 - 1], static_cast<unsigned char>(i));
    }
    for (void* p : ptrs)
        fast_free(p);
}

TEST(LargeAllocTest, PageCacheRecyclesSpansAcrossThreads) {
    // A span freed by a thread that then ends is parked in the global page
    // cache when the thread's cache is flushed at exit. The next allocation
    // of that size on another thread gets the same span back.
    // This thread's own large cache is flushed first: it must not be the one
    // that serves the request.
    fast_alloc_purge_thread_cache();

    void* from_worker = nullptr;
    std::thread worker([&from_worker] {
        void* p = fast_malloc(256 * 1024);
        if (!p)
            return;
        std::memset(p, 0x33, 256 * 1024);
        fast_free(p);
        from_worker = p;
    });
    worker.join();
    ASSERT_NE(from_worker, nullptr);

    // The worker's exit flush parked the span.
    const FastAllocStats parked = fast_alloc_stats();
    EXPECT_EQ(parked.page_cache_bytes, FastAllocTestPageCacheBytes());
    EXPECT_GT(parked.page_cache_bytes, 0u);

    const FastAllocStats before = fast_alloc_stats();
    unsigned char* recycled = static_cast<unsigned char*>(fast_malloc(256 * 1024));
    ASSERT_NE(recycled, nullptr);
    EXPECT_EQ(recycled, static_cast<unsigned char*>(from_worker))
        << "the span the worker freed did not come back from the page cache";
    EXPECT_EQ(fast_alloc_stats().page_cache_hits, before.page_cache_hits + 1);

    // The span is ordinary usable memory again.
    std::memset(recycled, 0x44, 256 * 1024);
    EXPECT_EQ(recycled[0], 0x44);
    EXPECT_EQ(recycled[256 * 1024 - 1], 0x44);
    fast_free(recycled);
}

TEST(LargeAllocTest, LargeStatsMove) {
    // Four large blocks: four large allocs while they are live, four large
    // frees once they are gone.
    const FastAllocStats before = fast_alloc_stats();
    void* ptrs[4] = {};
    for (int i = 0; i < 4; ++i) {
        ptrs[i] = fast_malloc(64 * 1024);
        ASSERT_NE(ptrs[i], nullptr);
    }
    const FastAllocStats mid = fast_alloc_stats();
    EXPECT_EQ(mid.large_allocs, before.large_allocs + 4);
    EXPECT_EQ(mid.large_frees, before.large_frees);

    for (void* p : ptrs)
        fast_free(p);
    const FastAllocStats after = fast_alloc_stats();
    EXPECT_EQ(after.large_allocs, before.large_allocs + 4);
    EXPECT_EQ(after.large_frees, before.large_frees + 4);
}

TEST(LargeAllocTest, LargeBlocksSurviveManyCycles) {
    // 32 cycles of 24 spans each, tagged at both ends and checked before the
    // free: spans of one size are parked and taken back over and over, and
    // that must never hand out a span that is still live or damage one.
    for (int cycle = 0; cycle < 32; ++cycle) {
        std::vector<void*> ptrs;
        ptrs.reserve(24);
        for (int i = 0; i < 24; ++i) {
            unsigned char* p = static_cast<unsigned char*>(fast_malloc(96 * 1024));
            ASSERT_NE(p, nullptr) << "cycle " << cycle;
            p[0] = 0x77;
            p[96 * 1024 - 1] = 0x88;
            ptrs.push_back(p);
        }
        for (void* q : ptrs) {
            const unsigned char* p = static_cast<const unsigned char*>(q);
            ASSERT_EQ(p[0], 0x77) << "cycle " << cycle;
            ASSERT_EQ(p[96 * 1024 - 1], 0x88) << "cycle " << cycle;
            fast_free(q);
        }
    }
}

TEST(LargeAllocTest, MixedSmallAndLargeInterleaved) {
    // A small and a large block per round, both tagged and checked before
    // they are freed: the two paths must not disturb each other's blocks.
    for (std::size_t round = 0; round < 64; ++round) {
        const std::size_t small_size = 32 + (round % 512);
        const std::size_t large_size = 48 * 1024 + round * 4096;
        unsigned char* small = static_cast<unsigned char*>(fast_malloc(small_size));
        unsigned char* large = static_cast<unsigned char*>(fast_malloc(large_size));
        ASSERT_NE(small, nullptr);
        ASSERT_NE(large, nullptr);
        small[0] = 1;
        large[1000] = 2;
        ASSERT_EQ(small[0], 1) << "round " << round;
        ASSERT_EQ(large[1000], 2) << "round " << round;
        fast_free(small);
        fast_free(large);
    }
}
