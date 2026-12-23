// ============================================================================
// Out-of-memory handling: tests behavior under memory exhaustion.
//
// The OOM seam fails the next N OS page allocations. fast_malloc must return
// nullptr, previously allocated memory must stay valid, and the allocator
// must return to full service afterwards.
//
// NOTE ON DETERMINISM: the allocator legitimately serves requests from the
// TLS cache, partial slabs and the page-span cache WITHOUT touching the OS.
// The OOM seam only fires when a fresh page allocation is genuinely needed,
// so each test first drains those caches (PurgeAll) and/or drains partial
// slabs by repeated allocation until a fresh slab is required.
// ============================================================================
#include <gtest/gtest.h>
#include "fast_alloc.h"
#include "fast_alloc_config.h"
#include "test_hooks.h"

#include <cerrno>
#include <cstdint>
#include <cstring>
#include <vector>

using namespace FastAlloc;

namespace {
// Drop the thread large cache and the global page-span cache so the next
// large allocation is guaranteed to require a fresh OS mapping.
void PurgeAll() {
    fast_alloc_purge_thread_cache();
    FastAllocTestPurgePageCache();
}
} // namespace

TEST(OomTest, SmallAllocationFailsCleanly) {
    // The injection must not leak to other tests on any exit path.
    OomCountdownGuard guard;

    // A known live block, established BEFORE any injection. It must survive
    // the whole OOM episode byte for byte, and proves the class served a
    // request before the failure - whether this test runs first in a fresh
    // process (cold caches) or after a whole suite has warmed them.
    unsigned char* live = static_cast<unsigned char*>(fast_malloc(1237));
    ASSERT_NE(live, nullptr);
    std::memset(live, 0x5C, 1237);

    // Arm one page-allocation failure and drain the class until it fires.
    // A cold process needs its first fresh slab right away, so the very
    // first request can legitimately fail; a warm process keeps serving
    // from the thread cache and partial slabs until a fresh slab is needed.
    // Both behaviours are correct: the test must pass in either state.
    FastAllocTestSetOOMCountdown(1);
    std::vector<void*> held;
    for (;;) {
        errno = 0;
        void* p = fast_malloc(1237);
        if (p == nullptr) {
            // POSIX: a failed allocation reports ENOMEM.
            EXPECT_EQ(errno, ENOMEM);
            break;
        }
        held.push_back(p);
        ASSERT_LT(held.size(), 100000u) << "OOM never fired";
    }
    // The armed failure was actually consumed by a page allocation.
    EXPECT_EQ(FastAllocTestGetOOMCountdown(), 0);

    // Blocks owned before the failure are untouched by it.
    for (int i = 0; i < 1237; ++i) {
        ASSERT_EQ(live[i], 0x5C) << "offset " << i;
    }

    // Allocator fully recovered once the countdown was spent.
    void* q = fast_malloc(1237);
    ASSERT_NE(q, nullptr);
    std::memset(q, 0, 1237);
    EXPECT_NE(q, live);
    fast_free(q);

    for (void* h : held)
        fast_free(h);
    fast_free(live);
}

TEST(OomTest, LargeAllocationFailsCleanly) {
    OomCountdownGuard guard;
    PurgeAll();
    FastAllocTestSetOOMCountdown(1);
    void* p = fast_malloc(1024 * 1024);
    EXPECT_EQ(p, nullptr);
    FastAllocTestSetOOMCountdown(0);

    void* q = fast_malloc(1024 * 1024);
    ASSERT_NE(q, nullptr);
    std::memset(q, 0, 1024);
    fast_free(q);
}

