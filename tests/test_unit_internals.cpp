// ============================================================================
// Unit tests for the allocator's internal arithmetic and predicate helpers
// (src/fast_alloc_config.h): size-class math, usable-size contracts, the
// large-span class mapping, TLS retention caps, bit helpers, the live/free
// state stamps and the heap-address-range plausibility gates.
//
// The public-API suites exercise these functions indirectly on every
// allocation; these tests pin their contracts directly and exhaustively,
// including the boundary values that random workloads rarely hit.
// ============================================================================
#include <gtest/gtest.h>

#include "fast_alloc.h"
#include "fast_alloc_config.h"
#include "slab.h" // BlockLiveStamp / BlockFreeStamp / StateStampKey (release)

#include <cstdio>
#include <cstdlib>
#include <limits>
#include <set>
#include <vector>

#if !defined(_WIN32)
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

using namespace FastAlloc;

// ---------------------------------------------------------------------------
// Size-class arithmetic
// ---------------------------------------------------------------------------
TEST(SizeMathTest, SizeToClassIndexBoundaries) {
    EXPECT_EQ(SizeToClassIndex(0), 0u);
    EXPECT_EQ(SizeToClassIndex(1), 0u);
    EXPECT_EQ(SizeToClassIndex(16), 0u);
    EXPECT_EQ(SizeToClassIndex(17), 1u);
    EXPECT_EQ(SizeToClassIndex(32), 1u);
    EXPECT_EQ(SizeToClassIndex(33), 2u);
    EXPECT_EQ(SizeToClassIndex(8176), 510u);
    EXPECT_EQ(SizeToClassIndex(8177), 511u);
    EXPECT_EQ(SizeToClassIndex(8192), 511u);
    // Every 16-byte-aligned request inside the slab range maps into the
    // class table (sweep both edges of every 16-byte band).
    for (std::size_t s = 0; s <= MAX_SLAB_SIZE; s += 8) {
        ASSERT_LT(SizeToClassIndex(s), NUM_SIZE_CLASSES) << "size " << s;
    }
}

TEST(SizeMathTest, ClassIndexToSizeFormsTheExactUpperBound) {
    EXPECT_EQ(ClassIndexToSize(0), 16u);
    EXPECT_EQ(ClassIndexToSize(1), 32u);
    EXPECT_EQ(ClassIndexToSize(NUM_SIZE_CLASSES - 1), MAX_SLAB_SIZE);
    for (std::size_t c = 0; c < NUM_SIZE_CLASSES; ++c) {
        // Blocks are whole 16-byte units.
        ASSERT_EQ(ClassIndexToSize(c) % ALIGNMENT, 0u);
        // The class size is the first 16-multiple strictly above every
        // request the class serves, and one byte past it leaves the class.
        ASSERT_EQ(SizeToClassIndex(ClassIndexToSize(c)), c);
        ASSERT_EQ(SizeToClassIndex(ClassIndexToSize(c) - 1), c);
        if (c + 1 < NUM_SIZE_CLASSES) {
            ASSERT_EQ(SizeToClassIndex(ClassIndexToSize(c) + 1), c + 1);
        }
    }
}

TEST(SizeMathTest, RequestToClassServesEveryRequestInsideItsOwnBlock) {
    // The core sizing invariant: for every servable request, the block of
    // the chosen class holds the request plus the block header plus (in
    // debug) the red-zone reserve. Exhaustive over the whole small range.
    for (std::size_t r = 1; r <= MaxSmallRequest(); ++r) {
        const std::size_t c = RequestToClass(r);
        ASSERT_LT(c, NUM_SIZE_CLASSES) << "request " << r;
        ASSERT_GE(UsableSize(c), r) << "request " << r;
        // Monotone: a bigger request never maps to a smaller class.
        if (r > 1) {
            ASSERT_GE(RequestToClass(r), RequestToClass(r - 1)) << "request " << r;
        }
    }
    // The smallest request never lands on class 0: a class-0 block has no
    // room for anything past the header (nor, in debug, the red zone), so
    // RequestToClass bumps it to class 1.
    EXPECT_GE(RequestToClass(1), 1u);
}

TEST(SizeMathTest, MaxSmallRequestIsTheLargestServedRequest) {
#if FASTALLOC_DEBUG_ENABLED
    EXPECT_EQ(MaxSmallRequest(), MAX_SLAB_SIZE - USER_OFFSET - RED_ZONE_RESERVE);
#else
    EXPECT_EQ(MaxSmallRequest(), MAX_SLAB_SIZE - USER_OFFSET);
#endif
    // The threshold itself is still served by the slab path...
    EXPECT_LT(RequestToClass(MaxSmallRequest()), NUM_SIZE_CLASSES);
    // ...and one byte past it can no longer be represented.
    EXPECT_GE(RequestToClass(MaxSmallRequest() + 1), NUM_SIZE_CLASSES);
}

