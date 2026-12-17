// ============================================================================
// Debug-instrumentation tests: canaries, red zones, double-free detection,
// invalid-free detection, UAF poison, leak reporting, statistics.
//
// The detection tests are meaningful ONLY in FASTALLOC_DEBUG builds; in
// release builds they are skipped (detection is intentionally absent there).
// Violations abort the process: we run them in forked children via Google
// Test death tests and match the diagnostic text on stderr.
// ============================================================================
#include <gtest/gtest.h>
#include "fast_alloc.h"
#include "fast_alloc_config.h"
#include "debug_aid.h"
#include "slab.h"
#include "test_slab_helpers.h"

#include <algorithm>
#include <cstring>
#include <cstdlib>
#include <vector>

using namespace FastAlloc;

#if FASTALLOC_DEBUG_ENABLED && !defined(_WIN32)

// ---------------------------------------------------------------------------
// Detection tests (death tests - each runs in a forked child)
// ---------------------------------------------------------------------------
TEST(DebugAidsDeathTest, DoubleFreeIsDetected) {
    void* p = fast_malloc(64);
    ASSERT_NE(p, nullptr);
    fast_free(p);
    EXPECT_DEATH(fast_free(p), "DOUBLE FREE");
}

TEST(DebugAidsDeathTest, DoubleFreeLargeIsDetected) {
    void* p = fast_malloc(64 * 1024);
    ASSERT_NE(p, nullptr);
    fast_free(p);
    EXPECT_DEATH(fast_free(p), "DOUBLE FREE");
}

// realloc resizes only a block its caller still owns. A returned block is
// rejected the same way a second free is, whether the request would shrink
// the block or grow it.
TEST(DebugAidsDeathTest, ReallocOfFreedBlockIsDetected) {
    void* p = fast_malloc(64);
    ASSERT_NE(p, nullptr);
    fast_free(p);
    EXPECT_DEATH(fast_realloc(p, 32), "DOUBLE FREE");
    EXPECT_DEATH(fast_realloc(p, 64 * 1024), "DOUBLE FREE");
}

TEST(DebugAidsDeathTest, ReallocOfFreedAlignedBlockIsDetected) {
    void* p = fast_aligned_alloc(64, 1000);
    ASSERT_NE(p, nullptr);
    fast_free(p);
    EXPECT_DEATH(fast_realloc(p, 500), "DOUBLE FREE");
}

TEST(DebugAidsDeathTest, InvalidFreeStackPointerIsDetected) {
    // A pointer FastAlloc never allocated must be rejected instead of
    // corrupting the arena. Under ASan, the sanitizer itself may catch
    // the invalid access first - both diagnostics confirm rejection.
    //
    // The stack slot is 16-byte aligned, so nothing in its value marks it as
    // garbage: only its address does, which lies outside the memory the
    // allocator holds. Nothing is read through it.
    EXPECT_DEATH(
        {
            alignas(16) int stack_var = 0;
            fast_free(&stack_var);
        },
        "not live|stack-buffer|FATAL");
}

// The same address check stands in front of realloc: a stack object is not a
// block, whatever size is asked for.
TEST(DebugAidsDeathTest, InvalidReallocStackPointerIsDetected) {
    EXPECT_DEATH(
        {
            alignas(16) int stack_var = 0;
            void* r = fast_realloc(&stack_var, 128);
            (void)r;
        },
        "INVALID FREE|not live|stack-buffer|FATAL");
}

// The lowest address a mapping can have, mapped nowhere in practice: aligned,
// and inside the range where the program's objects live, so it is told apart
// from garbage only by the memory the allocator holds.
TEST(DebugAidsDeathTest, InvalidFreeOfLowAlignedAddressIsDetected) {
    EXPECT_DEATH(fast_free(reinterpret_cast<void*>(0x10000)), "INVALID FREE");
}

