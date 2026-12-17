// ============================================================================
// Aligned-stash hardening tests.
//
// The stash in front of an over-aligned block ([alignment][raw][MAGIC][size]
// at ptr-32..ptr) is user-writable memory, so fast_free / fast_realloc
// revalidate every field before trusting it. These tests pin the exact
// contract of that validation:
//
//   * the stashed size bound must be measured from the ALIGNED pointer
//     (old_size + (ptr - raw) <= usable), not from the raw base
//     (old_size + 32 <= usable): a forged size that fits the raw-relative
//     bound but exceeds the aligned-relative bound must be rejected with
//     EINVAL and no byte of the grow-copy may run. The two bounds differ
//     by up to alignment-1 bytes, and a size accepted by the looser one
//     aims the memcpy read past the raw block's region - into the next
//     block, or past the slab mapping for the last block (a crash, not
//     just an info leak).
//   * forged alignment / raw fields are rejected without any free of the
//     forged value (the round-trip check).
//   * legitimate aligned realloc keeps working in every direction
//     (shrink in place, grow with copy, alignment preserved).
//
// The tests read the raw block's header (class index / span size) the way
// tests/test_slab_helpers.h documents: the library's internal headers are
// on the tests' include path by design.
// ============================================================================
#include "fast_alloc.h"
#include "fast_alloc_config.h"
#include "slab.h"
#include "test_slab_helpers.h"

#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstring>

#include <gtest/gtest.h>

namespace {

using FastAlloc::fast_aligned_alloc;
using FastAlloc::fast_free;
using FastAlloc::fast_malloc;
using FastAlloc::fast_realloc;

// The stash layout constants, mirrored from fast_alloc.cpp.
constexpr std::uintptr_t kStashAlignMagic = 0xA1A2A3A4A5A6A701ull;

void* StashRaw(void* aligned) {
    return *reinterpret_cast<void**>(static_cast<char*>(aligned) - 24);
}
std::size_t StashAlignment(void* aligned) {
    return *reinterpret_cast<std::size_t*>(static_cast<char*>(aligned) - 32);
}

void WriteStashSize(void* aligned, std::size_t forged) {
    *reinterpret_cast<std::size_t*>(static_cast<char*>(aligned) - 8) = forged;
}

// Usable bytes of the raw block that backs an aligned pointer.
std::size_t RawUsable(void* aligned, bool& is_large) {
    void* raw = StashRaw(aligned);
    void* slab_field = *reinterpret_cast<void**>(static_cast<char*>(raw) - 16);
    is_large = reinterpret_cast<std::uintptr_t>(slab_field) == FastAlloc::kLargeLiveMagic;
    if (is_large) {
        // LargeAllocHeader: {slab, alloc_size} at raw-16.
        std::size_t alloc_size = *reinterpret_cast<std::size_t*>(static_cast<char*>(raw) - 8);
        return alloc_size - sizeof(FastAlloc::LargeAllocHeader);
    }
    const FastAlloc::FreeBlock* block = fastalloc_test::BlockOf(raw);
    return FastAlloc::UsableSize(block->class_index);
}

} // namespace

