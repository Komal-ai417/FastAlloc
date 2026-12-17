// Probe: a battery of checks on the release build that the gtest suite does
// not exercise in this form, each one cheap enough for every CI job.
//
//   - a failed page allocation during a batch refill returns nullptr and
//     leaves the allocator usable (it has to run first: a warm class is
//     served from the thread cache without any page allocation);
//   - fast_free_sized with a hint that does not match the block (zero, a
//     neighbouring class, a slab-size hint on a small block, a large hint)
//     still returns exactly that block;
//   - every size on both sides of every class boundary allocates, is
//     16-byte aligned, can be written over its full length and is freed;
//   - the page cache stays within the global cap and is empty after a purge;
//   - live counters stay exact while other threads allocate and free and a
//     further thread reads statistics.
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <thread>
#include <vector>
#include "fast_alloc.h"

// Test seam (defined in the library).
namespace FastAlloc {
void FastAllocTestSetOOMCountdown(int n);
std::size_t FastAllocTestPageCacheBytes();
std::size_t FastAllocTestPurgePageCache();
} // namespace FastAlloc

using namespace FastAlloc;

static int failures = 0;
#define CHECK(cond, msg)                                                                           \
    do {                                                                                           \
        if (!(cond)) {                                                                             \
            std::printf("FAIL: %s\n", msg);                                                        \
            ++failures;                                                                            \
        }                                                                                          \
    } while (0)

namespace {

bool LiveIs(const FastAllocStats& a, const FastAllocStats& b) {
    return a.current_live_blocks == b.current_live_blocks &&
           a.current_live_bytes == b.current_live_bytes;
}

// Allocates, frees with the hint, and requires that the block was really
// returned: the live counts are back at their value before the allocation.
// 'aligned' selects an over-aligned block, which carries a stash in front of
// the user pointer.
void CheckSizedFree(std::size_t size, std::size_t hint, bool aligned) {
    const FastAllocStats before = fast_alloc_stats();
    void* p = aligned ? fast_aligned_alloc(256, size) : fast_malloc(size);
    if (!p) {
        CHECK(false, "allocation for the sized free");
        return;
    }
    if (fast_alloc_stats().current_live_blocks != before.current_live_blocks + 1) {
        CHECK(false, "live count after the allocation");
    }
    fast_free_sized(p, hint);
    if (!LiveIs(fast_alloc_stats(), before)) {
        std::printf("FAIL: fast_free_sized(hint=%zu) did not return a %zu-byte block%s\n", size,
                    hint, aligned ? " that was over-aligned" : "");
        ++failures;
    }
}

} // namespace

int main() {
    // ---- a failed page allocation during a batch refill ----
    {
        FastAllocTestSetOOMCountdown(3);
        void* a = fast_malloc(7001); // cold class -> miss -> refill -> OS -> fail
        CHECK(a == nullptr, "OOM during refill returns null");
        FastAllocTestSetOOMCountdown(0);
        void* b = fast_malloc(4997);
        CHECK(b != nullptr, "allocator usable after OOM");
        fast_free(b);
        void* c = fast_malloc(63);
        CHECK(c != nullptr, "small path after OOM");
        fast_free(c);
    }

    // ---- fast_free_sized with hints that do not match the block ----
    {
        CheckSizedFree(1000, 1000, false);     // the matching hint
        CheckSizedFree(1000, 0, false);        // zero
        CheckSizedFree(1000, 999, false);      // a neighbouring class
        CheckSizedFree(1000, 8176, false);     // the largest small request
        CheckSizedFree(1000, 8177, false);     // a large hint on a small block
        CheckSizedFree(1000, 100000, false);   // a large hint on a small block
        CheckSizedFree(100000, 100000, false); // a large block with its size
        CheckSizedFree(100000, 1000, false);   // a large block with a small hint
        CheckSizedFree(1000, 1000, true);      // an over-aligned block
        CheckSizedFree(1000, 100000, true);    // an over-aligned block, large hint
    }

    // ---- every size on both sides of every class boundary ----
    {
        for (std::size_t c = 1; c < 512; ++c) {
            std::size_t block = (c + 1) * 16;
            for (std::size_t req : {block - 16 - 1, block - 16, block - 16 + 1}) {
                if (req == 0 || req > 8176)
                    continue;
                void* p = fast_malloc(req);
                if (!p) {
                    std::printf("FAIL alloc %zu\n", req);
                    ++failures;
                    continue;
                }
                std::memset(p, 0xAB, req);
                if ((reinterpret_cast<std::uintptr_t>(p) & 15) != 0) {
                    std::printf("FAIL align %zu\n", req);
                    ++failures;
                }
                fast_free(p);
            }
        }
    }

    // ---- the page cache stays within the global cap; a purge empties it ----
    {
        const std::size_t global_cap = 64u * 1024 * 1024;
        std::vector<void*> hold(40);
        for (auto& h : hold)
            h = fast_malloc(60000);
        for (auto& h : hold)
            fast_free(h);
        const std::size_t cached = FastAllocTestPageCacheBytes();
        std::printf("page-cache bytes after 40x60KB churn: %zu\n", cached);
        CHECK(cached <= global_cap, "cache within global cap");
        FastAllocTestPurgePageCache();
        CHECK(FastAllocTestPageCacheBytes() == 0, "purge empties cache");
    }

    // ---- live counters stay exact under concurrent churn and reads ----
    {
        // One thread started and joined first: whatever the thread support
        // of the C++ library allocates for its first thread is then no
        // longer part of the measured window.
        std::thread warmup([] {});
        warmup.join();

        const FastAllocStats before = fast_alloc_stats();
        {
            std::atomic<bool> stop{false};
            std::thread stats([&] {
                // Reading concurrently must not crash or tear. The value is
                // not judged while the churn runs: the release counters are
                // flushed per thread, so another thread's frees can be
                // counted before its allocations are. Everything is flushed
                // once the threads have exited; the reads below are exact.
                while (!stop.load(std::memory_order_relaxed)) {
                    const FastAllocStats s = fast_alloc_stats();
                    (void)s;
                }
            });
            std::vector<std::thread> churn;
            for (int t = 0; t < 2; ++t) {
                churn.emplace_back([] {
                    for (int i = 0; i < 20000; ++i) {
                        void* p = fast_malloc((i % 8000) + 1);
                        if (p)
                            fast_free(p);
                    }
                });
            }
            for (auto& th : churn)
                th.join();
            stop.store(true, std::memory_order_relaxed);
            stats.join();
        }
        const FastAllocStats after = fast_alloc_stats();
        if (!LiveIs(before, after)) {
            std::printf("FAIL: live blocks %zu -> %zu, live bytes %zu -> %zu across the churn\n",
                        before.current_live_blocks, after.current_live_blocks,
                        before.current_live_bytes, after.current_live_bytes);
            ++failures;
        }
        CHECK(after.small_frees - before.small_frees == after.small_allocs - before.small_allocs,
              "small alloc and free counts balance");
        CHECK(after.large_frees - before.large_frees == after.large_allocs - before.large_allocs,
              "large alloc and free counts balance");
    }

    std::printf(failures ? "PROBE-FAILURES=%d\n" : "PROBE-DONE\n", failures);
    return failures ? 2 : 0;
}