TEST(DebugAidsDeathTest, BufferOverflowRearCanaryIsDetected) {
    EXPECT_DEATH(
        {
            unsigned char* p = static_cast<unsigned char*>(fast_malloc(16));
            p[16] = 0x41; // one byte past the requested image -> red zone
            fast_free(p); // the red-zone check fires HERE
        },
        "OVERFLOW|not live|FATAL");
}

TEST(DebugAidsDeathTest, BufferUnderflowFrontCanaryIsDetected) {
    EXPECT_DEATH(
        {
            unsigned char* p = static_cast<unsigned char*>(fast_malloc(16));
            p[-1] = 0x41; // one byte before the user image -> front canary
            fast_free(p);
        },
        "UNDERFLOW|not live|FATAL");
}

TEST(DebugAidsDeathTest, LargeBlockUnderflowDestroysHeader) {
    EXPECT_DEATH(
        {
            unsigned char* p = static_cast<unsigned char*>(fast_malloc(64 * 1024));
            p[-1] = 0x41; // overwrites the large header's alloc_size field
            fast_free(p);
        },
        "UNDERFLOW|bad magic|corrupted|not live|FATAL");
}

TEST(DebugAidsDeathTest, UseAfterFreeWriteIsDetectedOnReuse) {
    // Write AFTER free, then allocate the same class again: the poison
    // check on allocation must fire.
    EXPECT_DEATH(
        {
            unsigned char* p = static_cast<unsigned char*>(fast_malloc(32));
            fast_free(p);
            p[8] = 0x42; // UAF write past the free-list link (offset 8..16 is poison)
            void* q = fast_malloc(32);
            (void)q;
        },
        "use-after-free|FATAL");
}

// FreeBlock::next shares its storage with the first eight bytes of the user
// area. A write through a dangling pointer to a block that has already gone
// back to its slab rewrites the slab's free list; the slab must refuse to
// follow the link instead of reading through it.
TEST(DebugAidsDeathTest, StaleWriteIntoSlabFreeListIsDetected) {
    EXPECT_DEATH(
        {
            // More returned blocks than a thread cache hands on without the
            // slabs, and one in four still owned, so that no slab is released.
            const std::size_t request = 200;
            std::vector<void*> owned;
            std::vector<void*> returned;
            for (std::size_t i = 0; i < 1201; ++i) {
                void* p = fast_malloc(request);
                if (!p)
                    std::abort();
                std::memset(p, 0x5A, request);
                (i % 4 == 0 ? owned : returned).push_back(p);
            }
            if (owned.size() != 301 || returned.size() != 900)
                std::abort();
            for (void* p : returned)
                fast_free(p);
            fast_alloc_purge_thread_cache();

            // A returned block on the free list of its slab, with a successor
            // behind it (the link of a last node is never read).
            void* stale = nullptr;
            for (void* p : returned) {
                auto* block = reinterpret_cast<FreeBlock*>(static_cast<char*>(p) - USER_OFFSET);
                if (block->next == nullptr)
                    continue;
                const FreeBlock* node = block->slab->free_list;
                while (node != nullptr && node != block)
                    node = node->next;
                if (node == block) {
                    stale = p;
                    break;
                }
            }
            if (!stale)
                std::abort();

            // The stale write, through the pointer that was already returned.
            const std::uintptr_t link = 8;
            std::memcpy(stale, &link, sizeof(link));

            // Draining the class reaches the free list of that slab.
            for (std::size_t i = 0; i < 4000; ++i) {
                void* p = fast_malloc(request);
                if (!p)
                    std::abort();
                std::memset(p, 0x66, request);
            }
        },
        "INTERNAL INVARIANT VIOLATED");
}

