// ============================================================================
// Global operator new/delete override tests.
//
// Built unconditionally; the case bodies exist only when the program is
// compiled with FASTALLOC_OVERRIDE_NEW (the dedicated CI job configures with
// -DFASTALLOC_OVERRIDE_NEW=ON, which routes the WHOLE program - gtest and
// the test framework included - through the overrides, so merely building
// and running the suite already exercises the replacement for a whole
// program).
//
// The override replaces new and delete as a complete set: a form left to
// the C++ library would take its memory from another allocator while the
// matching delete routes the pointer into fast_free, and C++17 over-aligned
// types (alignas(64), std::vector<alignas(32) T>) select the align_val_t
// family. These tests pin every route to FastAlloc and verify data
// integrity around them.
// ============================================================================
#include <gtest/gtest.h>
#include "fast_alloc.h"

#ifdef FAST_ALLOC_OVERRIDE_NEW

#include <new>
#include <cstdint>
#include <cstring>
#include <vector>

namespace {

struct alignas(64) CacheLine {
    char payload[64];
};

struct alignas(32) WideElem {
    std::uint64_t a, b, c, d;
};

// A constructor that throws leaves the compiler to release the memory: it
// calls the deallocation function that matches the allocation function of
// the new-expression. For a nothrow aligned new those are the nothrow
// aligned delete forms. The destructor is non-trivial, so arrays of this
// type carry an element count in front of the elements.
// An allocation whose result is never used can be removed by the optimizer
// together with its delete. A volatile store of the pointer keeps it real.
void* volatile Published = nullptr;

struct ConstructionAborted { int index; };

struct alignas(64) Tracked {
    char payload[64];
    Tracked();
    ~Tracked();
    Tracked(const Tracked&) = delete;
    Tracked& operator=(const Tracked&) = delete;

    static int live;        // constructed and not yet destroyed
    static int next_value;  // what the next constructor uses
    static const int kThrowsAt = 1;

    static void Reset(int first_value) { live = 0; next_value = first_value; }
};

int Tracked::live = 0;
int Tracked::next_value = 0;
const int Tracked::kThrowsAt;

Tracked::Tracked() {
    const int value = next_value++;
    if (value == kThrowsAt) {
        Published = this;
        throw ConstructionAborted{value};
    }
    std::memset(payload, static_cast<unsigned char>(0x40 + value), sizeof(payload));
    ++live;
}

Tracked::~Tracked() { --live; }

// New handlers for the tests: the first never makes memory available, so an
// allocator that keeps consulting it for a request it cannot serve hangs the
// program; the second gives up by throwing on its third call.
int NewHandlerCalls = 0;
void CountingNewHandler() { ++NewHandlerCalls; }
void GivingUpNewHandler() {
    if (++NewHandlerCalls >= 3) throw std::bad_alloc();
}

// FastAllocStats is flushed when fast_alloc_stats() is called, so a
// before/after delta of alloc counters on this thread is meaningful.
// delta_at_least (not equality): framework bookkeeping may allocate on the
// same thread between the snapshots.
std::size_t AllocCount() {
    const FastAlloc::FastAllocStats s = FastAlloc::fast_alloc_stats();
    return s.small_allocs + s.large_allocs;
}

// The statements between the two snapshots took one block from FastAlloc and
// gave it back to FastAlloc - not to another allocator, and not to nothing.
//
// The alloc/free counters are TLS-batched (flushed every 256 ops, at stats()
// calls and at thread exit) and the whole program runs under the override in
// this configuration, so between two snapshots the framework's own traffic
// can land on the global counters as well. The allocation and free counts
// never decrease (monotonic), so the pair sum is a stable observable: one
// real alloc+free pair between the snapshots moves the sum by at least 2.
// This is robust against any cross-thread batched flush that lands in
// between, which the separate per-counter deltas are not.
void ExpectOneBlockTakenAndReturned(const FastAlloc::FastAllocStats& before,
                                    const FastAlloc::FastAllocStats& after) {
    const std::size_t before_moves =
        before.small_allocs + before.small_frees +
        before.large_allocs + before.large_frees;
    const std::size_t after_moves =
        after.small_allocs + after.small_frees +
        after.large_allocs + after.large_frees;
    EXPECT_GE(after_moves, before_moves + 2);
    EXPECT_LE(after.current_live_blocks, before.current_live_blocks);
}

void FillAndVerify(void* p, std::size_t bytes, unsigned char tag) {
    std::memset(p, tag, bytes);
    const unsigned char* q = static_cast<const unsigned char*>(p);
    for (std::size_t i = 0; i < bytes; ++i) {
        ASSERT_EQ(q[i], static_cast<unsigned char>(tag));
    }
}

} // namespace