TEST(OomTest, ExistingMemoryStaysValidDuringOom) {
    OomCountdownGuard guard;
    unsigned char* a = static_cast<unsigned char*>(fast_malloc(256));
    ASSERT_NE(a, nullptr);
    std::memset(a, 0x77, 256);

    PurgeAll();
    FastAllocTestSetOOMCountdown(100);
    for (int i = 0; i < 100; ++i) {
        EXPECT_EQ(fast_malloc(9999 + i * 4096 + 1), nullptr); // all fail
    }
    FastAllocTestSetOOMCountdown(0);

    // 'a' untouched through the whole OOM episode.
    for (int i = 0; i < 256; ++i) {
        ASSERT_EQ(a[i], 0x77);
    }
    fast_free(a);
}

TEST(OomTest, OomCountdownActuallyCounts) {
    OomCountdownGuard guard;
    PurgeAll();
    FastAllocTestSetOOMCountdown(2);
    EXPECT_EQ(FastAllocTestGetOOMCountdown(), 2);
    EXPECT_EQ(fast_malloc(55555), nullptr); // consumes one
    EXPECT_EQ(FastAllocTestGetOOMCountdown(), 1);
    EXPECT_EQ(fast_malloc(55555), nullptr); // consumes the other
    EXPECT_EQ(FastAllocTestGetOOMCountdown(), 0);
    // Countdown exhausted: allocation succeeds again.
    void* p = fast_malloc(55555);
    ASSERT_NE(p, nullptr);
    fast_free(p);
}

TEST(OomTest, AllocatorUsableAfterRepeatedOom) {
    OomCountdownGuard guard;
    // Hammer the failure path, then verify recovery each time. Unique large
    // sizes + purge guarantee a fresh page span is required every round.
    for (int round = 0; round < 8; ++round) {
        const std::size_t sz = 64u * 1024 + round * 8192 + 1;
        PurgeAll();
        FastAllocTestSetOOMCountdown(1);
        EXPECT_EQ(fast_malloc(sz), nullptr) << "round " << round;
        FastAllocTestSetOOMCountdown(0);
        void* p = fast_malloc(sz);
        ASSERT_NE(p, nullptr) << "round " << round;
        std::memset(p, 0x21, 256);
        fast_free(p);
    }
    PurgeAll();
}

TEST(OomTest, ThreadCacheStillServesFastPathDuringOom) {
    OomCountdownGuard guard;
    // Populate the thread-local cache first.
    void* warm[64];
    for (int i = 0; i < 64; ++i) {
        warm[i] = fast_malloc(48);
        ASSERT_NE(warm[i], nullptr);
    }
    for (int i = 0; i < 64; ++i)
        fast_free(warm[i]);

    // OOM only affects the SLOW path (OS allocation): the TLS cache must
    // still hand out cached blocks.
    FastAllocTestSetOOMCountdown(50);
    void* p = fast_malloc(48);
    EXPECT_NE(p, nullptr); // served from TLS cache, no OS call
    fast_free(p);
    FastAllocTestSetOOMCountdown(0);
}

// POSIX asks of malloc that a failed allocation reports ENOMEM. A request
// that cannot be represented is refused the same way; an alignment that is
// not a power of two inside the supported range reports EINVAL.
TEST(OomTest, RefusedAllocationReportsErrno) {
    OomCountdownGuard guard;
    PurgeAll();
    FastAllocTestSetOOMCountdown(2);
    errno = 0;
    EXPECT_EQ(fast_malloc(1u << 20), nullptr);
    EXPECT_EQ(errno, ENOMEM);
    errno = 0;
    EXPECT_EQ(fast_calloc(1024, 4096), nullptr);
    EXPECT_EQ(errno, ENOMEM);
    FastAllocTestSetOOMCountdown(0);

    errno = 0;
    EXPECT_EQ(fast_malloc(SIZE_MAX), nullptr);
    EXPECT_EQ(errno, ENOMEM);
    errno = 0;
    EXPECT_EQ(fast_calloc(SIZE_MAX, 3), nullptr);
    EXPECT_EQ(errno, ENOMEM);
    // size + alignment + 32 does not fit in size_t.
    errno = 0;
    EXPECT_EQ(fast_aligned_alloc(64, SIZE_MAX - 100), nullptr);
    EXPECT_EQ(errno, ENOMEM);
    PurgeAll();
    FastAllocTestSetOOMCountdown(1);
    errno = 0;
    EXPECT_EQ(fast_aligned_alloc(64, 1u << 20), nullptr);
    EXPECT_EQ(errno, ENOMEM);
    FastAllocTestSetOOMCountdown(0);

    for (std::size_t alignment : {std::size_t(0), std::size_t(48), std::size_t(8192)}) {
        errno = 0;
        EXPECT_EQ(fast_aligned_alloc(alignment, 16), nullptr) << "alignment " << alignment;
        EXPECT_EQ(errno, EINVAL) << "alignment " << alignment;
    }

    // The allocator is unaffected by the refusals.
    void* p = fast_malloc(1u << 20);
    ASSERT_NE(p, nullptr);
    fast_free(p);
}