// FreeBlock::slab is the word right before the user area. A program bug can
// replace it (a length field kept at the wrong offset, a stale write into the
// header of a returned block) and leave the rest of the header intact. A
// block whose header names a slab that does not own it must be refused when
// it is freed, and again when the batch it travels with reaches the slabs:
// followed, the address puts the block on the free list of another slab, or
// writes slab fields into a live block.
namespace {

struct ForeignSlabSetup {
    const Slab* named = nullptr; // the slab the header will name
    void* block = nullptr;       // the block whose header is corrupted
    std::vector<void*> batch;    // returned with it, so the batch reaches the slabs
    std::vector<void*> owned;    // everything that stays owned
};

ForeignSlabSetup SetupForeignSlab() {
    ForeignSlabSetup s;
    auto by_slab = fastalloc_test::OwnedWholeSlabs(1000, 3);
    std::vector<const Slab*> whole;
    for (const auto& entry : by_slab) {
        if (entry.second.size() == entry.first->total_blocks) {
            whole.push_back(entry.first);
        }
    }
    if (whole.size() < 3)
        std::abort();
    s.named = whole[0];
    s.owned = {by_slab[whole[0]][0], by_slab[whole[1]][0]};
    s.block = by_slab[whole[1]][1];
    s.batch.assign(by_slab[whole[2]].begin(), by_slab[whole[2]].end());
    for (const auto& entry : by_slab) {
        for (void* q : entry.second) {
            const bool kept = std::find(s.owned.begin(), s.owned.end(), q) != s.owned.end() ||
                              q == s.block || entry.first == whole[2];
            if (!kept)
                fast_free(q);
        }
    }
    fast_alloc_purge_thread_cache();
    if (s.named->free_blocks != s.named->total_blocks - 1)
        std::abort();
    return s;
}

} // namespace

TEST(DebugAidsDeathTest, BlockNamingAnotherSlabIsRejectedAtFree) {
    EXPECT_DEATH(
        {
            ForeignSlabSetup s = SetupForeignSlab();
            const_cast<FreeBlock*>(fastalloc_test::BlockOf(s.block))->slab =
                const_cast<Slab*>(s.named);
            fast_free(s.block);
            std::abort();
        },
        "CORRUPT BLOCK HEADER");
}

TEST(DebugAidsDeathTest, BlockNamingAnotherSlabIsRejectedAtFlush) {
    EXPECT_DEATH(
        {
            ForeignSlabSetup s = SetupForeignSlab();
            fast_free(s.block);
            // The stale write, into the header of the returned block.
            const_cast<FreeBlock*>(fastalloc_test::BlockOf(s.block))->slab =
                const_cast<Slab*>(s.named);
            for (void* q : s.batch)
                fast_free(q);
            fast_alloc_purge_thread_cache();
            std::abort();
        },
        "CORRUPT BLOCK HEADER");
}

TEST(DebugAidsDeathTest, BlockNamingALiveBlockIsDetected) {
    EXPECT_DEATH(
        {
            void* host = fast_malloc(200);
            if (!host)
                std::abort();
            std::memset(host, 0, 200);
            void* p = fast_malloc(200);
            if (!p)
                std::abort();
            const_cast<FreeBlock*>(fastalloc_test::BlockOf(p))->slab =
                reinterpret_cast<Slab*>(host);
            fast_free(p);
            std::abort();
        },
        "CORRUPT SLAB HEADER");
}

// ---------------------------------------------------------------------------
// Leak reporting
// ---------------------------------------------------------------------------
TEST(DebugAidsTest, LeakRegistryTracksLiveBlocks) {
    FastAllocStats before = fast_alloc_stats();

    void* a = fast_malloc(100);
    ASSERT_NE(a, nullptr);
    void* b = fast_malloc(200);
    ASSERT_NE(b, nullptr);
    fast_free(a);

    FastAllocStats mid = fast_alloc_stats();
    EXPECT_EQ(mid.current_live_blocks, before.current_live_blocks + 1);
    EXPECT_EQ(mid.current_live_bytes, before.current_live_bytes + 200);

    fast_free(b);
    FastAllocStats after = fast_alloc_stats();
    EXPECT_EQ(after.current_live_blocks, before.current_live_blocks);
    EXPECT_EQ(after.current_live_bytes, before.current_live_bytes);
}

