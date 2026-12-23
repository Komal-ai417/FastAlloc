// ============================================================================
// Contract tests for documented behaviours of the public API that the
// existing suites do not pin down:
//
//   - errno is left alone by every SUCCESSFUL call (fast_alloc.h: "A
//     successful call leaves errno alone"); the suites only check the
//     failure values EINVAL/ENOMEM.
//   - zero-size allocations carry one usable byte (fast_alloc.h: "1 byte
//     usable"), beyond being unique and non-null.
//   - realloc to the same size / within the same size class keeps the
//     pointer: the in-place resize contract, for small and large blocks.
//   - fast_free_sized with the exact request size and with the class's
//     usable size: both hints must agree with the block's class, so the
//     release fast path actually frees (verified through the free counter).
//   - realloc(p, 0) on an ALIGNED block is a free (C11 semantics), not a
//     crash or a resize.
//   - large calloc zero-fills the whole span, not just the first page.
// ============================================================================
#include <gtest/gtest.h>

#include "fast_alloc.h"
#include "fast_alloc_config.h"

#include <cerrno>
#include <cstring>
#include <vector>

using namespace FastAlloc;

TEST(ErrnoContractTest, SuccessfulCallsLeaveErrnoAlone) {
    errno = 42;
    void* p = fast_malloc(64);
    ASSERT_NE(p, nullptr);
    EXPECT_EQ(errno, 42) << "fast_malloc success";

    errno = 42;
    void* z = fast_calloc(16, 4);
    ASSERT_NE(z, nullptr);
    EXPECT_EQ(errno, 42) << "fast_calloc success";

    errno = 42;
    void* a = fast_aligned_alloc(64, 100);
    ASSERT_NE(a, nullptr);
    EXPECT_EQ(errno, 42) << "fast_aligned_alloc success";

    errno = 42;
    void* r = fast_realloc(p, 128);
    ASSERT_NE(r, nullptr);
    EXPECT_EQ(errno, 42) << "fast_realloc success";

    errno = 42;
    fast_free_sized(r, 128);
    EXPECT_EQ(errno, 42) << "fast_free_sized success";

    errno = 42;
    fast_free(z);
    EXPECT_EQ(errno, 42) << "fast_free success";

    errno = 42;
    fast_free(a);
    EXPECT_EQ(errno, 42) << "fast_free of an aligned block";
}

TEST(ZeroSizeContractTest, ZeroSizePointerCarriesOneUsableByte) {
    void* p = fast_malloc(0);
    ASSERT_NE(p, nullptr);
    *static_cast<unsigned char*>(p) = 0xAB;
    EXPECT_EQ(*static_cast<unsigned char*>(p), 0xAB);
    fast_free(p);

    // calloc(0, n) and calloc(n, 0): unique non-null pointers, each with
    // the same one usable byte.
    void* c1 = fast_calloc(0, 9);
    void* c2 = fast_calloc(9, 0);
    ASSERT_NE(c1, nullptr);
    ASSERT_NE(c2, nullptr);
    EXPECT_NE(c1, c2);
    *static_cast<unsigned char*>(c1) = 1;
    *static_cast<unsigned char*>(c2) = 2;
    EXPECT_EQ(*static_cast<unsigned char*>(c1), 1);
    EXPECT_EQ(*static_cast<unsigned char*>(c2), 2);
    fast_free(c1);
    fast_free(c2);
}

TEST(ReallocIdentityTest, SameSizeKeepsTheSamePointerSmallAndLarge) {
    unsigned char* p = static_cast<unsigned char*>(fast_malloc(64));
    ASSERT_NE(p, nullptr);
    std::memset(p, 0x5A, 64);
    errno = 0;
    unsigned char* q = static_cast<unsigned char*>(fast_realloc(p, 64));
    EXPECT_EQ(q, p);
    EXPECT_EQ(errno, 0);
    for (int i = 0; i < 64; ++i)
        ASSERT_EQ(q[i], 0x5A) << "offset " << i;
    fast_free(q);

    // Large block: the page-rounded span already has room for the same
    // request, so the pointer stays and the payload is untouched.
    unsigned char* big = static_cast<unsigned char*>(fast_malloc(1u << 20));
    ASSERT_NE(big, nullptr);
    std::memset(big, 0xC7, 1u << 20);
    errno = 0;
    unsigned char* big2 = static_cast<unsigned char*>(fast_realloc(big, 1u << 20));
    EXPECT_EQ(big2, big);
    EXPECT_EQ(errno, 0);
    for (std::size_t i = 0; i < (1u << 20); i += 4096)
        ASSERT_EQ(big2[i], 0xC7) << "offset " << i;
    ASSERT_EQ(big2[(1u << 20) - 1], 0xC7);
    fast_free(big2);
}