// A realloc that cannot get the memory for the new size returns nullptr and
// reports ENOMEM, and the old block is still there, unchanged.
TEST(OomTest, ReallocFailureReportsErrnoAndKeepsTheBlock) {
    OomCountdownGuard guard;
    // Copy path: a small block grown into a large one.
    unsigned char* small = static_cast<unsigned char*>(fast_malloc(100));
    ASSERT_NE(small, nullptr);
    std::memset(small, 0x77, 100);
    PurgeAll();
    FastAllocTestSetOOMCountdown(1);
    errno = 0;
    EXPECT_EQ(fast_realloc(small, 1u << 20), nullptr);
    EXPECT_EQ(errno, ENOMEM);
    FastAllocTestSetOOMCountdown(0);
    for (int i = 0; i < 100; ++i)
        ASSERT_EQ(small[i], 0x77) << "byte " << i;

    // Grow-copy path of an over-aligned block.
    unsigned char* aligned = static_cast<unsigned char*>(fast_aligned_alloc(64, 100));
    ASSERT_NE(aligned, nullptr);
    ASSERT_EQ(reinterpret_cast<std::uintptr_t>(aligned) & 63u, 0u);
    std::memset(aligned, 0x99, 100);
    PurgeAll();
    FastAllocTestSetOOMCountdown(1);
    errno = 0;
    EXPECT_EQ(fast_realloc(aligned, 1u << 20), nullptr);
    EXPECT_EQ(errno, ENOMEM);
    FastAllocTestSetOOMCountdown(0);
    for (int i = 0; i < 100; ++i)
        ASSERT_EQ(aligned[i], 0x99) << "byte " << i;

    // Both blocks still resize and free normally afterwards.
    void* grown = fast_realloc(small, 1u << 20);
    ASSERT_NE(grown, nullptr);
    for (int i = 0; i < 100; ++i)
        ASSERT_EQ(static_cast<unsigned char*>(grown)[i], 0x77) << "byte " << i;
    fast_free(grown);
    fast_free(aligned);
}

// calloc of a large block takes the same slow path as malloc: the armed
// countdown is spent on it once, and a later calloc is served again and
// hands out zeroed memory.
TEST(OomTest, CallocReturnsNullUnderOom) {
    OomCountdownGuard guard;
    PurgeAll();
    FastAllocTestSetOOMCountdown(1);
    EXPECT_EQ(fast_calloc(64 * 1024, 16), nullptr);
    EXPECT_EQ(FastAllocTestGetOOMCountdown(), 0);
    FastAllocTestSetOOMCountdown(0);

    unsigned char* q = static_cast<unsigned char*>(fast_calloc(64 * 1024, 16));
    ASSERT_NE(q, nullptr);
    for (std::size_t i = 0; i < 64 * 1024 * 16; ++i) {
        ASSERT_EQ(q[i], 0) << "calloc handed out dirty memory at " << i;
    }
    fast_free(q);
}
