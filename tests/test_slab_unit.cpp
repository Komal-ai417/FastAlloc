// ============================================================================
// Unit tests for Slab (src/slab.h / src/slab.cpp).
//
// Slab::Create is a public static entry point that validates its own
// geometry, and the slab's service invariants (carve every block exactly
// once, refuse when exhausted, return blocks to the free list, tell foreign
// headers apart) were previously exercised only through the allocator's
// internal callers. These tests drive them directly over a private buffer,
// so no global allocator state is touched.
// ============================================================================
#include <gtest/gtest.h>

#include "fast_alloc.h"
#include "fast_alloc_config.h"
#include "slab.h"

#include <cstring>
#include <set>
#include <vector>

using namespace FastAlloc;

namespace {
// Private, page-aligned storage for the slabs under test. A static inside
// the function keeps each test's memory zeroed and 4096-aligned without
// touching the allocator.
struct AlignedStorage {
    alignas(4096) unsigned char bytes[64 * 1024];
};
AlignedStorage& Scratch() {
    static AlignedStorage storage;
    return storage;
}
} // namespace

// ---------------------------------------------------------------------------
// Slab::Create geometry guards
// ---------------------------------------------------------------------------
TEST(SlabCreateTest, RejectsNullMemory) {
    EXPECT_EQ(Slab::Create(nullptr, 64 * 1024, 64, 0), nullptr);
}

TEST(SlabCreateTest, RejectsZeroBlockSize) {
    // A zero block size would divide by zero when counting total_blocks.
    EXPECT_EQ(Slab::Create(Scratch().bytes, sizeof(Scratch().bytes), 0, 0), nullptr);
}

TEST(SlabCreateTest, RejectsBlockSizeBelowTheNodeSize) {
    // A block must at least fit a FreeBlock node; anything smaller would
    // have the eager debug wiring write the node past each block's own
    // storage.
    EXPECT_EQ(Slab::Create(Scratch().bytes, sizeof(Scratch().bytes), sizeof(FreeBlock) - 1, 0),
              nullptr);
    EXPECT_EQ(Slab::Create(Scratch().bytes, sizeof(Scratch().bytes), 16, 0), nullptr);
}

TEST(SlabCreateTest, RejectsMemoryTooSmallForHeaderAndOneBlock) {
    EXPECT_EQ(Slab::Create(Scratch().bytes, sizeof(Slab), 32, 0), nullptr);
    EXPECT_EQ(Slab::Create(Scratch().bytes, sizeof(Slab) + 1, 32, 0), nullptr);
}

TEST(SlabCreateTest, RejectsWrappingGeometryBySubtraction) {
    // The remaining-capacity check is by subtraction on purpose: comparing
    // against (sizeof(Slab) + block_size) would wrap for a block_size near
    // SIZE_MAX and admit a bogus geometry into the division below.
    EXPECT_EQ(Slab::Create(Scratch().bytes, 4096, SIZE_MAX, 0), nullptr);
    EXPECT_EQ(Slab::Create(Scratch().bytes, 4096, 0xFFFFFFFFFFFFFFF0ull, 0), nullptr);
}

TEST(SlabCreateTest, RejectsMemoryWithoutRoomPastTheAlignedHeader) {
    // 127 bytes: enough for the raw header (sizeof(Slab) <= 88) and for one
    // 32-byte block by subtraction, but the block area begins at the
    // 16-aligned offset (sizeof(Slab)+15)&~15, and 127 < 96 + 32.
    EXPECT_EQ(Slab::Create(Scratch().bytes, 127, 32, 0), nullptr);
    // 128 bytes is exactly enough for one block.
    Slab* one = Slab::Create(Scratch().bytes, 128, 32, 0);
    ASSERT_NE(one, nullptr);
    EXPECT_EQ(one->total_blocks, 1u);
    EXPECT_NE(one->Allocate(), nullptr);
    EXPECT_EQ(one->Allocate(), nullptr); // the slab is full now
}

