// ============================================================================
// Size-class boundary tests and slab-path data integrity.
// ============================================================================
#include <gtest/gtest.h>
#include "fast_alloc.h"
#include "fast_alloc_config.h"

#include <cstring>
#include <cstdint>
#include <vector>

using namespace FastAlloc;

namespace {
// Exercise a request size: allocate, fill with a rolling pattern across the
// FULL requested image, verify, free, re-allocate, verify the block comes
// back reusable.
void ExerciseSize(std::size_t s) {
    SCOPED_TRACE(testing::Message() << "size=" << s);
    unsigned char* p = static_cast<unsigned char*>(fast_malloc(s));
    ASSERT_NE(p, nullptr);
    for (std::size_t i = 0; i < s; ++i) {
        p[i] = static_cast<unsigned char>((i * 31 + s) & 0xFF);
    }
    for (std::size_t i = 0; i < s; ++i) {
        ASSERT_EQ(p[i], static_cast<unsigned char>((i * 31 + s) & 0xFF));
    }
    fast_free(p);

    // Same size again: the block should be immediately reusable.
    unsigned char* q = static_cast<unsigned char*>(fast_malloc(s));
    ASSERT_NE(q, nullptr);
    std::memset(q, 0xEE, s);
    fast_free(q);
}
} // namespace

TEST(SizeClassTest, AllClassBoundaries) {
    // Every 16-byte boundary from 1..512 plus the high end.
    for (std::size_t s = 1; s <= 512; ++s)
        ExerciseSize(s);
}

TEST(SizeClassTest, HighClassBoundaries) {
    const std::size_t sizes[] = {511,  512,  513,  1023, 1024, 1025, 2047, 2048, 2049,
                                 4095, 4096, 4097, 8160, 8175, 8176, 8177, 8192};
    for (std::size_t s : sizes)
        ExerciseSize(s);
}

TEST(SizeClassTest, ThresholdIsExactly8176) {
    // MAX_SMALL_REQUEST = 8176 goes through the slab path; 8177 takes the
    // large path. Both must work and both must be 16-byte aligned.
    void* small = fast_malloc(8176);
    ASSERT_NE(small, nullptr);
    EXPECT_EQ(reinterpret_cast<std::uintptr_t>(small) % 16u, 0u);
    std::memset(small, 1, 8176);

    void* large = fast_malloc(8177);
    ASSERT_NE(large, nullptr);
    EXPECT_EQ(reinterpret_cast<std::uintptr_t>(large) % 16u, 0u);
    std::memset(large, 2, 8177);

    fast_free(small);
    fast_free(large);
}

TEST(SizeClassTest, ManyBlocksSameClass) {
    // Force multiple slab creations in one class: 5000 blocks of 64B.
    std::vector<void*> ptrs;
    ptrs.reserve(5000);
    for (int i = 0; i < 5000; ++i) {
        void* p = fast_malloc(64);
        ASSERT_NE(p, nullptr);
        *static_cast<uint64_t*>(p) = i;
        ptrs.push_back(p);
    }
    for (int i = 0; i < 5000; ++i) {
        EXPECT_EQ(*static_cast<uint64_t*>(ptrs[i]), static_cast<uint64_t>(i));
    }
    for (void* p : ptrs)
        fast_free(p);
}

TEST(SizeClassTest, MixedSizesInterleaved) {
    // Interleave sizes across classes to catch cross-class routing bugs.
    std::vector<void*> ptrs;
    std::vector<std::size_t> sizes;
    for (int i = 0; i < 2000; ++i) {
        std::size_t s = 1 + (static_cast<std::size_t>(i * 37) % 8176);
        void* p = fast_malloc(s);
        ASSERT_NE(p, nullptr);
        std::memset(p, 0x77, s);
        ptrs.push_back(p);
        sizes.push_back(s);
    }
    for (std::size_t i = 0; i < ptrs.size(); ++i) {
        const unsigned char* p = static_cast<const unsigned char*>(ptrs[i]);
        for (std::size_t j = 0; j < sizes[i]; j += 97) {
            ASSERT_EQ(p[j], 0x77);
        }
        fast_free(ptrs[i]);
    }
}