// ---------------------------------------------------------------------------
// A forged stashed size that the raw-relative bound (old_size + 32 <= usable)
// accepts, but the aligned-relative bound (old_size + (ptr - raw) <= usable)
// rejects. Letting it through would run the grow-copy memcpy with that size
// and read up to alignment-1 bytes past the raw block's region.
// ---------------------------------------------------------------------------
TEST(AlignedStashHardening, ForgedSizeOverreadRejectedSmallRaw) {
    constexpr std::size_t alignments[] = {64, 256, 4096};
    for (std::size_t alignment : alignments) {
        // offset > 32 is what makes the two bounds differ; the raw base
        // moves between allocations, so retry until the slack appears.
        for (int attempt = 0; attempt < 64; ++attempt) {
            void* p = fast_aligned_alloc(alignment, 128);
            ASSERT_NE(p, nullptr);
            void* raw = StashRaw(p);
            const std::size_t offset =
                static_cast<std::size_t>(static_cast<char*>(p) - static_cast<char*>(raw));
            if (offset <= 32) {
                fast_free(p);
                continue;
            }
            bool is_large = false;
            const std::size_t usable = RawUsable(p, is_large);
            ASSERT_FALSE(is_large); // 128 + alignment + 32 stays small here
            // The largest forged size the raw-relative bound admits...
            const std::size_t forged = usable - 32;
            // ...and it must exceed the aligned-relative bound, or the leg
            // proves nothing.
            ASSERT_GT(forged + offset, usable);
            WriteStashSize(p, forged);
            errno = 0;
            void* grown = fast_realloc(p, forged * 2);
            EXPECT_EQ(grown, nullptr);
            EXPECT_EQ(errno, EINVAL);
            // The block is leaked by design (dropped, not freed): release it
            // through the honest path by restoring the true stash size.
            WriteStashSize(p, 128);
            errno = 0;
            void* ok = fast_realloc(p, 128);
            EXPECT_EQ(ok, p); // in-place reuse of the same aligned block
            fast_free(ok);
            break;
        }
    }
}

// Same contract when the raw block is a LARGE span (the raw-relative and
// aligned-relative bounds differ there too).
TEST(AlignedStashHardening, ForgedSizeOverreadRejectedLargeRaw) {
    const std::size_t alignment = 4096;
    // raw_size = size + alignment + 32 > MAX_SLAB_SIZE -> large raw block.
    const std::size_t size = 64 * 1024;
    void* p = fast_aligned_alloc(alignment, size);
    ASSERT_NE(p, nullptr);
    void* raw = StashRaw(p);
    const std::size_t offset =
        static_cast<std::size_t>(static_cast<char*>(p) - static_cast<char*>(raw));
    bool is_large = false;
    const std::size_t usable = RawUsable(p, is_large);
    ASSERT_TRUE(is_large);
    const std::size_t forged = usable - 32; // raw-relative bound's ceiling
    if (forged + offset > usable) {
        WriteStashSize(p, forged);
        errno = 0;
        void* grown = fast_realloc(p, forged * 2);
        EXPECT_EQ(grown, nullptr);
        EXPECT_EQ(errno, EINVAL);
        // Restore the honest stash and release the block.
        WriteStashSize(p, size);
        errno = 0;
        void* ok = fast_realloc(p, size);
        EXPECT_EQ(ok, p);
        fast_free(ok);
    } else {
        // Offset happened to be exactly 32: the bounds coincide on this
        // placement, so just verify the block still reallocates cleanly.
        WriteStashSize(p, size);
        void* ok = fast_realloc(p, size);
        EXPECT_EQ(ok, p);
        fast_free(ok);
    }
}

// Every forged size beyond the true capacity must be rejected - not only the
// raw-relative bound's ceiling.
TEST(AlignedStashHardening, ForgedSizesBeyondCapacityAllRejected) {
    const std::size_t alignment = 256;
    void* p = fast_aligned_alloc(alignment, 64);
    ASSERT_NE(p, nullptr);
    bool is_large = false;
    const std::size_t usable = RawUsable(p, is_large);
    const std::size_t offset =
        static_cast<std::size_t>(static_cast<char*>(p) - static_cast<char*>(StashRaw(p)));
    for (std::size_t forged = usable - offset + 1; forged <= usable; ++forged) {
        WriteStashSize(p, forged);
        errno = 0;
        void* grown = fast_realloc(p, usable * 2);
        EXPECT_EQ(grown, nullptr) << "forged size " << forged << " accepted";
        EXPECT_EQ(errno, EINVAL);
    }
    WriteStashSize(p, 64);
    fast_free(p);
}

// ---------------------------------------------------------------------------
// The other two stash fields: forged alignment and forged raw.
// ---------------------------------------------------------------------------