// ---------------------------------------------------------------------------
// Slab service over a full-sized buffer
// ---------------------------------------------------------------------------
TEST(SlabServiceTest, CarvesEveryBlockOnceThenRefuses) {
    std::memset(Scratch().bytes, 0, sizeof(Scratch().bytes));
    constexpr std::size_t kBlockSize = 64;
    Slab* slab = Slab::Create(Scratch().bytes, sizeof(Scratch().bytes), kBlockSize, 0);
    ASSERT_NE(slab, nullptr);

    // Header fields as documented.
    EXPECT_EQ(slab->magic, debug::SLAB_MAGIC);
    EXPECT_EQ(slab->block_size, kBlockSize);
    EXPECT_EQ(slab->class_idx, static_cast<uint32_t>(SizeToClassIndex(kBlockSize)));
    EXPECT_EQ(slab->arena_index, 0u);
    const std::size_t offset = (sizeof(Slab) + ALIGNMENT - 1) & ~(ALIGNMENT - 1);
    EXPECT_EQ(slab->first_block_offset, offset);
    const std::size_t want_blocks = (sizeof(Scratch().bytes) - offset) / kBlockSize;
    EXPECT_EQ(slab->total_blocks, want_blocks);
    EXPECT_EQ(slab->free_blocks, want_blocks);
    EXPECT_TRUE(slab->IsEmpty());
    EXPECT_FALSE(slab->IsFull());

    // Every carved block is distinct, inside the block area, on a block
    // boundary, and owned by this slab.
    std::vector<void*> blocks;
    blocks.reserve(want_blocks);
    std::set<void*> distinct;
    const std::uintptr_t first = reinterpret_cast<std::uintptr_t>(slab) + offset;
    for (std::size_t i = 0; i < want_blocks; ++i) {
        void* b = slab->Allocate();
        ASSERT_NE(b, nullptr) << "block " << i;
        const std::uintptr_t at = reinterpret_cast<std::uintptr_t>(b);
        EXPECT_GE(at, first) << "block " << i;
        EXPECT_LT(at, first + want_blocks * kBlockSize) << "block " << i;
        EXPECT_EQ((at - first) % kBlockSize, 0u) << "block " << i;
        EXPECT_EQ(slab->OwnershipProblem(static_cast<FreeBlock*>(b)), nullptr) << "block " << i;
        blocks.push_back(b);
        distinct.insert(b);
    }
    EXPECT_EQ(distinct.size(), want_blocks);
    EXPECT_TRUE(slab->IsFull());
    // Exhausted: no block materializes past the last one.
    EXPECT_EQ(slab->Allocate(), nullptr);

    // Everything returns; the slab is empty again and serves again.
    for (void* b : blocks)
        slab->Deallocate(b);
    EXPECT_TRUE(slab->IsEmpty());
    EXPECT_EQ(slab->free_blocks, want_blocks);
    void* again = slab->Allocate();
    EXPECT_NE(again, nullptr);
    // The returned head passes the free-list head check of the slab.
    EXPECT_EQ(slab->FreeListHeadProblem(slab->free_list), nullptr);
    slab->Deallocate(again);
}

TEST(SlabServiceTest, FreedHeadPassesTheFreeListHeadCheck) {
    std::memset(Scratch().bytes, 0, sizeof(Scratch().bytes));
    Slab* slab = Slab::Create(Scratch().bytes, sizeof(Scratch().bytes), 64, 0);
    ASSERT_NE(slab, nullptr);
    void* b = slab->Allocate();
    ASSERT_NE(b, nullptr);
    slab->Deallocate(b);
    // The head of the free list is now b and passes validation.
    EXPECT_EQ(slab->free_list, static_cast<FreeBlock*>(b));
    EXPECT_EQ(slab->FreeListHeadProblem(slab->free_list), nullptr);
    // An address outside the block area is named as such, without any
    // dereference of it (the area check runs first).
    const void* below_area = reinterpret_cast<const unsigned char*>(slab) + 1;
    // EXPECT_STREQ, not EXPECT_EQ: the reason comes from src/slab.h, the
    // literal lives here, and identical text is not guaranteed to be pooled
    // into one object across translation units (MSVC keeps separate copies;
    // the assertion is about the text, never the address).
    EXPECT_STREQ(slab->FreeListHeadProblem(below_area),
                 "the address lies outside the block area of the slab");
}