TEST(SizeClassTest, ReallocAcrossClasses) {
    // Grow and shrink across multiple class boundaries; data must survive.
    unsigned char* p = static_cast<unsigned char*>(fast_malloc(16));
    ASSERT_NE(p, nullptr);
    for (int i = 0; i < 16; ++i)
        p[i] = static_cast<unsigned char>(i);

    std::size_t cur = 16;
    for (std::size_t next : {17u, 100u, 600u, 4096u, 8176u, 300u, 40u, 17u}) {
        p = static_cast<unsigned char*>(fast_realloc(p, next));
        ASSERT_NE(p, nullptr) << "realloc to " << next;
        // Original 16 bytes must survive every step.
        for (int i = 0; i < 16; ++i) {
            ASSERT_EQ(p[i], static_cast<unsigned char>(i)) << "after realloc to " << next;
        }
        for (std::size_t i = cur; i < next && i < 8176u; ++i) {
            p[i] = 0x33; // newly exposed region writable
        }
        cur = next;
    }
    fast_free(p);
}

TEST(SizeClassTest, ReallocSmallToLargeAndBack) {
    unsigned char* p = static_cast<unsigned char*>(fast_malloc(100));
    ASSERT_NE(p, nullptr);
    for (int i = 0; i < 100; ++i)
        p[i] = static_cast<unsigned char>(0x40 + i);

    p = static_cast<unsigned char*>(fast_realloc(p, 100 * 1024)); // small -> large
    ASSERT_NE(p, nullptr);
    for (int i = 0; i < 100; ++i)
        EXPECT_EQ(p[i], static_cast<unsigned char>(0x40 + i));
    p[100 * 1024 - 1] = 0x55;

    p = static_cast<unsigned char*>(fast_realloc(p, 200)); // large -> small
    ASSERT_NE(p, nullptr);
    for (int i = 0; i < 100; ++i)
        EXPECT_EQ(p[i], static_cast<unsigned char>(0x40 + i));

    fast_free(p);
}

// ============================================================================
// Size-class arithmetic. The tables below are the ones the allocator is built
// on; changing a constant must be a deliberate change that updates them too.
// ============================================================================

TEST(SizeClassTest, ClassCountAndSizes) {
    // 16, 32, ..., 8192 = 512 classes.
    EXPECT_EQ(NUM_SIZE_CLASSES, std::size_t{512});
    EXPECT_EQ(MAX_SLAB_SIZE, std::size_t{8192});
    EXPECT_EQ(ClassIndexToSize(0), std::size_t{16});
    EXPECT_EQ(ClassIndexToSize(1), std::size_t{32});
    EXPECT_EQ(ClassIndexToSize(NUM_SIZE_CLASSES - 1), std::size_t{8192});
    for (std::size_t i = 0; i < NUM_SIZE_CLASSES; ++i) {
        ASSERT_EQ(ClassIndexToSize(i), (i + 1) * std::size_t{16}) << "class " << i;
    }
}

TEST(SizeClassTest, SizeToClassBoundaries) {
    // Every size maps to the class whose block covers it.
    EXPECT_EQ(SizeToClassIndex(0), std::size_t{0});
    EXPECT_EQ(SizeToClassIndex(1), std::size_t{0});
    EXPECT_EQ(SizeToClassIndex(16), std::size_t{0});
    EXPECT_EQ(SizeToClassIndex(17), std::size_t{1});
    EXPECT_EQ(SizeToClassIndex(32), std::size_t{1});
    EXPECT_EQ(SizeToClassIndex(33), std::size_t{2});

    // RequestToClass(size) = SizeToClassIndex(size + block header [+ the
    // red-zone reserve in a debug build]): the class whose block covers
    // request + header. The 8 reserve bytes of a debug build move the same
    // requests one class up.
#if FASTALLOC_DEBUG_ENABLED
    EXPECT_EQ(RequestToClass(0), std::size_t{1});  //  0 + 16 + 8 -> 32-byte block
    EXPECT_EQ(RequestToClass(1), std::size_t{1});  //  1 + 16 + 8 -> 32-byte block
    EXPECT_EQ(RequestToClass(16), std::size_t{2}); // 16 + 16 + 8 -> 48-byte block
    EXPECT_EQ(RequestToClass(15), std::size_t{2}); // 15 + 16 + 8 -> 48-byte block
#else
    EXPECT_EQ(RequestToClass(0), std::size_t{0});  //  0 + 16 -> 16-byte block
    EXPECT_EQ(RequestToClass(1), std::size_t{1});  //  1 + 16 -> 32-byte block
    EXPECT_EQ(RequestToClass(16), std::size_t{1}); // 16 + 16 -> 32-byte block
    EXPECT_EQ(RequestToClass(15), std::size_t{1}); // 15 + 16 -> 32-byte block
#endif

    // The maximum small request maps to the last class.
    EXPECT_EQ(RequestToClass(MaxSmallRequest()), NUM_SIZE_CLASSES - 1);
}

