// ============================================================================
// Over-aligned allocation tests.
// ============================================================================
#include <gtest/gtest.h>
#include "fast_alloc.h"
#include "fast_alloc_config.h"
#include "test_slab_helpers.h"

#include <cstring>
#include <cstdint>

using namespace FastAlloc;

TEST(AlignedTest, NaturalAlignmentDelegates) {
    void* p = fast_aligned_alloc(16, 100);
    ASSERT_NE(p, nullptr);
    EXPECT_EQ(reinterpret_cast<std::uintptr_t>(p) % 16u, 0u);
    std::memset(p, 1, 100);
    fast_free(p);
}

TEST(AlignedTest, CommonAlignments) {
    const std::size_t alignments[] = {32, 64, 128, 256, 512, 1024, 2048, 4096};
    for (std::size_t a : alignments) {
        SCOPED_TRACE(testing::Message() << "alignment=" << a);
        void* p = fast_aligned_alloc(a, 1000);
        ASSERT_NE(p, nullptr);
        EXPECT_EQ(reinterpret_cast<std::uintptr_t>(p) % a, 0u);
        // Full requested image writable.
        std::memset(p, 0x42, 1000);
        fast_free(p);
    }
}

TEST(AlignedTest, AlignmentWithOddSizes) {
    for (std::size_t a : {32u, 64u, 256u}) {
        for (std::size_t s : {1u, 2u, 17u, 63u, 255u, 4095u, 8191u}) {
            SCOPED_TRACE(testing::Message() << "align=" << a << " size=" << s);
            void* p = fast_aligned_alloc(a, s);
            ASSERT_NE(p, nullptr);
            EXPECT_EQ(reinterpret_cast<std::uintptr_t>(p) % a, 0u);
            std::memset(p, 0x77, s);
            fast_free(p);
        }
    }
}

TEST(AlignedTest, LargeAlignedAllocation) {
    void* p = fast_aligned_alloc(4096, 256 * 1024);
    ASSERT_NE(p, nullptr);
    EXPECT_EQ(reinterpret_cast<std::uintptr_t>(p) % 4096u, 0u);
    std::memset(p, 0x99, 256 * 1024);
    fast_free(p);
}

TEST(AlignedTest, ReallocPreservesAlignment) {
    void* p = fast_aligned_alloc(256, 500);
    ASSERT_NE(p, nullptr);
    std::memset(p, 0x33, 500);

    p = fast_realloc(p, 2000);
    ASSERT_NE(p, nullptr);
    EXPECT_EQ(reinterpret_cast<std::uintptr_t>(p) % 256u, 0u) << "realloc lost the over-alignment";
    for (int i = 0; i < 500; ++i) {
        ASSERT_EQ(static_cast<unsigned char*>(p)[i], 0x33);
    }
    fast_free(p);
}

TEST(AlignedTest, ReallocShrinkKeepsPointer) {
    void* p = fast_aligned_alloc(128, 4096);
    ASSERT_NE(p, nullptr);
    std::memset(p, 0x44, 4096);

    p = fast_realloc(p, 512);
    ASSERT_NE(p, nullptr);
    EXPECT_EQ(reinterpret_cast<std::uintptr_t>(p) % 128u, 0u);
    fast_free(p);
}

TEST(AlignedTest, InvalidAlignmentsRejected) {
    EXPECT_EQ(fast_aligned_alloc(0, 100), nullptr);    // zero
    EXPECT_EQ(fast_aligned_alloc(3, 100), nullptr);    // not power of two
    EXPECT_EQ(fast_aligned_alloc(48, 100), nullptr);   // not power of two
    EXPECT_EQ(fast_aligned_alloc(8192, 100), nullptr); // beyond supported max
    EXPECT_EQ(fast_aligned_alloc(1 << 20, 100), nullptr);
}

TEST(AlignedTest, ZeroSizeAligned) {
    void* p = fast_aligned_alloc(64, 0);
    ASSERT_NE(p, nullptr); // unique pointer policy
    EXPECT_EQ(reinterpret_cast<std::uintptr_t>(p) % 64u, 0u);
    fast_free(p);
}