TEST(ReallocIdentityTest, WithinClassResizeKeepsTheSamePointer) {
    // A resize that stays inside the block's own size class never moves
    // the block, up to the class's full usable size and back down again.
    const std::size_t r1 = 100;
    const std::size_t cls = RequestToClass(r1);
    const std::size_t r2 = UsableSize(cls); // the largest request of the class
    ASSERT_EQ(RequestToClass(r2), cls);     // both requests share the class

    unsigned char* p = static_cast<unsigned char*>(fast_malloc(r1));
    ASSERT_NE(p, nullptr);
    std::memset(p, 0xC3, r1);

    unsigned char* grown = static_cast<unsigned char*>(fast_realloc(p, r2));
    EXPECT_EQ(grown, p);
    for (std::size_t i = 0; i < r1; ++i)
        ASSERT_EQ(grown[i], 0xC3) << "offset " << i;

    unsigned char* shrunk = static_cast<unsigned char*>(fast_realloc(grown, r1));
    EXPECT_EQ(shrunk, p);
    for (std::size_t i = 0; i < r1; ++i)
        ASSERT_EQ(shrunk[i], 0xC3) << "offset " << i;
    fast_free(shrunk);
}

TEST(FreeSizedContractTest, ExactRequestAndUsableHintsBothFree) {
    const FastAllocStats before = fast_alloc_stats();

    // Hint = the exact request size.
    void* p1 = fast_malloc(100);
    ASSERT_NE(p1, nullptr);
    fast_free_sized(p1, 100);

    // Hint = the class's usable size: still the same class, so the hint
    // agrees with the block header and the fast path applies.
    void* p2 = fast_malloc(100);
    ASSERT_NE(p2, nullptr);
    fast_free_sized(p2, UsableSize(RequestToClass(100)));

    // Both frees were taken (the counter moved by exactly two).
    const FastAllocStats after = fast_alloc_stats();
    EXPECT_EQ(after.small_frees - before.small_frees, 2u);

    // The allocator stays healthy.
    void* live = fast_malloc(100);
    ASSERT_NE(live, nullptr);
    fast_free(live);
}

TEST(ReallocZeroContractTest, AlignedBlockReallocToZeroIsAFree) {
    void* p = fast_aligned_alloc(64, 100);
    ASSERT_NE(p, nullptr);
    errno = 0;
    void* r = fast_realloc(p, 0);
    EXPECT_EQ(r, nullptr); // C11 semantics: the block is freed
    EXPECT_EQ(errno, 0);   // a successful free is not an error
    // (p is gone; nothing more is asserted about it)
}

TEST(CallocContractTest, LargeCallocZeroesTheWholeSpan) {
    unsigned char* p = static_cast<unsigned char*>(fast_calloc(3, 1u << 20));
    ASSERT_NE(p, nullptr);
    for (std::size_t i = 0; i < 3 * (1u << 20); i += 997)
        ASSERT_EQ(p[i], 0) << "offset " << i;
    ASSERT_EQ(p[3 * (1u << 20) - 1], 0);
    // Zeroed memory must also be writable end to end.
    p[0] = 1;
    p[3 * (1u << 20) - 1] = 2;
    fast_free(p);
}

// The (nullptr, 0) corner resolved from the source and the header: C11 says
// realloc(NULL, n) is malloc(n) and realloc(p, 0) frees p; combined, a null
// pointer with a zero size is a free of nothing - a no-op that returns
// nullptr WITHOUT allocating (a malloc(0) here would hand out a block that
// the caller has no way to learn about: it is lost).
TEST(ReallocZeroContractTest, NullPointerWithZeroSizeIsANoOpNotAnAllocation) {
    const FastAllocStats before = fast_alloc_stats();
    errno = 0;
    void* r = fast_realloc(nullptr, 0);
    EXPECT_EQ(r, nullptr); // C11: free(nullptr)-equivalent, returns nullptr
    EXPECT_EQ(errno, 0);   // no error: nothing was attempted
    // No allocation happened: the live counters did not move.
    const FastAllocStats after = fast_alloc_stats();
    EXPECT_EQ(after.current_live_blocks, before.current_live_blocks);
    EXPECT_EQ(after.current_live_bytes, before.current_live_bytes);
}