TEST(OverrideNew, PlainNewDeleteRoutesThroughFastAlloc) {
    const std::size_t before = AllocCount();
    auto* p = new CacheLine;
    EXPECT_NE(p, nullptr);
    EXPECT_GE(AllocCount(), before + 1);
    FillAndVerify(p, sizeof(CacheLine), 0xA5);
    delete p;  // plain delete on a FastAlloc block: must route back
}

TEST(OverrideNew, NothrowNewPlusPlainDeleteIsConsistent) {
    // Nothrow new has to allocate through FastAlloc: memory from another
    // allocator released by a delete that routes into FastAlloc is a
    // cross-allocator free.
    const std::size_t before = AllocCount();
    CacheLine* p = new (std::nothrow) CacheLine;
    ASSERT_NE(p, nullptr);
    EXPECT_GE(AllocCount(), before + 1);  // allocated by FastAlloc, not by another allocator
    FillAndVerify(p, sizeof(CacheLine), 0x5C);
    delete p;  // the matching release for the nothrow allocation

    // The allocator still hands out distinct, writable blocks of the same
    // class afterwards.
    CacheLine* live[8] = {};
    for (auto& q : live) {
        q = new CacheLine;
        ASSERT_NE(q, nullptr);
        for (const auto* r : live) {
            if (r != q && r != nullptr) {
                EXPECT_NE(r, q);
            }
        }
    }
    for (auto* q : live) FillAndVerify(q, sizeof(CacheLine), 0x33);
    for (auto* q : live) delete q;
}

TEST(OverrideNew, NothrowNewReturnsNullOnImpossibleSize) {
    void* p = ::operator new(static_cast<std::size_t>(-1),
                             std::nothrow);
    EXPECT_EQ(p, nullptr);
    p = ::operator new[](static_cast<std::size_t>(-1), std::nothrow);
    EXPECT_EQ(p, nullptr);
}

TEST(OverrideNew, AlignedNewDeleteFamilyRoutesThroughFastAlloc) {
    const std::size_t before = AllocCount();
    auto* p = new CacheLine;  // selects operator new(size, align_val_t{64})
    ASSERT_NE(p, nullptr);
    EXPECT_EQ(reinterpret_cast<std::uintptr_t>(p) % 64u, 0u);
    EXPECT_GE(AllocCount(), before + 1);
    FillAndVerify(p, sizeof(CacheLine), 0xC3);
    delete p;  // selects aligned delete -> fast_free stash path

    auto* arr = new CacheLine[3];
    ASSERT_NE(arr, nullptr);
    EXPECT_EQ(reinterpret_cast<std::uintptr_t>(arr) % 64u, 0u);
    FillAndVerify(arr, 3 * sizeof(CacheLine), 0x3C);
    delete[] arr;
}

TEST(OverrideNew, AlignedNothrowNewRoutesThroughFastAlloc) {
    const std::size_t before = AllocCount();
    CacheLine* p = new (std::nothrow) CacheLine;
    ASSERT_NE(p, nullptr);
    EXPECT_EQ(reinterpret_cast<std::uintptr_t>(p) % 64u, 0u);
    EXPECT_GE(AllocCount(), before + 1);
    FillAndVerify(p, sizeof(CacheLine), 0x77);
    delete p;
}