// The registry itself, read directly: a small block and a large span are
// both entered at the size that was asked for, and both leave again when
// they are returned. In a debug build the live counters of fast_alloc_stats()
// are these numbers.
TEST(DebugAidsTest, RegistryTracksSmallAndLargeBlocks) {
    AllocRegistry& registry = AllocRegistry::GetInstance();
    const std::size_t count0 = registry.live_count();
    const std::size_t bytes0 = registry.live_bytes();
    EXPECT_EQ(fast_alloc_stats().current_live_blocks, count0);
    EXPECT_EQ(fast_alloc_stats().current_live_bytes, bytes0);

    void* small = fast_malloc(100);
    ASSERT_NE(small, nullptr);
    EXPECT_EQ(registry.live_count(), count0 + 1);
    EXPECT_EQ(registry.live_bytes(), bytes0 + 100);

    void* large = fast_malloc(64 * 1024);
    ASSERT_NE(large, nullptr);
    EXPECT_EQ(registry.live_count(), count0 + 2);
    EXPECT_EQ(registry.live_bytes(), bytes0 + 100 + 64 * 1024);
    EXPECT_EQ(fast_alloc_stats().current_live_bytes, bytes0 + 100 + 64 * 1024);

    fast_free(small);
    EXPECT_EQ(registry.live_count(), count0 + 1);
    EXPECT_EQ(registry.live_bytes(), bytes0 + 64 * 1024);

    fast_free(large);
    EXPECT_EQ(registry.live_count(), count0);
    EXPECT_EQ(registry.live_bytes(), bytes0);
}

TEST(DebugAidsTest, StatsReportPeak) {
    void* a = fast_malloc(1024);
    ASSERT_NE(a, nullptr);
    void* b = fast_malloc(4096);
    ASSERT_NE(b, nullptr);
    fast_free(a);
    FastAllocStats s = fast_alloc_stats();
    EXPECT_GE(s.peak_live_blocks, 2u);
    fast_free(b);
}

// ---------------------------------------------------------------------------
// Canary positive behaviour: well-behaved code is NOT interrupted
// ---------------------------------------------------------------------------
TEST(DebugAidsTest, ExactSizeWritesNeverTrip) {
    // Writing every byte of the requested image across many classes must
    // never trigger any check.
    for (std::size_t s = 1; s <= 4096; s = s * 2 + 3) {
        unsigned char* p = static_cast<unsigned char*>(fast_malloc(s));
        ASSERT_NE(p, nullptr);
        std::memset(p, 0xAA, s);
        fast_free(p);
    }
    SUCCEED();
}

TEST(DebugAidsTest, ViolationHandlerHook) {
    // A custom handler can observe violations before termination. Run in a
    // child process so the abort does not kill the test binary.
    EXPECT_EXIT(
        {
            static ViolationInfo captured{};
            SetViolationHandler([](const ViolationInfo& info) {
                captured = info;
                std::fprintf(stderr, "HOOK-FIRED kind=%d ptr=%p\n", static_cast<int>(info.kind),
                             info.ptr);
                std::abort();
            });
            void* p = fast_malloc(64);
            fast_free(p);
            fast_free(p); // double free -> handler must run
        },
        ::testing::KilledBySignal(SIGABRT), "HOOK-FIRED kind=1");
}

#endif // FASTALLOC_DEBUG_ENABLED && !_WIN32

// ---------------------------------------------------------------------------
// Logging API (available whenever logging is compiled in)
// ---------------------------------------------------------------------------
#if FASTALLOC_LOGGING_ENABLED
TEST(DebugAidsTest, LogLevelSetGet) {
    fast_alloc_log_set_level(0);
    EXPECT_EQ(static_cast<int>(LogGetLevel()), 0);
    fast_alloc_log_set_level(4);
    EXPECT_EQ(static_cast<int>(LogGetLevel()), 4);
    fast_alloc_log_set_level(0);
}
#else
TEST(DebugAidsTest, LogLevelNoopInRelease) {
    fast_alloc_log_set_level(4); // must be a silent no-op
    SUCCEED();
}
#endif