TEST(SizeMathTest, UsableSizeAccountsForHeaderAndRedZone) {
    // Class 0 is unreachable through RequestToClass (see above), so the
    // formula check starts at the smallest produced class.
    for (std::size_t c = 1; c < NUM_SIZE_CLASSES; ++c) {
#if FASTALLOC_DEBUG_ENABLED
        EXPECT_EQ(UsableSize(c), ClassIndexToSize(c) - USER_OFFSET - RED_ZONE_RESERVE) << "class "
                                                                                       << c;
#else
        EXPECT_EQ(UsableSize(c), ClassIndexToSize(c) - USER_OFFSET) << "class " << c;
#endif
        // Neighbouring classes differ by exactly one alignment unit of
        // usable size, in every build flavour.
        EXPECT_EQ(UsableSize(c) - UsableSize(c - 1), ALIGNMENT) << "class " << c;
    }
}

// ---------------------------------------------------------------------------
// Large-span class mapping
// ---------------------------------------------------------------------------
TEST(LargeClassMathTest, LargeSizeToClassBoundaries) {
    EXPECT_EQ(LargeSizeToClass(0), 0u); // degenerate input, clamped early
    EXPECT_EQ(LargeSizeToClass(4096), 0u);
    EXPECT_EQ(LargeSizeToClass(4097), 1u);
    EXPECT_EQ(LargeSizeToClass(8192), 1u);
    EXPECT_EQ(LargeSizeToClass(8193), 2u);
    EXPECT_EQ(LargeSizeToClass(1ull << 22), 10u);
    EXPECT_EQ(LargeSizeToClass((1ull << 22) + 1), 11u);
    EXPECT_EQ(LargeSizeToClass((1ull << 22) - 1), 10u);
    // Saturation: even SIZE_MAX stays inside the table.
    EXPECT_LT(LargeSizeToClass(std::numeric_limits<std::size_t>::max()), NUM_LARGE_CLASSES);
    EXPECT_LT(LargeSizeToClass(std::numeric_limits<std::size_t>::max() - 1), NUM_LARGE_CLASSES);
}

TEST(LargeClassMathTest, LargeSizeToClassIsMonotone) {
    std::size_t prev = 0;
    for (std::size_t s = 1; s <= (1ull << 24); s = s * 2 + 1) {
        const std::size_t c = LargeSizeToClass(s);
        ASSERT_LT(c, NUM_LARGE_CLASSES) << "size " << s;
        ASSERT_GE(c, prev) << "size " << s;
        prev = c;
    }
    // Constant inside one power-of-two band, a step at each boundary.
    EXPECT_EQ(LargeSizeToClass(12288), LargeSizeToClass(16384));
    EXPECT_NE(LargeSizeToClass(16384), LargeSizeToClass(16385));
}

// ---------------------------------------------------------------------------
// TLS retention caps
// ---------------------------------------------------------------------------
TEST(CacheLimitsTest, RetentionCapsMatchTheSizeBands) {
    for (std::size_t i = 0; i < NUM_SIZE_CLASSES; ++i) {
        const std::size_t block = ClassIndexToSize(i);
        std::size_t want = 512; // block <= 8192 always holds
        if (block <= 64)
            want = 16384;
        else if (block <= 256)
            want = 8192;
        else if (block <= 1024)
            want = 4096;
        else if (block <= 4096)
            want = 1024;
        EXPECT_EQ(CACHE_LIMITS[i], want) << "class " << i << " block " << block;
    }
}

TEST(CacheLimitsTest, CapsArePositiveAndNonIncreasing) {
    for (std::size_t i = 1; i < NUM_SIZE_CLASSES; ++i) {
        EXPECT_GT(CACHE_LIMITS[i - 1], 0u);
        EXPECT_GE(CACHE_LIMITS[i - 1], CACHE_LIMITS[i]) << "class " << i;
    }
}

// ---------------------------------------------------------------------------
// Bit helpers
// ---------------------------------------------------------------------------
TEST(BitMathTest, FastCtzllCountsTrailingZeros) {
    EXPECT_EQ(fast_ctzll(1ull), 0u);
    EXPECT_EQ(fast_ctzll(2ull), 1u);
    EXPECT_EQ(fast_ctzll(3ull), 0u);
    EXPECT_EQ(fast_ctzll(12ull), 2u);
    EXPECT_EQ(fast_ctzll(0xF000Full), 0u);
    EXPECT_EQ(fast_ctzll(0x100000000ull), 32u);
    EXPECT_EQ(fast_ctzll(1ull << 63), 63u);
    EXPECT_EQ(fast_ctzll((1ull << 63) + (1ull << 32)), 32u);
    EXPECT_EQ(fast_ctzll((1ull << 63) + 1), 0u);
    // A sweep over the low bits.
    for (unsigned b = 0; b < 64; ++b) {
        ASSERT_EQ(fast_ctzll(1ull << b), b);
    }
}