TEST(OverrideNew, AlignedNothrowNewReleasesThroughFastAllocWhenTheConstructorThrows) {
    Tracked::Reset(Tracked::kThrowsAt);
    const FastAlloc::FastAllocStats before = FastAlloc::fast_alloc_stats();
    int caught = 0;
    try {
        auto* p = new (std::nothrow) Tracked;  // the constructor throws
        delete p;                              // not reached
        FAIL() << "the constructor did not throw";
    } catch (const ConstructionAborted&) {
        ++caught;
    }
    EXPECT_EQ(caught, 1);
    EXPECT_EQ(Tracked::live, 0);
    ExpectOneBlockTakenAndReturned(before, FastAlloc::fast_alloc_stats());

    // The allocator still serves the class the block came from.
    Tracked::Reset(10);
    auto* q = new (std::nothrow) Tracked;
    ASSERT_NE(q, nullptr);
    FillAndVerify(q, sizeof(Tracked), 0x4A);
    delete q;
    EXPECT_EQ(Tracked::live, 0);
}

TEST(OverrideNew, AlignedNothrowArrayNewReleasesThroughFastAllocWhenAConstructorThrows) {
    // The second element throws after the first was constructed: the first
    // is destroyed and the whole array is released, by the compiler.
    Tracked::Reset(0);
    const FastAlloc::FastAllocStats before = FastAlloc::fast_alloc_stats();
    int caught = 0;
    try {
        auto* p = new (std::nothrow) Tracked[4];
        delete[] p;
        FAIL() << "no constructor threw";
    } catch (const ConstructionAborted&) {
        ++caught;
    }
    EXPECT_EQ(caught, 1);
    EXPECT_EQ(Tracked::live, 0);
    ExpectOneBlockTakenAndReturned(before, FastAlloc::fast_alloc_stats());
}

TEST(OverrideNew, AlignedArrayWithElementCountRoundTrips) {
    // A non-trivial destructor makes the compiler keep an element count in
    // front of the array, so the pointer delete[] receives is not the one
    // the allocation function returned.
    Tracked::Reset(20);
    const FastAlloc::FastAllocStats before = FastAlloc::fast_alloc_stats();
    Tracked* p = new Tracked[4];
    ASSERT_NE(p, nullptr);
    EXPECT_EQ(reinterpret_cast<std::uintptr_t>(p) % 64u, 0u);
    EXPECT_EQ(Tracked::live, 4);
    for (int i = 0; i < 4; ++i) {
        FillAndVerify(p[i].payload, sizeof(p[i].payload),
                      static_cast<unsigned char>(0x40 + 20 + i));
    }
    delete[] p;
    EXPECT_EQ(Tracked::live, 0);
    ExpectOneBlockTakenAndReturned(before, FastAlloc::fast_alloc_stats());

    // The nothrow form of the same array.
    Tracked::Reset(30);
    const FastAlloc::FastAllocStats before_nothrow = FastAlloc::fast_alloc_stats();
    Tracked* q = new (std::nothrow) Tracked[5];
    ASSERT_NE(q, nullptr);
    EXPECT_EQ(reinterpret_cast<std::uintptr_t>(q) % 64u, 0u);
    EXPECT_EQ(Tracked::live, 5);
    for (int i = 0; i < 5; ++i) {
        FillAndVerify(q[i].payload, sizeof(q[i].payload),
                      static_cast<unsigned char>(0x40 + 30 + i));
    }
    delete[] q;
    EXPECT_EQ(Tracked::live, 0);
    ExpectOneBlockTakenAndReturned(before_nothrow, FastAlloc::fast_alloc_stats());

    // The allocator still hands out distinct blocks of that size, each
    // holding the four values its own constructors wrote.
    Tracked::Reset(40);
    Tracked* again[8] = {};
    for (auto& r : again) {
        r = new Tracked[4];
        ASSERT_NE(r, nullptr);
        for (const auto* s : again) {
            if (s != r && s != nullptr) {
                EXPECT_NE(s, r);
            }
        }
    }
    for (std::size_t k = 0; k < 8; ++k) {
        for (std::size_t i = 0; i < 4; ++i) {
            EXPECT_EQ(static_cast<unsigned char>(again[k][i].payload[0]),
                      static_cast<unsigned char>(0x40 + 40 + 4 * k + i))
                << "array " << k << " element " << i;
        }
    }
    for (auto* r : again) delete[] r;
    EXPECT_EQ(Tracked::live, 0);
}

