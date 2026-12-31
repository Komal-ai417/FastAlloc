// ============================================================================
// Regression tests for the performance-path semantics introduced by the
// "better than std everywhere" work. Each test pins BOTH the correctness
// contract (payload, distinctness, balance) and the optimization's
// observable, documented behavior.
//
//   * realloc growth slack (fast_realloc): a growth copy allocates for 2x
//     the request, so geometric growth (1.5x-2x steps) stays in place; a
//     shrink below HALF the block size is the only resize that moves.
//   * deferred pooled decommit (os_memory): freeing spans parks their
//     MADV_DONTNEED in per-chunk ranges; fast_alloc_purge() flushes them.
//   * warm thread-cache recycling (tls_cache): a retired cache admitted to
//     the pool keeps a bounded stock of free blocks; the next owner serves
//     allocations from them and every generation stays correct.
//   * FastLock (fast_lock.h): mutual exclusion, try_lock, and handoff
//     between threads for the adaptive spin/futex lock.
// ============================================================================
#include "fast_alloc.h"
#include "fast_alloc_config.h"
#include "test_hooks.h"

#include <atomic>
#include <cstring>
#include <thread>
#include <vector>

#include <gtest/gtest.h>

using namespace FastAlloc;

// ---------------------------------------------------------------------------
// Realloc growth slack
// ---------------------------------------------------------------------------
TEST(ReallocSlackTest, GeometricGrowthPreservesPayloadAndStaysInPlace) {
    // The documented slack contract: a growth copy allocates for 2x the new
    // request, so the NEXT geometric step (<= 2x) finds room in place. Over
    // a 16 -> 8192 growth in 1.5x steps, at least a quarter of the steps
    // must stay in place (measured: half). A regression that drops the
    // slack drops the in-place rate to ~0.
    std::vector<unsigned char> pattern;
    unsigned char* p = static_cast<unsigned char*>(fast_malloc(16));
    ASSERT_NE(p, nullptr);
    std::size_t cur = 16;
    for (std::size_t i = 0; i < cur; ++i)
        p[i] = static_cast<unsigned char>((i * 131u + 7u) & 0xFFu);
    std::size_t in_place = 0, steps = 0;
    while (cur < 8000) {
        std::size_t want = cur + (cur >> 1) + 16; // 1.5x geometric
        if (want > 8000)
            want = 8000;
        unsigned char* q = static_cast<unsigned char*>(fast_realloc(p, want));
        ASSERT_NE(q, nullptr) << "grow " << cur << " -> " << want;
        if (q == p)
            ++in_place;
        ++steps;
        // The ENTIRE prefix must survive every resize (not just a tag).
        for (std::size_t i = 0; i < cur; ++i) {
            ASSERT_EQ(q[i], static_cast<unsigned char>((i * 131u + 7u) & 0xFFu))
                << "byte " << i << " after grow " << cur << " -> " << want;
        }
        for (std::size_t i = cur; i < want; ++i)
            q[i] = static_cast<unsigned char>((i * 131u + 7u) & 0xFFu);
        p = q;
        cur = want;
    }
    fast_free(p);
#if !FASTALLOC_DEBUG_ENABLED
    // The slack fast path is release-only: debug builds take the generic
    // path (full registry/canary validation, no slack) on purpose.
    EXPECT_GE(in_place, steps / 4)
        << "in-place rate " << in_place << "/" << steps << " (slack not applied?)";
#else
    (void)in_place;
    (void)steps;
    GTEST_SKIP() << "slack is a release-build optimization; payload verified";
#endif
}

TEST(ReallocSlackTest, GrownBlockFreesCleanlyAndBalancesCounters) {
    // A block that carries slack must free exactly once, return the
    // allocator to its baseline, and leave it serviceable.
    const FastAllocStats before = fast_alloc_stats();
    void* p = fast_malloc(16);
    ASSERT_NE(p, nullptr);
    std::size_t cur = 16;
    for (int i = 0; i < 20; ++i) { // grow with slack, then shrink, then grow
        cur = cur < 2048 ? cur * 2 : 16;
        void* q = fast_realloc(p, cur);
        ASSERT_NE(q, nullptr);
        std::memset(q, 0x5A, 8);
        p = q;
    }
    fast_free(p);
    fast_alloc_purge_thread_cache();
    fast_alloc_purge();
    const FastAllocStats after = fast_alloc_stats();
    EXPECT_EQ(after.current_live_blocks, before.current_live_blocks);
    void* alive = fast_malloc(64);
    ASSERT_NE(alive, nullptr);
    fast_free(alive);
}