// ---------------------------------------------------------------------------
// Live/free state stamps (release builds only)
// ---------------------------------------------------------------------------
#if !FASTALLOC_DEBUG_ENABLED
TEST(StateStampTest, LiveAndFreeStampsDifferAndAreStable) {
    EXPECT_NE(BlockLiveStamp(), BlockFreeStamp());
    // Stable across calls (a per-thread cached key would still be equal).
    EXPECT_EQ(BlockLiveStamp(), BlockLiveStamp());
    EXPECT_EQ(BlockFreeStamp(), BlockFreeStamp());
    EXPECT_NE(StateStampKey(), 0u);
    // Both stamps derive from the same key, so they differ in exactly the
    // mixing constants - never in the key's own bits.
    EXPECT_EQ(BlockLiveStamp() ^ StateStampKey(), 0xF7EEF7EEu);
    EXPECT_EQ(BlockFreeStamp() ^ StateStampKey(), 0x5BEE5BEEu);
}
#endif

// ---------------------------------------------------------------------------
// Heap address range predicates
// ---------------------------------------------------------------------------
TEST(HeapRangeTest, LiveBlocksLieInsideTheRecordedRange) {
    void* p = fast_malloc(64);
    ASSERT_NE(p, nullptr);
    const std::uintptr_t v = reinterpret_cast<std::uintptr_t>(p);
    EXPECT_GE(v, HeapAddressFloor());
    EXPECT_LT(v, HeapAddressCeiling());
    EXPECT_TRUE(IsPlausibleUserPtr(p));
    EXPECT_TRUE(IsPlausibleHeapPtr(p));
    fast_free(p);
    // A freed block's address stays plausible: the range only grows.
    EXPECT_TRUE(IsPlausibleUserPtr(p));
}

TEST(HeapRangeTest, PredicatesRejectForeignAndEdgeAddresses) {
    // Make sure the recorded range is non-empty.
    void* p = fast_malloc(64);
    ASSERT_NE(p, nullptr);
    fast_free(p);
    ASSERT_LT(HeapAddressFloor(), HeapAddressCeiling());

    EXPECT_FALSE(IsPlausibleHeapPtr(nullptr));
    EXPECT_FALSE(IsPlausibleUserPtr(nullptr));
    EXPECT_FALSE(IsPlausibleHeapPtr(reinterpret_cast<void*>(0x5)));
    EXPECT_FALSE(IsPlausibleUserPtr(reinterpret_cast<void*>(0x5)));

    const std::uintptr_t floor = HeapAddressFloor();
    const std::uintptr_t ceiling = HeapAddressCeiling();

    // The floor is the base of a mapping: a header lives there, never user
    // data (mappings always begin with a header).
    EXPECT_TRUE(IsPlausibleHeapPtr(reinterpret_cast<void*>(floor)));
    EXPECT_FALSE(IsPlausibleUserPtr(reinterpret_cast<void*>(floor)));
    // The ceiling is the first byte past the last mapping.
    EXPECT_FALSE(IsPlausibleHeapPtr(reinterpret_cast<void*>(ceiling)));
    EXPECT_FALSE(IsPlausibleUserPtr(reinterpret_cast<void*>(ceiling)));
    // The last 16 bytes of the range are a plausible block address...
    EXPECT_TRUE(IsPlausibleHeapPtr(reinterpret_cast<void*>(ceiling - 16)));
    // ...but a misaligned interior address is not.
    EXPECT_FALSE(IsPlausibleHeapPtr(reinterpret_cast<void*>(floor | 1)));
}

#if !defined(_WIN32)
TEST(HeapRangeTest, NoteHeapMappingWidensTheRangeInANewProcess) {
    // A synthetic low mapping widens the range in a forked child only; the
    // parent's recorded range (shared with every other test of this binary)
    // is left untouched. _Exit in the child skips atexit handlers and
    // stdio flushing of the duplicated buffers.
    const std::uintptr_t parent_ceiling = HeapAddressCeiling();
    const pid_t pid = fork();
    ASSERT_GE(pid, 0);
    if (pid == 0) {
        NoteHeapMapping(reinterpret_cast<const void*>(0x200000), 0x1000);
        const bool ok = HeapAddressFloor() <= 0x200000 && // floor widened down
                        IsPlausibleHeapPtr(reinterpret_cast<void*>(0x200000)) &&
                        IsPlausibleUserPtr(reinterpret_cast<void*>(0x200100)) &&
                        IsPlausibleHeapPtr(reinterpret_cast<void*>(0x200FF0)) &&
                        HeapAddressCeiling() == parent_ceiling; // ceiling unmoved
        std::_Exit(ok ? 0 : 1);
    }
    int status = 0;
    EXPECT_EQ(waitpid(pid, &status, 0), pid);
    EXPECT_TRUE(WIFEXITED(status));
    EXPECT_EQ(WEXITSTATUS(status), 0);
    // The parent's range is unchanged by the child's note.
    EXPECT_EQ(HeapAddressCeiling(), parent_ceiling);
}
#endif // !defined(_WIN32)