TEST(SlabServiceTest, DoubleReturnOfTheHeadIsIgnoredInRelease) {
#if FASTALLOC_DEBUG_ENABLED
    GTEST_SKIP() << "debug build: a double return of the free-list head is a fatal violation";
#else
    std::memset(Scratch().bytes, 0, sizeof(Scratch().bytes));
    Slab* slab = Slab::Create(Scratch().bytes, sizeof(Scratch().bytes), 64, 0);
    ASSERT_NE(slab, nullptr);
    // Fill the whole slab and return everything.
    std::vector<void*> blocks;
    for (std::size_t i = 0; i < slab->total_blocks; ++i) {
        void* p = slab->Allocate();
        ASSERT_NE(p, nullptr);
        blocks.push_back(p);
    }
    for (void* p : blocks)
        slab->Deallocate(p);
    const std::size_t frees_before = slab->free_blocks;
    // A second return of the current head (the last one returned) is
    // ignored: no second entry, no counter drift, no list cycle.
    slab->Deallocate(blocks.back());
    EXPECT_EQ(slab->free_blocks, frees_before);
    // Popping the entire list yields exactly frees_before distinct
    // blocks, then nothing: the double return fabricated no block.
    std::set<void*> seen;
    for (std::size_t i = 0; i < frees_before; ++i) {
        void* p = slab->Allocate();
        ASSERT_NE(p, nullptr) << "pop " << i;
        seen.insert(p);
    }
    EXPECT_EQ(seen.size(), frees_before);
    EXPECT_EQ(slab->Allocate(), nullptr); // the slab is exhausted again
#endif
}

TEST(SlabServiceTest, SmallestLegalBlockSizeStillServicesBlocks) {
    // block_size == sizeof(FreeBlock) is the smallest geometry Create
    // accepts (the guard is a strict '<'). The public path never produces
    // it (size classes are 16-multiples), but Create is a public entry
    // point and must service it correctly.
    std::memset(Scratch().bytes, 0, sizeof(Scratch().bytes));
    Slab* slab = Slab::Create(Scratch().bytes, sizeof(Scratch().bytes), sizeof(FreeBlock), 0);
    ASSERT_NE(slab, nullptr);
    void* b1 = slab->Allocate();
    EXPECT_NE(b1, nullptr);
    void* b2 = slab->Allocate();
    EXPECT_NE(b2, nullptr);
    EXPECT_NE(b1, b2);
    slab->Deallocate(b1);
    slab->Deallocate(b2);
    EXPECT_TRUE(slab->IsEmpty());
}

// ---------------------------------------------------------------------------
// Block/slab ownership validation (free functions of slab.h)
// ---------------------------------------------------------------------------
TEST(BlockSlabProblemTest, RealBlockPassesAndForgedHeadersFail) {
    unsigned char* a = static_cast<unsigned char*>(fast_malloc(64));
    unsigned char* b = static_cast<unsigned char*>(fast_malloc(64));
    ASSERT_NE(a, nullptr);
    ASSERT_NE(b, nullptr);
    std::memset(b, 0x11, 64);

    FreeBlock* a_block = reinterpret_cast<FreeBlock*>(a - USER_OFFSET);
    EXPECT_EQ(BlockSlabProblem(a_block, 16), nullptr);
    EXPECT_FALSE(NamesNoSlab(a_block));

    // Forge the slab slot to a 16-aligned, in-range address that is not a
    // slab header: another block's user area, filled with 0x11.
    Slab* saved = a_block->slab;
    a_block->slab = reinterpret_cast<Slab*>(b);
    EXPECT_STREQ(BlockSlabProblem(a_block, 16), "the address is not the header of a slab");
    EXPECT_TRUE(NamesNoSlab(a_block));

    // Restore before returning the block, so the free path validates it.
    a_block->slab = saved;
    EXPECT_EQ(BlockSlabProblem(a_block, 16), nullptr);
    EXPECT_FALSE(NamesNoSlab(a_block));
    fast_free(a);
    fast_free(b);
}
