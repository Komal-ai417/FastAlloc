// ============================================================================
// Property tests for the shared fuzzing core (fuzz/fuzz_core.h).
//
// The byte-program decoder + shadow model is a measurement tool in its own
// right: it is what certifies "the allocator behaved" during fuzz campaigns.
// These tests pin the tool's own contracts so a campaign cannot silently
// weaken:
//   1. Input lifetimes: the shadow map AND the handle order persist across
//      RunProgram calls, so feeding bytes {01} and {60} as two inputs must
//      produce the same model state as feeding {01 60} as one input. (At the
//      reviewed revision ab5c97fa the handle order was per-input: the two
//      input form left the block live forever and later frees could never
//      reach it.)
//   2. Bounded persistence: an input that would push the live set past
//      kMaxLiveSlots / kMaxLiveBytes triggers a deterministic drain first.
//   3. The invariant checks themselves reject a corrupted payload (negative
//      control): if the markers no longer guard anything, the campaign
//      reports clean runs for broken allocators.
//   4. Zero-op inputs do no work and change no model state.
// ============================================================================
#include <gtest/gtest.h>

#include "fuzz_core.h"

#include <cstring>
#include <unordered_set>
#include <utility>
#include <vector>

using FastAlloc::fast_free;

namespace {

using fuzzcore::RunProgram;
using fuzzcore::Shadow;
using fuzzcore::Stats;

struct ModelSnapshot {
    std::size_t live_blocks = 0;
    std::size_t live_bytes = 0;
    std::size_t total_ops = 0;
    // The (size, marker) multiset of every live record: pointers differ
    // between two sequences (the allocator keeps serving new addresses), the
    // logical state must not.
    std::vector<std::pair<std::size_t, unsigned char>> records;
};

ModelSnapshot snapshot(const Shadow& s) {
    ModelSnapshot m;
    m.live_blocks = s.live.size();
    m.live_bytes = s.bytes_live();
    m.total_ops = s.total_ops;
    m.records.reserve(s.live.size());
    for (const auto& kv : s.live)
        m.records.emplace_back(kv.second.size, kv.second.fill);
    return m;
}

} // namespace

// --- 1. Input-lifetime equivalence ---------------------------------------

TEST(FuzzCoreTest, TwoInputsEquivalentToConcatenatedSingleInput) {
    // {01} = ALLOC(1); {60} = FREE index 0; {01 60} = both in one input.
    Shadow a;
    Stats sa;
    ASSERT_TRUE(RunProgram(reinterpret_cast<const uint8_t*>("\x01"), 1, a, sa));
    ASSERT_EQ(a.live.size(), 1u) << "first input must leave one live block";
    ASSERT_TRUE(RunProgram(reinterpret_cast<const uint8_t*>("\x60"), 1, a, sa));
    // The handle order persisted: the second input could reach the block.
    ASSERT_EQ(a.live.size(), 0u) << "free in a second input must reach the first input's block";

    Shadow b;
    Stats sb;
    ASSERT_TRUE(RunProgram(reinterpret_cast<const uint8_t*>("\x01\x60"), 2, b, sb));
    ASSERT_EQ(b.live.size(), 0u);

    // Same logical end state and same op counts.
    const ModelSnapshot ma = snapshot(a), mb = snapshot(b);
    EXPECT_EQ(ma.live_blocks, mb.live_blocks);
    EXPECT_EQ(ma.live_bytes, mb.live_bytes);
    EXPECT_EQ(ma.total_ops, mb.total_ops);
    EXPECT_EQ(ma.records, mb.records);
}

TEST(FuzzCoreTest, SizedFreeInLaterInputReachesEarlierAllocation) {
    // {01} = ALLOC(1); {C0} = SIZED_FREE index 0 (same-thread sized path).
    Shadow s;
    Stats st;
    ASSERT_TRUE(RunProgram(reinterpret_cast<const uint8_t*>("\x01"), 1, s, st));
    ASSERT_EQ(s.live.size(), 1u);
    ASSERT_TRUE(RunProgram(reinterpret_cast<const uint8_t*>("\xC0"), 1, s, st));
    EXPECT_EQ(s.live.size(), 0u);
    EXPECT_EQ(st.sized_frees, 1u);
    EXPECT_EQ(st.frees, 0u) << "the sized path must be counted separately from plain frees";
}