TEST(AlignedStashHardening, ForgedAlignmentRejected) {
    void* p = fast_aligned_alloc(512, 100);
    ASSERT_NE(p, nullptr);
    // 640 is not a power of two.
    *reinterpret_cast<std::size_t*>(static_cast<char*>(p) - 32) = 640;
    errno = 0;
    EXPECT_EQ(fast_realloc(p, 200), nullptr);
    EXPECT_EQ(errno, EINVAL);
    // fast_free must drop the block, not dereference the forged stash:
    // it returns normally (reported once, leaked by contract).
    fast_free(p);
}

TEST(AlignedStashHardening, ForgedRawRejectedByRoundTrip) {
    void* p = fast_aligned_alloc(512, 100);
    ASSERT_NE(p, nullptr);
    // A plausible heap pointer that is NOT this block's raw base: round-up
    // against the alignment cannot reproduce p, so the stash is inconsistent.
    void* decoy = fast_malloc(64);
    ASSERT_NE(decoy, nullptr);
    *reinterpret_cast<void**>(static_cast<char*>(p) - 24) = decoy;
    errno = 0;
    EXPECT_EQ(fast_realloc(p, 200), nullptr);
    EXPECT_EQ(errno, EINVAL);
    fast_free(p); // dropped (leaked) by design; must not free the decoy twice
    fast_free(decoy);
}

TEST(AlignedStashHardening, StashMagicUntouchedByLegitUse) {
    // Sanity: ordinary use of an aligned block leaves the magic readable
    // exactly where fast_free looks for it.
    void* p = fast_aligned_alloc(128, 96);
    ASSERT_NE(p, nullptr);
    std::memset(p, 0xAB, 96);
    EXPECT_EQ(*reinterpret_cast<std::uintptr_t*>(static_cast<char*>(p) - 16), kStashAlignMagic);
    EXPECT_EQ(StashAlignment(p), 128u);
    fast_free(p);
}

// ---------------------------------------------------------------------------
// Legitimate behaviour must not regress under the tightened bound.
// ---------------------------------------------------------------------------

TEST(AlignedStashHardening, LegitGrowShrinkStillWork) {
    const std::size_t alignment = 512;
    unsigned char pattern[300];
    for (std::size_t i = 0; i < sizeof(pattern); ++i) {
        pattern[i] = static_cast<unsigned char>(0x30 + (i % 40));
    }
    void* p = fast_aligned_alloc(alignment, 300);
    ASSERT_NE(p, nullptr);
    ASSERT_EQ(reinterpret_cast<std::uintptr_t>(p) % alignment, 0u);
    std::memcpy(p, pattern, sizeof(pattern));

    // Grow: new block, alignment preserved, old bytes intact.
    void* grown = fast_realloc(p, 2048);
    ASSERT_NE(grown, nullptr);
    EXPECT_EQ(reinterpret_cast<std::uintptr_t>(grown) % alignment, 0u);
    EXPECT_EQ(std::memcmp(grown, pattern, sizeof(pattern)), 0);
    // Shrink: in place, alignment preserved, bytes intact.
    void* shrunk = fast_realloc(grown, 64);
    EXPECT_EQ(shrunk, grown);
    EXPECT_EQ(reinterpret_cast<std::uintptr_t>(shrunk) % alignment, 0u);
    EXPECT_EQ(std::memcmp(shrunk, pattern, 64), 0);
    fast_free(shrunk);
}

TEST(AlignedStashHardening, ExactCapacityGrowAccepted) {
    // A size that exactly fills the aligned capacity must still realloc:
    // the tightened bound is inclusive (old_size + offset <= usable).
    const std::size_t alignment = 64;
    void* p = fast_aligned_alloc(alignment, 16);
    ASSERT_NE(p, nullptr);
    void* raw = StashRaw(p);
    const std::size_t offset =
        static_cast<std::size_t>(static_cast<char*>(p) - static_cast<char*>(raw));
    bool is_large = false;
    const std::size_t usable = RawUsable(p, is_large);
    const std::size_t max_payload = usable - offset;
    // Grow right up to the exact capacity of the block.
    void* grown = fast_realloc(p, max_payload);
    ASSERT_NE(grown, nullptr);
    EXPECT_EQ(reinterpret_cast<std::uintptr_t>(grown) % alignment, 0u);
    fast_free(grown);
}
