// ============================================================================
// Tests for the diagnostic entry points of the public API:
//
//   fast_alloc_audit_pointers() - the forensic pointer scan: API edge
//       cases, the no-hit verdict for a foreign range, and the hit verdict
//       for a range that really holds freed blocks sitting at the heads of
//       the scanned containers. Output is verified by capturing stderr.
//
//   fast_alloc_purge_thread_cache() + fast_alloc_purge() - the documented
//       flush contract: the thread cache's blocks go back to their slabs,
//       whole slabs empty and park in the page cache, the purge releases
//       the parked spans to the OS, and live memory survives both calls.
//
//   thread_caches_created / thread_caches_destroyed - the thread-lifecycle
//       statistics, observed across real thread starts and exits.
// ============================================================================
#include <gtest/gtest.h>

#include "fast_alloc.h"
#include "fast_alloc_config.h"
#include "test_hooks.h"
#include "test_slab_helpers.h"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <string>
#include <thread>
#include <vector>

using namespace FastAlloc;

#if !defined(_WIN32)
#include <fcntl.h>
#include <sys/types.h>
#include <unistd.h>

namespace {
// Captures everything written to stderr during 'body' and returns it. The
// allocator reports through fprintf(stderr, ...) / fflush(stderr), so the
// capture window around the call sees exactly the diagnostic output.
template <class Body>
std::string CaptureStderr(Body body) {
    const int saved = dup(2);
    if (saved < 0)
        return "<dup failed>";
    char templ[] = "/tmp/fastalloc_audit_XXXXXX";
    const int fd = mkstemp(templ);
    if (fd < 0) {
        close(saved);
        return "<mkstemp failed>";
    }
    std::fflush(stderr);
    dup2(fd, 2);
    close(fd);
    body();
    std::fflush(stderr);
    dup2(saved, 2);
    close(saved);

    std::string out;
    FILE* f = std::fopen(templ, "r");
    if (f) {
        char buf[512];
        std::size_t n;
        while ((n = std::fread(buf, 1, sizeof(buf), f)) > 0)
            out.append(buf, n);
        std::fclose(f);
    }
    unlink(templ);
    return out;
}
} // namespace

// ---------------------------------------------------------------------------
// fast_alloc_audit_pointers
// ---------------------------------------------------------------------------
TEST(AuditPointersTest, BadRangesReturnEarlyWithoutOutput) {
    alignas(16) static unsigned char probe[16] = {};
    const std::string out = CaptureStderr([&] {
        fast_alloc_audit_pointers(nullptr, nullptr);
        fast_alloc_audit_pointers(nullptr, probe);
        fast_alloc_audit_pointers(probe, nullptr);
        fast_alloc_audit_pointers(probe, probe);        // empty range
        fast_alloc_audit_pointers(probe + 16, probe);   // reversed bounds
    });
    EXPECT_EQ(out, std::string());
}

TEST(AuditPointersTest, ForeignRangeReportsNoHit) {
    // The null page is mapped nowhere: no allocator head pointer can
    // target it, and the scan must say so instead of crashing.
    const std::string out = CaptureStderr([] {
        fast_alloc_audit_pointers(reinterpret_cast<const void*>(0x10000),
                                  reinterpret_cast<const void*>(0x10010));
    });
    EXPECT_NE(out.find("no allocator head pointer targets the region"), std::string::npos);
    EXPECT_EQ(out.find("IN RANGE"), std::string::npos);
}

TEST(AuditPointersTest, FreedBlocksAreFoundInAllocatorHeadArrays) {
    // Allocate enough blocks of one class to drain its TLS bin of whatever
    // earlier tests left there, then free them all: every block now in any
    // free container of this class is one of these, so the head of the
    // thread's bin (whatever the flush policy left there) is one of them,
    // and the audit must report it as a pointer into the audited region.
    std::vector<void*> blocks;
    for (int i = 0; i < 700; ++i) {
        void* p = fast_malloc(6001);
        ASSERT_NE(p, nullptr);
        blocks.push_back(p);
    }
    for (void* p : blocks)
        fast_free(p);

    const char* lo = static_cast<const char*>(blocks.front());
    const char* hi = static_cast<const char*>(blocks.back());
    if (hi < lo)
        std::swap(lo, hi);
    hi += 1;

    const std::string out = CaptureStderr([&] { fast_alloc_audit_pointers(lo, hi); });
    EXPECT_NE(out.find("-> IN RANGE"), std::string::npos);
    EXPECT_NE(out.find("pointer(s) target the region"), std::string::npos);
    EXPECT_EQ(out.find("no allocator head pointer targets the region"), std::string::npos);
}
#endif // !defined(_WIN32)