// ---------------------------------------------------------------------------
// Leak dump entry point exists and does not crash in either mode
// ---------------------------------------------------------------------------
TEST(DebugAidsTest, DumpLeaksDoesNotCrash) {
    void* p = fast_malloc(64);
    ASSERT_NE(p, nullptr);
    fast_alloc_dump_leaks(); // live allocation present
    fast_free(p);
    fast_alloc_dump_leaks(); // clean
    SUCCEED();
}

// The release-mode companion of the corrupt-header death tests. Without the
// registry a header that names no slab cannot be sorted out with certainty,
// so the block is dropped: nothing is freed through it and nothing is
// counted, the block stays leaked and the allocator keeps serving.
TEST(DebugAidsTest, CorruptedBlockIsDroppedAndAllocatorSurvives) {
#if FASTALLOC_DEBUG_ENABLED
    GTEST_SKIP() << "a debug build reports the destroyed header and stops (see the death tests)";
#else
    const FastAllocStats before = fast_alloc_stats();
    unsigned char* p = static_cast<unsigned char*>(fast_malloc(64));
    ASSERT_NE(p, nullptr);
    std::memset(p, 0x5A, 64);

    // The header's slab pointer sits 16 bytes in front of the user area.
    void* const no_slab = reinterpret_cast<void*>(0x123456789ABCDEF0ull);
    std::memcpy(p - USER_OFFSET, &no_slab, sizeof(no_slab));
    fast_free(p);

    // Nothing was returned: the block is still counted as live.
    EXPECT_EQ(fast_alloc_stats().current_live_blocks, before.current_live_blocks + 1);

    // The allocator stays serviceable, and the block it hands out now is not
    // the one whose header was destroyed.
    unsigned char* q = static_cast<unsigned char*>(fast_malloc(64));
    ASSERT_NE(q, nullptr);
    EXPECT_NE(q, p);
    std::memset(q, 0x5A, 64);
    EXPECT_EQ(q[63], 0x5A);
    fast_free(q);
    EXPECT_EQ(fast_alloc_stats().current_live_blocks, before.current_live_blocks + 1);
#endif
}

// Regression guard: the aligned in-place shrink must update BOTH the stash
// and the registry record - skipping the registry over-reports
// current_live_bytes by (old - new) until the block is freed. The registry
// is the source of truth for live-bytes in debug builds, so the deltas
// must be exact - the test is debug-only (release live-bytes are
// approximate by contract).
#if FASTALLOC_DEBUG_ENABLED && !defined(_WIN32)
TEST(DebugAidsTest, AlignedReallocShrinkUpdatesRegistry) {
    fast_alloc_purge_thread_cache();
    FastAllocStats t0 = fast_alloc_stats();

    void* p = fast_aligned_alloc(64, 100 * 1024);
    ASSERT_NE(p, nullptr);
    FastAllocStats t1 = fast_alloc_stats();
    EXPECT_EQ(t1.current_live_bytes - t0.current_live_bytes, 100u * 1024)
        << "aligned allocation not counted at its logical size";

    void* q = fast_realloc(p, 40 * 1024); // in-place shrink, same alignment
    ASSERT_EQ(q, p);
    FastAllocStats t2 = fast_alloc_stats();
    EXPECT_EQ(t2.current_live_bytes - t0.current_live_bytes, 40u * 1024)
        << "aligned shrink did not update the registry size";

    fast_free(q);
    FastAllocStats t3 = fast_alloc_stats();
    EXPECT_EQ(t3.current_live_bytes, t0.current_live_bytes)
        << "aligned block free did not return live bytes to the baseline";
}
#endif // FASTALLOC_DEBUG_ENABLED && !_WIN32