TEST(AlignedTest, ManyAlignedBlocks) {
    std::vector<void*> ptrs;
    for (int i = 0; i < 500; ++i) {
        std::size_t a = 32u << (i % 6); // 32..1024
        void* p = fast_aligned_alloc(a, 128);
        ASSERT_NE(p, nullptr);
        EXPECT_EQ(reinterpret_cast<std::uintptr_t>(p) % a, 0u);
        std::memset(p, 0x66, 128);
        ptrs.push_back(p);
    }
    for (void* p : ptrs)
        fast_free(p);
}

TEST(AlignedTest, MixedAlignedAndRegular) {
    void* a = fast_aligned_alloc(256, 100);
    void* b = fast_malloc(100);
    void* c = fast_aligned_alloc(64, 100);
    void* d = fast_malloc(100);
    ASSERT_NE(a, nullptr);
    ASSERT_NE(b, nullptr);
    ASSERT_NE(c, nullptr);
    ASSERT_NE(d, nullptr);

    std::memset(a, 1, 100);
    std::memset(b, 2, 100);
    std::memset(c, 3, 100);
    std::memset(d, 4, 100);

    fast_free(a);
    fast_free(b);
    fast_free(c);
    fast_free(d);

    // Allocator healthy.
    void* e = fast_malloc(100);
    ASSERT_NE(e, nullptr);
    fast_free(e);
}

TEST(AlignedTest, ReallocGrowAcrossClassesPreservesAlignmentAndData) {
    // A small over-aligned block grown into a large one. The raw block that
    // carries the aligned address cannot hold the new size, so the block has
    // to move: the copy must carry the live bytes over and the new block
    // must still honour the requested alignment.
    constexpr std::size_t kAlign = 512;
    unsigned char* p = static_cast<unsigned char*>(fast_aligned_alloc(kAlign, 64));
    ASSERT_NE(p, nullptr);
    EXPECT_EQ(reinterpret_cast<std::uintptr_t>(p) % kAlign, 0u);
    for (std::size_t i = 0; i < 64; ++i)
        p[i] = static_cast<unsigned char>(0x40 + i);

    p = static_cast<unsigned char*>(fast_realloc(p, 1u << 20));
    ASSERT_NE(p, nullptr);
    EXPECT_EQ(reinterpret_cast<std::uintptr_t>(p) % kAlign, 0u)
        << "the moved block lost its alignment";
    for (std::size_t i = 0; i < 64; ++i) {
        ASSERT_EQ(p[i], static_cast<unsigned char>(0x40 + i)) << "byte " << i;
    }

    // The whole new image is ordinary usable memory.
    std::memset(p, 0x5A, 1u << 20);
    EXPECT_EQ(p[0], 0x5A);
    EXPECT_EQ(p[(1u << 20) - 1], 0x5A);
    fast_free(p);
}

TEST(AlignedTest, AlignedAllocStatsMove) {
    // Three over-aligned blocks of 100 bytes. Each is one small allocation
    // (of the raw block that carries the aligned address) and one small
    // free. The bookkeeping lives on the C library heap, so the allocator
    // sees exactly these three allocations and nothing else.
    fastalloc_test::OwnedBlocks blocks;
    const FastAllocStats before = fast_alloc_stats();
    for (std::size_t alignment : {32u, 64u, 4096u}) {
        void* p = fast_aligned_alloc(alignment, 100);
        ASSERT_NE(p, nullptr) << "alignment " << alignment;
        EXPECT_EQ(reinterpret_cast<std::uintptr_t>(p) % alignment, 0u);
        std::memset(p, 0x31, 100);
        blocks.push_back(p);
    }
    const FastAllocStats mid = fast_alloc_stats();
    EXPECT_EQ(mid.small_allocs - before.small_allocs, std::size_t{3});
    EXPECT_EQ(mid.large_allocs, before.large_allocs);
    EXPECT_EQ(mid.small_frees, before.small_frees);

    for (void* p : blocks) {
        ASSERT_EQ(static_cast<unsigned char*>(p)[99], 0x31);
        fast_free(p);
    }
    const FastAllocStats after = fast_alloc_stats();
    EXPECT_EQ(after.small_allocs, mid.small_allocs);
    EXPECT_EQ(after.small_frees - before.small_frees, std::size_t{3});
    EXPECT_EQ(after.large_frees, before.large_frees);
    EXPECT_EQ(after.current_live_blocks, before.current_live_blocks);
}