TEST(SizeClassTest, UsableSizeNeverBelowRequest) {
    // For every request the slab path accepts, the usable size of its class
    // covers it: a block is never handed out smaller than what was asked for.
    for (std::size_t size = 0; size <= MaxSmallRequest(); ++size) {
        const std::size_t cls = RequestToClass(size);
        ASSERT_LT(cls, NUM_SIZE_CLASSES) << "size=" << size;
        ASSERT_GE(UsableSize(cls), size) << "size=" << size << " usable=" << UsableSize(cls);
    }
}

TEST(SizeClassTest, MaxSmallRequestBoundary) {
    // Requests above the maximum small request take the large path. A debug
    // build reserves RED_ZONE_RESERVE (8) tail bytes for the rear red zone.
    const std::size_t expected = MAX_SLAB_SIZE - USER_OFFSET
#if FASTALLOC_DEBUG_ENABLED
                                 - std::size_t{8}
#endif
    ;
    EXPECT_EQ(MaxSmallRequest(), expected);

    // Behavioural half of the boundary: the last small request is served by
    // the slab path and the first large one by the span path.
    const FastAllocStats before = fast_alloc_stats();
    void* small = fast_malloc(MaxSmallRequest());
    ASSERT_NE(small, nullptr);
    std::memset(small, 0x5A, MaxSmallRequest());
    void* large = fast_malloc(MaxSmallRequest() + 1);
    ASSERT_NE(large, nullptr);
    std::memset(large, 0xA5, MaxSmallRequest() + 1);
    const FastAllocStats mid = fast_alloc_stats();
    EXPECT_EQ(mid.small_allocs - before.small_allocs, std::size_t{1});
    EXPECT_EQ(mid.large_allocs - before.large_allocs, std::size_t{1});

    fast_free(small);
    fast_free(large);
}

TEST(SizeClassTest, CacheLimitsAreDescendingBySize) {
    // Small classes cache more blocks; large classes fewer.
    EXPECT_EQ(CACHE_LIMITS[0], 16384u);
    EXPECT_EQ(CACHE_LIMITS[SizeToClassIndex(32)], 16384u);
    EXPECT_EQ(CACHE_LIMITS[SizeToClassIndex(256)], 8192u);
    EXPECT_EQ(CACHE_LIMITS[SizeToClassIndex(1024)], 4096u);
    EXPECT_EQ(CACHE_LIMITS[SizeToClassIndex(4096)], 1024u);
    EXPECT_EQ(CACHE_LIMITS[SizeToClassIndex(8192)], 512u);
    for (std::size_t i = 1; i < NUM_SIZE_CLASSES; ++i) {
        ASSERT_LE(CACHE_LIMITS[i], CACHE_LIMITS[i - 1]) << "limit rose at class " << i;
    }
}

TEST(SizeClassTest, LargeClassesAreLog2Spans) {
    // Classes 0..63: sizes up to one page sit in class 0, then the class
    // grows with the binary logarithm of the span.
    EXPECT_EQ(NUM_LARGE_CLASSES, std::size_t{64});
    EXPECT_EQ(LARGE_CLASS_BASE, std::size_t{12});
    EXPECT_EQ(LargeSizeToClass(4096), std::size_t{0});
    EXPECT_EQ(LargeSizeToClass(4097), std::size_t{1});
    EXPECT_EQ(LargeSizeToClass(8192), std::size_t{1});
    EXPECT_EQ(LargeSizeToClass(8193), std::size_t{2});
    EXPECT_EQ(LargeSizeToClass(std::size_t{1} << 20), std::size_t{8}); // 1 MiB
    // The logarithmic growth continues to the largest representable size:
    // 2^45 has its highest set bit at 44 -> 44 - 12 + 1 = 33.
    EXPECT_EQ(LargeSizeToClass(std::size_t{1} << 45), std::size_t{33});
    EXPECT_EQ(LargeSizeToClass(std::size_t{1} << 63), std::size_t{51});
}

TEST(SizeClassTest, MaxAlignmentConstant) {
    // Largest alignment fast_aligned_alloc provides.
    EXPECT_EQ(MAX_ALIGNMENT, std::size_t{4096});
}