TEST(OverrideNew, UnsupportedAlignmentThrowsWithoutRunningTheNewHandler) {
    // The new handler exists to make memory available. An alignment the
    // allocator does not provide cannot be obtained by running it, so the
    // throwing forms report the failure at once.
    struct alignas(8192) LargeAlign { char payload[8192]; };
    const std::new_handler previous = std::set_new_handler(CountingNewHandler);
    NewHandlerCalls = 0;
    int caught = 0;
    try {
        LargeAlign* p = new LargeAlign;
        Published = p;
        std::memset(p->payload, 1, sizeof(p->payload));
        delete p;
        FAIL() << "an alignment above the supported maximum was served";
    } catch (const std::bad_alloc&) {
        ++caught;
    }
    try {
        LargeAlign* p = new LargeAlign[2];
        Published = p;
        std::memset(p[0].payload, 1, sizeof(p[0].payload));
        delete[] p;
        FAIL() << "an alignment above the supported maximum was served (array)";
    } catch (const std::bad_alloc&) {
        ++caught;
    }
    std::set_new_handler(previous);
    EXPECT_EQ(caught, 2);
    EXPECT_EQ(NewHandlerCalls, 0);

    // The nothrow forms return nullptr for the same request.
    void* q = ::operator new(sizeof(LargeAlign),
                             std::align_val_t(alignof(LargeAlign)), std::nothrow);
    EXPECT_EQ(q, nullptr);
    q = ::operator new[](sizeof(LargeAlign),
                         std::align_val_t(alignof(LargeAlign)), std::nothrow);
    EXPECT_EQ(q, nullptr);

    // The handler is still consulted for a request that fails for lack of
    // memory: the retry loop runs it until it gives up by throwing.
    const std::new_handler again = std::set_new_handler(GivingUpNewHandler);
    NewHandlerCalls = 0;
    caught = 0;
    try {
        void* p = ::operator new(static_cast<std::size_t>(-1));
        (void)p;
        FAIL() << "an unrepresentable size was served";
    } catch (const std::bad_alloc&) {
        ++caught;
    }
    std::set_new_handler(again);
    EXPECT_EQ(caught, 1);
    EXPECT_EQ(NewHandlerCalls, 3);
}

TEST(OverrideNew, VectorOfOverAlignedElements) {
    // std::vector<alignas(32) T> allocates via the aligned new family in
    // C++17; growth, copy and destruction must all stay on FastAlloc.
    const std::size_t before = AllocCount();
    std::vector<WideElem> v;
    for (int i = 0; i < 256; ++i) {
        v.push_back(WideElem{
            static_cast<std::uint64_t>(i), 0x0F0F0F0F0F0F0F0Full,
            static_cast<std::uint64_t>(~i), 0xF00DF00DF00DF00Dull});
    }
    EXPECT_EQ(v.size(), 256u);
    EXPECT_GE(AllocCount(), before + 1);
    for (std::size_t i = 0; i < v.size(); ++i) {
        ASSERT_EQ(v[i].a, i);
        ASSERT_EQ(v[i].b, 0x0F0F0F0F0F0F0F0Full);
        ASSERT_EQ(v[i].c, ~i);
        ASSERT_EQ(v[i].d, 0xF00DF00DF00DF00Dull);
    }
    // Force a reallocation copy and verify data survives the move.
    v.reserve(1024);
    for (std::size_t i = 0; i < 256; ++i) {
        ASSERT_EQ(v[i].a, i);
    }
}

TEST(OverrideNew, StringAndChurnUnderOverride) {
    // The whole program runs under the override in this configuration;
    // exercise ordinary std:: machinery end-to-end as a smoke test.
    std::vector<std::string> words;
    for (int i = 0; i < 1000; ++i) {
        words.push_back("fastalloc-override-" + std::to_string(i));
    }
    for (int i = 0; i < 1000; ++i) {
        ASSERT_EQ(words[i], "fastalloc-override-" + std::to_string(i));
    }
}

#endif // FAST_ALLOC_OVERRIDE_NEW