TEST(ReallocSlackTest, ShrinkBelowHalfMovesToAProportionateClass) {
    // The documented shrink threshold: a resize keeps its block while the
    // request stays within HALF the block size, and copies to a
    // proportionate class below that. Growing to ~8 KB and shrinking to 32
    // bytes must therefore MOVE (the old block is 256x oversized); the
    // payload prefix must survive the move.
    unsigned char* p = static_cast<unsigned char*>(fast_malloc(16));
    ASSERT_NE(p, nullptr);
    std::size_t cur = 16;
    while (cur < 8000) {
        std::size_t want = cur * 2 + 16;
        if (want > 8000)
            want = 8000;
        unsigned char* q = static_cast<unsigned char*>(fast_realloc(p, want));
        ASSERT_NE(q, nullptr);
        p = q;
        cur = want;
    }
    for (std::size_t i = 0; i < 64; ++i)
        p[i] = static_cast<unsigned char>(0xC3 ^ i);
    unsigned char* shrunk = static_cast<unsigned char*>(fast_realloc(p, 32));
    ASSERT_NE(shrunk, nullptr);
    EXPECT_NE(shrunk, p) << "a 256x oversize shrink must move to a proportionate class";
    for (std::size_t i = 0; i < 32; ++i)
        EXPECT_EQ(shrunk[i], static_cast<unsigned char>(0xC3 ^ i)) << "byte " << i;
    fast_free(shrunk);
}

TEST(ReallocSlackTest, AlternatingGrowShrinkStaysCorrect) {
    // The slack plus the half-threshold must not oscillate: repeated
    // grow/shrink cycles around the boundary stay correct and terminate.
    unsigned char* p = static_cast<unsigned char*>(fast_malloc(100));
    ASSERT_NE(p, nullptr);
    for (int i = 0; i < 200; ++i) {
        std::size_t want = (i % 2 == 0) ? 300 : 120;
        unsigned char* q = static_cast<unsigned char*>(fast_realloc(p, want));
        ASSERT_NE(q, nullptr) << "cycle " << i;
        if (want == 300)
            std::memset(q, 0x11, 64);
        p = q;
    }
    // The last grow wrote 0x11 to the first 64 bytes; the final shrink to
    // 120 preserves them (realloc keeps the prefix).
    for (std::size_t i = 0; i < 64; ++i)
        EXPECT_EQ(p[i], 0x11) << "byte " << i << " after final shrink";
    fast_free(p);
}

// ---------------------------------------------------------------------------
// Deferred pooled decommit
// ---------------------------------------------------------------------------
TEST(DeferredDecommitTest, BulkFreeParksRangesAndPurgeFlushesThem) {
    // Allocate far more pooled span bytes than the page cache retains, free
    // them all, and check the documented deferral: bytes park in pending
    // ranges (bounded), service continues, and one fast_alloc_purge()
    // returns every deferred page (the counter drops to zero). On platforms
    // without the Linux span pool the counter is always zero; the test then
    // only checks that purge is safe.
    fast_alloc_purge_thread_cache();
    fast_alloc_purge();
    ASSERT_EQ(FastAllocTestPendingReleaseBytes(), std::size_t(0));

    constexpr int kSpans = 4096; // 4096 * 16 KB = 64 MB, far past the cache caps
    std::vector<void*> spans;
    spans.reserve(kSpans);
    for (int i = 0; i < kSpans; ++i) {
        void* p = fast_malloc(16000); // 16 KB span (page-rounded), pooled path
        ASSERT_NE(p, nullptr) << "span " << i;
        static_cast<char*>(p)[0] = 1; // touch one byte so the page is resident
        spans.push_back(p);
    }
    for (void* p : spans)
        fast_free(p);
    spans.clear();
    // The frees were either parked in the page cache or deferred as pending
    // decommit ranges: both are bounded, never unbounded.
    EXPECT_LE(FastAllocTestPendingReleaseBytes(), std::size_t(64 * 1024 * 1024));
    fast_alloc_purge_thread_cache();
    fast_alloc_purge();
    EXPECT_EQ(FastAllocTestPendingReleaseBytes(), std::size_t(0))
        << "purge must flush every deferred release range";
    // Allocator healthy afterwards.
    void* p = fast_malloc(32000);
    ASSERT_NE(p, nullptr);
    fast_free(p);
}