TEST(FuzzCoreTest, ReallocInLaterInputReachesEarlierAllocation) {
    // {01} = ALLOC(1); {84} = REALLOC index 4%1=0 to 1+(4-1)*131=394 bytes.
    Shadow s;
    Stats st;
    ASSERT_TRUE(RunProgram(reinterpret_cast<const uint8_t*>("\x01"), 1, s, st));
    ASSERT_EQ(s.live.size(), 1u);
    ASSERT_TRUE(RunProgram(reinterpret_cast<const uint8_t*>("\x84"), 1, s, st));
    ASSERT_EQ(s.live.size(), 1u) << "realloc moves the record, it must not lose it";
    EXPECT_EQ(s.live.begin()->second.size, 1u + 3u * 131u);
}

// --- 2. Bounded persistence ------------------------------------------------

TEST(FuzzCoreTest, LiveSetIsDrainedWhenSlotCapIsReached) {
    Shadow s;
    Stats st;
    // kMaxLiveSlots ALLOC ops as one input fills the model exactly to the
    // cap; the next input must trigger a deterministic drain first.
    const std::size_t k = fuzzcore::kMaxLiveSlots;
    std::vector<uint8_t> fill(k, 0x03); // op 0 arg 3 -> ALLOC size 1+2*67
    ASSERT_TRUE(RunProgram(fill.data(), fill.size(), s, st));
    EXPECT_EQ(s.live.size(), k);
    EXPECT_EQ(st.drains, 0u);
    // One more alloc: the pre-input check drains deterministically.
    ASSERT_TRUE(RunProgram(reinterpret_cast<const uint8_t*>("\x03"), 1, s, st));
    EXPECT_EQ(st.drains, 1u);
    EXPECT_LE(s.live.size(), 1u) << "after the drain only the new input's block is live";
    s.drain();
}

// --- 3. The invariants must reject corruption (negative control) ----------

TEST(FuzzCoreTest, MarkerCheckDetectsDestroyedPayload) {
    Shadow s;
    Stats st;
    ASSERT_TRUE(RunProgram(reinterpret_cast<const uint8_t*>("\x05"), 1, s, st));
    ASSERT_EQ(s.live.size(), 1u);
    // Corrupt the head marker of the live block: the next FREE (0x60 =
    // FREE index 0, which checks markers first) must flag the invariant.
    void* p = s.order.front();
    static_cast<unsigned char*>(p)[0] ^= 0xFF;
    ASSERT_FALSE(RunProgram(reinterpret_cast<const uint8_t*>("\x60"), 1, s, st))
        << "a destroyed marker must abort the campaign";
    // Cleanup: the model is now deliberately inconsistent with the payload;
    // free through the raw pointer (not the model) and clear.
    fast_free(p);
    s.live.clear();
    s.order.clear();
}

// --- 4. Zero-work inputs ----------------------------------------------------

TEST(FuzzCoreTest, EmptyInputDoesNoWork) {
    Shadow s;
    Stats st;
    ASSERT_TRUE(RunProgram(nullptr, 0, s, st));
    EXPECT_EQ(s.total_ops, 0u);
    EXPECT_EQ(s.live.size(), 0u);
    EXPECT_EQ(st.allocs, 0u);
}

// --- 5. Campaign-level sanity over a deterministic mixed program ----------

TEST(FuzzCoreTest, MixedProgramRunsCleanAndDrainsFully) {
    Shadow s;
    Stats st;
    const uint8_t prog[] = {
        0x03, // ALLOC small
        0x45, // ALLOC_ALIGNED (align 512)
        0x5A, // CALLOC
        0x21, // ALLOC_LARGE
        0x84, // REALLOC grow
        0x60, // FREE index 0
        0xC3, // SIZED_FREE
        0xFD, // CHURN pressure
        0x00, // ALLOC zero-size contract (one usable byte)
        0x80, // REALLOC(p, 0): C11 free-and-return-null
    };
    ASSERT_TRUE(RunProgram(prog, sizeof prog, s, st));
    EXPECT_GT(s.total_ops, 0u);
    EXPECT_GT(st.allocs + st.allocs_large + st.aligned + st.callocs, 0u);
    EXPECT_EQ(st.zero_size_ops, 2u) << "the zero-size alloc and realloc-to-zero";
    s.drain();
    EXPECT_EQ(s.live.size(), 0u);
    EXPECT_EQ(s.order.size(), 0u);
}