// ---------------------------------------------------------------------------
// fast_alloc_purge_thread_cache() + fast_alloc_purge()
// ---------------------------------------------------------------------------
TEST(PurgeTest, ThreadCacheFlushPlusPurgeReleasesWholeSlabs) {
    // Clean slate: the page cache holds nothing.
    FastAllocTestPurgePageCache();
    EXPECT_EQ(FastAllocTestPageCacheBytes(), 0u);

    // Own at least two whole slabs of one class (every block of the slab
    // allocated by this test).
    const fastalloc_test::BlocksBySlab by_slab = fastalloc_test::OwnedWholeSlabs(64, 2);
    ASSERT_GE(fastalloc_test::CountWholeSlabs(by_slab), 2u);

    // Free every block: they park in the calling thread's cache; the
    // slabs they came from are not empty yet, so nothing is parked in the
    // page cache.
    for (const auto& entry : by_slab) {
        for (void* p : entry.second)
            fast_free(p);
    }
    EXPECT_EQ(FastAllocTestPageCacheBytes(), 0u);

    // Flush the calling thread's cache: the blocks go back to their
    // slabs, the whole slabs empty, and their spans park in the page cache.
    fast_alloc_purge_thread_cache();
    EXPECT_GE(FastAllocTestPageCacheBytes(), 2u * 65536u);

    // The global purge returns every parked span to the OS.
    fast_alloc_purge();
    EXPECT_EQ(FastAllocTestPageCacheBytes(), 0u);

    // The allocator is fully serviceable afterwards.
    void* p = fast_malloc(64);
    ASSERT_NE(p, nullptr);
    std::memset(p, 0x5A, 64);
    fast_free(p);
}

TEST(PurgeTest, LiveBlocksSurviveBothPurgesUntouched) {
    unsigned char* small = static_cast<unsigned char*>(fast_malloc(200));
    unsigned char* large = static_cast<unsigned char*>(fast_malloc(1u << 20));
    ASSERT_NE(small, nullptr);
    ASSERT_NE(large, nullptr);
    std::memset(small, 0xA5, 200);
    std::memset(large, 0x5A, 1u << 20);

    const FastAllocStats before = fast_alloc_stats();
    fast_alloc_purge_thread_cache();
    fast_alloc_purge();
    const FastAllocStats after = fast_alloc_stats();

    // Neither the live counters nor one byte of live memory moved.
    EXPECT_EQ(after.current_live_blocks, before.current_live_blocks);
    EXPECT_EQ(after.current_live_bytes, before.current_live_bytes);
    for (int i = 0; i < 200; ++i)
        ASSERT_EQ(small[i], 0xA5) << "offset " << i;
    for (std::size_t i = 0; i < (1u << 20); i += 4096)
        ASSERT_EQ(large[i], 0x5A) << "offset " << i;
    ASSERT_EQ(large[(1u << 20) - 1], 0x5A);

    fast_free(small);
    fast_free(large);
}

// ---------------------------------------------------------------------------
// Thread-lifecycle statistics
// ---------------------------------------------------------------------------
TEST(ThreadCacheStatsTest, CreatedAndDestroyedTrackThreadLifecycle) {
    const FastAllocStats before = fast_alloc_stats();

    std::vector<std::thread> threads;
    for (int i = 0; i < 4; ++i) {
        threads.emplace_back([] {
            // One allocation is enough to give the thread its cache.
            void* p = fast_malloc(64);
            if (p)
                fast_free(p);
        });
    }
    for (auto& t : threads)
        t.join();

    const FastAllocStats after = fast_alloc_stats();
    EXPECT_GE(after.thread_caches_created, before.thread_caches_created + 4);
    EXPECT_GE(after.thread_caches_destroyed, before.thread_caches_destroyed + 4);
    EXPECT_GE(after.thread_caches_created, after.thread_caches_destroyed);
}