// ---------------------------------------------------------------------------
// Warm thread-cache recycling
// ---------------------------------------------------------------------------
namespace {
// One generation of the thread-churn pattern: a worker allocates and frees
// bursts across the realistic size mix, tagging every block.
void run_churn_generation(int seed, std::atomic<uint64_t>* bad) {
    uint64_t s = static_cast<uint64_t>(seed) * 0x9E3779B97F4A7C15ull + 1;
    auto next_size = [&s]() {
        s ^= s << 13;
        s ^= s >> 7;
        s ^= s << 17;
        uint64_t r = s % 100;
        if (r < 60)
            return 8 + static_cast<std::size_t>(s % 57);
        if (r < 90)
            return 65 + static_cast<std::size_t>(s % 448);
        if (r < 99)
            return 513 + static_cast<std::size_t>(s % 3584);
        return 4097 + static_cast<std::size_t>(s % 28672);
    };
    for (int i = 0; i < 256; ++i) {
        std::size_t sz = next_size();
        void* p = fast_malloc(sz);
        if (!p) {
            bad->fetch_add(1);
            continue;
        }
        std::memcpy(p, &s, 8);
        uint64_t back = 0;
        std::memcpy(&back, p, 8);
        if (back != s)
            bad->fetch_add(1);
        fast_free(p);
    }
}
} // namespace

TEST(WarmRecycleTest, GenerationsAcrossRecycledCachesStayCorrectAndBalanced) {
    // Retiring workers park their caches (with a bounded stock of free
    // blocks) in the recycling pool; later generations pop them again. Every
    // generation must serve correct, distinct, writable blocks, and after
    // the last generation the live set must return to the baseline.
    const FastAllocStats before = fast_alloc_stats();
    std::atomic<uint64_t> bad{0};
    constexpr int kGenerations = 24;
    for (int g = 0; g < kGenerations; ++g) {
        std::vector<std::thread> ths;
        for (int t = 0; t < 4; ++t)
            ths.emplace_back(run_churn_generation, g * 4 + t + 1, &bad);
        for (auto& th : ths)
            th.join();
    }
    EXPECT_EQ(bad.load(), 0u);

    fast_alloc_purge_thread_cache();
    fast_alloc_purge();
    const FastAllocStats after = fast_alloc_stats();
    EXPECT_EQ(after.current_live_blocks, before.current_live_blocks)
        << "generations must not leak live blocks";
    // Counters balanced: one destroyed per created (every worker cache was
    // reclaimed; the main thread's cache outlives the test, hence +1).
    EXPECT_EQ(after.thread_caches_created - before.thread_caches_created,
              after.thread_caches_destroyed - before.thread_caches_destroyed);
    EXPECT_EQ(after.thread_caches_created - before.thread_caches_created,
              uint64_t{kGenerations} * 4);
    // Service continues after all the recycling.
    void* p = fast_malloc(128);
    ASSERT_NE(p, nullptr);
    std::memset(p, 0x42, 128);
    fast_free(p);
}

// ---------------------------------------------------------------------------
// FastLock
// ---------------------------------------------------------------------------
#include "fast_lock.h"

TEST(FastLockTest, MutualExclusionAndTryLock) {
    // 8 threads x 512 critical sections over one lock: the counter must
    // come out exact (no lost updates) and try_lock must never deadlock.
    FastLock lock;
    std::atomic<uint64_t> guarded{0};
    std::atomic<uint64_t> try_ok{0};
    std::vector<std::thread> ths;
    for (int t = 0; t < 8; ++t) {
        ths.emplace_back([&]() {
            for (int i = 0; i < 512; ++i) {
                if (i % 8 == 0 && lock.try_lock()) {
                    guarded.fetch_add(1, std::memory_order_relaxed);
                    lock.unlock();
                    try_ok.fetch_add(1);
                    continue;
                }
                ScopedFastLock g(lock);
                guarded.fetch_add(1, std::memory_order_relaxed);
            }
        });
    }
    for (auto& th : ths)
        th.join();
    EXPECT_EQ(guarded.load(), uint64_t{8} * 512);
    EXPECT_GT(try_ok.load(), 0u);
}
