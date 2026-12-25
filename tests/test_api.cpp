// ============================================================================
// Public API behaviour tests: malloc / free / calloc / realloc, zero-size
// semantics, null handling, alignment guarantees, calloc overflow guard.
// ============================================================================
#include <gtest/gtest.h>
#include "fast_alloc.h"
#include "fast_alloc_config.h"
#include "test_hooks.h"

#include <cstring>
#include <cstdint>
#include <cerrno>
#include <iterator>
#include <vector>
#include <set>

using namespace FastAlloc;

// ---------------------------------------------------------------------------
TEST(ApiTest, MallocFreeBasic) {
    void* p = fast_malloc(64);
    ASSERT_NE(p, nullptr);
    std::memset(p, 0xAB, 64);
    fast_free(p);
}

TEST(ApiTest, FreeNullIsNoop) {
    fast_free(nullptr); // must not crash
    SUCCEED();
}

// Pointers in the null page can never be heap blocks: that page is never
// mapped. The allocator must ignore such pointers safely without crashing in
// both release and debug modes.
TEST(ApiTest, FreeNonCanonicalPointerIsDroppedNotFatal) {
    fast_free(reinterpret_cast<void*>(0x10));          // low invalid address
    fast_free(reinterpret_cast<void*>(0x1000));        // anywhere in the null page
    fast_free_sized(reinterpret_cast<void*>(0x20), 8); // sized path, same guard
    void* live = fast_malloc(32);                      // allocator still serviceable
    ASSERT_NE(live, nullptr);
    std::memset(live, 0x5A, 32);
    fast_free(live);
    SUCCEED();
}

// Sized deallocation with an incorrect size hint must route the block through
// its true size class derived from its header, preventing freelist corruption.
TEST(ApiTest, FreeSizedWrongHintRoutesToTrueClass) {
    void* p = fast_malloc(8); // true class: RequestToClass(8 + 16) -> 1
    ASSERT_NE(p, nullptr);
    // Free with a hint that maps to a DIFFERENT class (64 -> class 4).
    fast_free_sized(p, 64);
    // The block must come back from a class-1 allocation (its true bin),
    // not be lost in the class-4 bin.
    void* again = fast_malloc(8);
    ASSERT_NE(again, nullptr);
#if FASTALLOC_QUARANTINE_ACTIVE
    // Diagnostic quarantine: p waits in the ring, so the very next
    // allocation cannot be p. Once it leaves, its own header routes it to the
    // TRUE class bin and a class-1 request gets it back ('again' stays live,
    // so nothing of class 1 sits in front of p).
    EXPECT_NE(again, p);
    DrainQuarantineForTest();
    void* recycled = fast_malloc(8);
    ASSERT_NE(recycled, nullptr);
    EXPECT_EQ(recycled, p); // recycled through the correct bin
    fast_free(recycled);
    fast_free(again);
#else
    EXPECT_EQ(again, p); // recycled through the correct bin
    fast_free(again);
#endif

    // Allocator stays fully serviceable afterwards.
    for (int i = 0; i < 256; ++i) {
        void* q = fast_malloc(48);
        ASSERT_NE(q, nullptr);
        fast_free_sized(q, 48); // matching hint: fast path
    }
    SUCCEED();
}

// A header that carries the large-block liveness marker but a span size that
// is not a page-rounded span describes a damaged block: nothing about it can
// be trusted, so it must be dropped rather than cached.
TEST(ApiTest, FreeWithCorruptLargeHeaderIsDroppedNotCached) {
#if FASTALLOC_DEBUG_ENABLED
    GTEST_SKIP() << "debug build: the registry fatals on forged pointers by design";
#else
    // Forge a 16-byte header in a block the allocator owns (only a pointer
    // inside its memory reaches the large-block checks): the liveness marker
    // in the slab slot, alloc_size = 0xDD (not a page-rounded span). The user
    // pointer follows the header.
    unsigned char* const holder = static_cast<unsigned char*>(fast_malloc(256));
    ASSERT_NE(holder, nullptr);
    std::memcpy(holder, &kLargeLiveMagic, sizeof(kLargeLiveMagic));
    std::memset(holder + 8, 0xDD, 8); // alloc_size = garbage
    void* user = holder + 16;
    fast_free(user); // must be dropped, not cached, not crashed

    // Same for fast_realloc: a bogus large header yields EINVAL/nullptr,
    // never a copy through a garbage size.
    errno = 0;
    void* r = fast_realloc(user, 128);
    EXPECT_EQ(r, nullptr);
    EXPECT_EQ(errno, EINVAL);

    // The allocator stays serviceable; the large path still works.
    void* live = fast_malloc(64 * 1024);
    ASSERT_NE(live, nullptr);
    std::memset(live, 1, 64 * 1024);
    fast_free(live);
    void* small = fast_malloc(32);
    ASSERT_NE(small, nullptr);
    fast_free(small);
    fast_free(holder);
    SUCCEED();
#endif
}

// A pointer the allocator never issued must not enter a free list, however
// plausible the bytes in front of it look. Release builds carry no pointer
// registry, so "is this a live large block?" may only be decided by a marker
// the allocator itself wrote - never by an empty slot followed by a
// page-rounded size, a pattern found in ordinary user memory (zeroed padding
// followed by a length).
TEST(ApiTest, ForeignPointerIsNotTakenForALargeBlock) {
#if FASTALLOC_DEBUG_ENABLED
    GTEST_SKIP() << "debug build: the registry fatals on forged pointers by design";
#else
    // The bytes are laid out inside a block the allocator owns: only for a
    // pointer in its memory do the large-block checks run at all.
    constexpr std::size_t holder_size = 512;
    unsigned char* const foreign = static_cast<unsigned char*>(fast_malloc(holder_size));
    ASSERT_NE(foreign, nullptr);
    std::memset(foreign, 0xEE, holder_size);
    void* user = foreign + 32;
    std::memset(foreign + 16, 0, 8);                       // empty slot
    *reinterpret_cast<std::size_t*>(foreign + 24) = 16384; // page-rounded size
    fast_free(user);

    // A 12000-byte request rounds to a 12288-byte span, the size class in
    // which a 16384-byte entry is looked up: a cached foreign pointer would
    // be returned from here.
    for (int i = 0; i < 8; ++i) {
        void* p = fast_malloc(12000);
        ASSERT_NE(p, nullptr);
        const unsigned char* bytes = static_cast<const unsigned char*>(p);
        EXPECT_FALSE(bytes >= foreign && bytes < foreign + holder_size)
            << "a pointer the allocator never issued was handed out";
        fast_free(p);
    }

    // Nor may realloc read through the foreign pointer as a span.
    errno = 0;
    EXPECT_EQ(fast_realloc(user, 32u * 1024), nullptr);
    EXPECT_EQ(errno, EINVAL);
    fast_free(foreign);
#endif
}

// ---------------------------------------------------------------------------
// Non-canonical pointer guard: pointers in the non-canonical upper range
// (>= 2^47) or misaligned addresses must be dropped safely across free and realloc
// entry points without causing hardware faults.
// ---------------------------------------------------------------------------
TEST(ApiTest, FreeNonCanonicalHighPointerIsDroppedNotFatal) {
    // Non-canonical addresses (>= 2^47).
    fast_free(reinterpret_cast<void*>(0xd90b6085fe368400ull));
    // The canonical boundary itself and beyond.
    fast_free(reinterpret_cast<void*>(0x0000800000000000ull));
    fast_free(reinterpret_cast<void*>(0xffffffffff600000ull));
    // Same class through the sized and realloc paths.
    fast_free_sized(reinterpret_cast<void*>(0xd90b6085fe368400ull), 8);
    errno = 0;
    void* r = fast_realloc(reinterpret_cast<void*>(0xd90b6085fe368400ull), 128);
    EXPECT_EQ(r, nullptr);
    EXPECT_EQ(errno, EINVAL);

    // Allocator stays fully serviceable afterwards.
    void* live = fast_malloc(64);
    ASSERT_NE(live, nullptr);
    std::memset(live, 0x5A, 64);
    fast_free(live);
    SUCCEED();
}

// ---------------------------------------------------------------------------
// The allocator hands out memory only out of what it obtains from the
// operating system, so an address outside that memory was never one of its
// blocks, and nothing may be read through it: not the first address above the
// null page, not a pointer truncated to 32 bits, not static data or the stack
// of the calling thread. Debug builds stop on the aligned ones with a
// violation instead (DebugAidsDeathTest).
// ---------------------------------------------------------------------------
TEST(ApiTest, FreeOfAnAddressOutsideTheAllocatorMemoryIsDroppedNotFatal) {
#if FASTALLOC_DEBUG_ENABLED
    GTEST_SKIP()
        << "debug build: an aligned address outside the allocator's memory is a fatal violation";
#else
    // Under ASan a frame whose variables' addresses are taken may live on a
    // fake stack mapped next to the allocator's memory, inside its address
    // range, and the header read that follows is what the sanitizer reports:
    // the stack object is probed where the stack is where the operating
    // system put it.
    [[maybe_unused]] alignas(16) unsigned char stack_object[64] = {};
    alignas(16) static unsigned char static_object[64] = {};
    // Program objects (static or stack) are mapped wherever the operating
    // system puts them, so even a plausible address is a safe probe: the
    // header read of the drop path touches readable memory and the pointer
    // is rejected as naming no slab.
    const void* const program_objects[] = {
        static_object,
#if !defined(__SANITIZE_ADDRESS__)
        stack_object,
#endif
    };
    // The fixed literals are only valid probes where the recorded address
    // range says they are foreign. On Windows a large mapping can start low
    // (VirtualAlloc is free to place one near 0x100000), and the recorded
    // [floor, ceiling) span then covers unmapped holes: a literal inside
    // the span passes the plausibility gate, and the header read that
    // follows hits an unmapped page and faults. The span check is the
    // allocator's contract, so an in-range literal is not "outside the
    // allocator's memory" and is not probed here.
    const void* const literals[] = {
        reinterpret_cast<const void*>(
            0x10000), // the lowest address a mapping can have; mapped nowhere
        reinterpret_cast<const void*>(0x00000000deadbe00ull), // a pointer truncated to 32 bits
        reinterpret_cast<const void*>(
            0x0000800000000000ull), // above every mapping where the OS keeps them below 2^47
    };
    std::vector<const void*> outside(std::begin(program_objects), std::end(program_objects));
    for (const void* literal : literals) {
        if (!IsPlausibleUserPtr(literal)) {
            outside.push_back(literal);
        }
    }
    // Nothing of it is taken for a free. Between the two snapshots only the
    // calls under test run, and the framework is used after the second: with
    // the global operator new replaced, its bookkeeping allocates through
    // this allocator as well.
    // Sized at run time: std::size(outside) is not a constant expression,
    // so an array bound by it would be a VLA.
    const std::size_t probe_count = outside.size();
    std::vector<void*> resized(probe_count, nullptr);
    std::vector<int> failure(probe_count, 0);
    const FastAllocStats before = fast_alloc_stats();
    for (std::size_t i = 0; i < probe_count; ++i) {
        void* const p = const_cast<void*>(outside[i]);
        fast_free(p);
        fast_free_sized(p, 64);
        errno = 0;
        resized[i] = fast_realloc(p, 128);
        failure[i] = errno;
    }
    const FastAllocStats after = fast_alloc_stats();

    for (std::size_t i = 0; i < probe_count; ++i) {
        SCOPED_TRACE(outside[i]);
        EXPECT_EQ(resized[i], nullptr);
        EXPECT_EQ(failure[i], EINVAL);
    }
    // Real blocks are unaffected.
    EXPECT_EQ(after.small_frees, before.small_frees);
    EXPECT_EQ(after.large_frees, before.large_frees);
    void* live = fast_malloc(64);
    ASSERT_NE(live, nullptr);
    EXPECT_TRUE(IsPlausibleUserPtr(live));
    std::memset(live, 0x5A, 64);
    fast_free(live);
    SUCCEED();
#endif
}

// ---------------------------------------------------------------------------
// The bounds of the allocator's address range are not user pointers: the
// lowest mapping begins with block headers, never with user data, and the
// highest one ends with a block. Freed, they are rejected like any other
// address outside the range, without the header read a block gets. Every
// block the allocator hands out, small, large or over-aligned, lies inside
// the range.
// ---------------------------------------------------------------------------
TEST(ApiTest, RangeBoundsAreRejectedAndEveryBlockLiesInside) {
#if FASTALLOC_DEBUG_ENABLED
    GTEST_SKIP() << "debug build: an aligned address that is not a block is a fatal violation";
#else
    void* small = fast_malloc(48);
    void* big = fast_malloc(3u << 20);
    void* over_aligned = fast_aligned_alloc(4096, 1000);
    ASSERT_NE(small, nullptr);
    ASSERT_NE(big, nullptr);
    ASSERT_NE(over_aligned, nullptr);
    const std::uintptr_t floor = HeapAddressFloor();
    const std::uintptr_t ceiling = HeapAddressCeiling();
    EXPECT_GT(ceiling, floor);
    EXPECT_EQ(floor % 4096, 0u);
    EXPECT_EQ(ceiling % 4096, 0u);
    for (const void* p : {small, big, over_aligned}) {
        const std::uintptr_t v = reinterpret_cast<std::uintptr_t>(p);
        EXPECT_GE(v, floor) << p;
        EXPECT_LT(v, ceiling) << p;
        EXPECT_TRUE(IsPlausibleUserPtr(p)) << p;
    }
    // The bounds belong to the allocator's memory, but no user pointer can
    // sit there: the lowest mapping begins with a header and the highest one
    // ends with a block.
    EXPECT_TRUE(IsPlausibleHeapPtr(reinterpret_cast<const void*>(floor)));
    for (const void* bound :
         {reinterpret_cast<const void*>(floor), reinterpret_cast<const void*>(ceiling)}) {
        EXPECT_FALSE(IsPlausibleUserPtr(bound)) << bound;
    }

    // The same window as above: the calls under test between the snapshots,
    // the framework after the second.
    const std::uintptr_t bounds[] = {floor, ceiling};
    // Sized-vector style as in the foreign-pointer test above: an array
    // bound by a run-time size would be a VLA on some compilers.
    const std::size_t bound_probe_count = std::size(bounds);
    std::vector<void*> resized(bound_probe_count, nullptr);
    std::vector<int> failure(bound_probe_count, 0);
    const FastAllocStats before = fast_alloc_stats();
    for (std::size_t i = 0; i < bound_probe_count; ++i) {
        void* const bound = reinterpret_cast<void*>(bounds[i]);
        fast_free(bound);
        fast_free_sized(bound, 48);
        errno = 0;
        resized[i] = fast_realloc(bound, 128);
        failure[i] = errno;
    }
    const FastAllocStats after = fast_alloc_stats();
    for (std::size_t i = 0; i < bound_probe_count; ++i) {
        SCOPED_TRACE(reinterpret_cast<void*>(bounds[i]));
        EXPECT_EQ(resized[i], nullptr);
        EXPECT_EQ(failure[i], EINVAL);
    }
    EXPECT_EQ(after.small_frees, before.small_frees);
    EXPECT_EQ(after.large_frees, before.large_frees);

    fast_free(small);
    fast_free(big);
    fast_free(over_aligned);
    SUCCEED();
#endif
}

TEST(ApiTest, FreeMisalignedPointerIsDroppedNotFatal) {
    // Inside the range where the program's objects live, but NOT 16-byte
    // aligned: every real FastAlloc user pointer is 16-aligned by
    // construction (fast_aligned_alloc clamps alignment to >= 16), so a
    // misaligned value is forged or shifted.
    fast_free(reinterpret_cast<void*>(0x00007f0000001008ull));
    fast_free(reinterpret_cast<void*>(0x0000555555555555ull + 8));
    fast_free_sized(reinterpret_cast<void*>(0x00007f0000001008ull), 16);
    errno = 0;
    void* r = fast_realloc(reinterpret_cast<void*>(0x00007f0000001008ull), 64);
    EXPECT_EQ(r, nullptr);
    EXPECT_EQ(errno, EINVAL);

    void* live = fast_malloc(48);
    ASSERT_NE(live, nullptr);
    fast_free_sized(live, 48); // matching-hint fast path still works
    SUCCEED();
}

// Every pointer the allocator hands out must satisfy the user-pointer
// plausibility predicate (itself and its block header inside the allocator's
// address range, 16-aligned) across small, large, and aligned allocation paths.
TEST(ApiTest, AllReturnsPassFullPlausibility) {
    const std::size_t sizes[] = {1,    8,    16,   24,   64,        100,        256,
                                 1024, 4096, 8192, 8193, 16 * 1024, 256 * 1024, 1024 * 1024};
    for (std::size_t size : sizes) {
        void* p = fast_malloc(size);
        ASSERT_NE(p, nullptr);
        EXPECT_TRUE(IsPlausibleUserPtr(p)) << "size=" << size;
        fast_free_sized(p, size);
    }
    for (std::size_t align : {16u, 32u, 64u, 4096u}) {
        void* p = fast_aligned_alloc(align, 128);
        ASSERT_NE(p, nullptr);
        EXPECT_TRUE(IsPlausibleUserPtr(p)) << "align=" << align;
        EXPECT_EQ(reinterpret_cast<std::uintptr_t>(p) % align, 0u);
        fast_free(p);
    }
    SUCCEED();
}

TEST(ApiTest, MallocZeroReturnsUniqueNonNull) {
    // Documented policy (glibc-compatible): unique non-null pointer.
    void* a = fast_malloc(0);
    void* b = fast_malloc(0);
    ASSERT_NE(a, nullptr);
    ASSERT_NE(b, nullptr);
    EXPECT_NE(a, b); // unique per allocation
    // The pointer must be usable as a 1-byte allocation.
    *static_cast<char*>(a) = 7;
    EXPECT_EQ(*static_cast<char*>(a), 7);
    fast_free(a);
    fast_free(b);
}

TEST(ApiTest, CallocZeroSizeReturnsNonNull) {
    void* a = fast_calloc(0, 16);
    void* b = fast_calloc(16, 0);
    ASSERT_NE(a, nullptr);
    ASSERT_NE(b, nullptr);
    fast_free(a);
    fast_free(b);
}

TEST(ApiTest, CallocZeroesMemory) {
    unsigned char* p = static_cast<unsigned char*>(fast_calloc(1024, 1));
    ASSERT_NE(p, nullptr);
    for (std::size_t i = 0; i < 1024; ++i) {
        EXPECT_EQ(p[i], 0u) << "byte " << i << " not zeroed";
        if (p[i] != 0)
            break;
    }
    fast_free(p);
}

TEST(ApiTest, CallocOverflowGuard) {
    // num * size would overflow SIZE_MAX -> must return nullptr.
    const std::size_t max = static_cast<std::size_t>(-1);
    EXPECT_EQ(fast_calloc(max / 2 + 1, 2), nullptr);
    EXPECT_EQ(fast_calloc(2, max / 2 + 1), nullptr);
    EXPECT_EQ(fast_calloc(max, max), nullptr);
}

TEST(ApiTest, ReallocNullActsAsMalloc) {
    void* p = fast_realloc(nullptr, 128);
    ASSERT_NE(p, nullptr);
    std::memset(p, 1, 128);
    fast_free(p);
}

TEST(ApiTest, ReallocZeroActsAsFree) {
    void* p = fast_malloc(128);
    ASSERT_NE(p, nullptr);
    EXPECT_EQ(fast_realloc(p, 0), nullptr); // C11 semantics: frees, returns null
    // p was freed: allocating the same class again must work.
    void* q = fast_malloc(128);
    ASSERT_NE(q, nullptr);
    fast_free(q);
}

TEST(ApiTest, Alignment16ForAllSizes) {
    const std::size_t sizes[] = {1,
                                 2,
                                 3,
                                 5,
                                 7,
                                 8,
                                 15,
                                 16,
                                 17,
                                 24,
                                 31,
                                 32,
                                 33,
                                 48,
                                 63,
                                 64,
                                 65,
                                 100,
                                 127,
                                 128,
                                 129,
                                 255,
                                 256,
                                 257,
                                 511,
                                 512,
                                 1000,
                                 1024,
                                 1025,
                                 4095,
                                 4096,
                                 4097,
                                 8175,
                                 8176,
                                 8177,
                                 8192,
                                 8193,
                                 16384,
                                 65536,
                                 1024 * 1024,
                                 4 * 1024 * 1024 + 137};
    for (std::size_t s : sizes) {
        void* p = fast_malloc(s);
        ASSERT_NE(p, nullptr) << "size " << s;
        EXPECT_EQ(reinterpret_cast<std::uintptr_t>(p) % 16u, 0u)
            << "size " << s << " not 16-byte aligned";
        fast_free(p);
    }
}

TEST(ApiTest, EveryByteOfRequestedImageIsWritable) {
    // Touch every byte of the requested size for boundary sizes: off-by-one
    // in size-class math would corrupt the next block's metadata.
    for (std::size_t s = 1; s <= 512; ++s) {
        unsigned char* p = static_cast<unsigned char*>(fast_malloc(s));
        ASSERT_NE(p, nullptr) << "size " << s;
        for (std::size_t i = 0; i < s; ++i)
            p[i] = static_cast<unsigned char>(i & 0xFF);
        for (std::size_t i = 0; i < s; ++i) {
            ASSERT_EQ(p[i], static_cast<unsigned char>(i & 0xFF))
                << "size " << s << " byte " << i << " corrupted";
        }
        fast_free(p);
    }
}

TEST(ApiTest, UniquePointers) {
    std::vector<void*> ptrs;
    std::set<void*> unique;
    for (int i = 0; i < 1000; ++i) {
        void* p = fast_malloc(64);
        ASSERT_NE(p, nullptr);
        ptrs.push_back(p);
        unique.insert(p);
    }
    EXPECT_EQ(ptrs.size(), unique.size()); // no duplicates handed out
    for (void* p : ptrs)
        fast_free(p);
}

TEST(ApiTest, FreeSizedMatchesFree) {
    // fast_free_sized must produce the same state as fast_free.
    void* a = fast_malloc(100);
    ASSERT_NE(a, nullptr);
    fast_free_sized(a, 100);

    void* b = fast_malloc(300);
    ASSERT_NE(b, nullptr);
    fast_free_sized(b, 300);

    void* c = fast_malloc(5000);
    ASSERT_NE(c, nullptr);
    fast_free_sized(c, 5000);

    // Allocator still healthy afterwards:
    void* d = fast_malloc(100);
    ASSERT_NE(d, nullptr);
    fast_free(d);
}

TEST(ApiTest, FreeSizedNullIsNoop) {
    fast_free_sized(nullptr, 64);
    SUCCEED();
}

TEST(ApiTest, FreeSizedWrongHintFallsBackSafely) {
    // A size hint that routes to "large" while the block is small must not
    // corrupt anything: the implementation falls back to the general path.
    void* p = fast_malloc(64);
    ASSERT_NE(p, nullptr);
    fast_free_sized(p, 64 * 1024); // deliberately wrong hint
    // Allocator healthy?
    void* q = fast_malloc(64);
    ASSERT_NE(q, nullptr);
    fast_free(q);
}

TEST(ApiTest, ReallocGrowsAndShrinksData) {
    unsigned char* p = static_cast<unsigned char*>(fast_malloc(64));
    ASSERT_NE(p, nullptr);
    for (int i = 0; i < 64; ++i)
        p[i] = static_cast<unsigned char>(i);

    p = static_cast<unsigned char*>(fast_realloc(p, 256));
    ASSERT_NE(p, nullptr);
    for (int i = 0; i < 64; ++i)
        EXPECT_EQ(p[i], static_cast<unsigned char>(i));
    for (int i = 64; i < 256; ++i)
        p[i] = 0xCD;

    p = static_cast<unsigned char*>(fast_realloc(p, 32)); // shrink
    ASSERT_NE(p, nullptr);
    for (int i = 0; i < 32; ++i)
        EXPECT_EQ(p[i], static_cast<unsigned char>(i));

    fast_free(p);
}

TEST(ApiTest, ReallocFailurePreservesOriginal) {
    // OOM on realloc: original block must stay valid and unfreed.
    void* p = fast_malloc(64);
    ASSERT_NE(p, nullptr);
    std::memset(p, 0x5A, 64);

    FastAllocTestSetOOMCountdown(1);
    void* q = fast_realloc(p, 64 * 1024 * 1024); // large growth needs a new span
    FastAllocTestSetOOMCountdown(0);
    EXPECT_EQ(q, nullptr);

    // Original intact?
    EXPECT_EQ(static_cast<unsigned char*>(p)[0], 0x5A);
    EXPECT_EQ(static_cast<unsigned char*>(p)[63], 0x5A);
    fast_free(p); // and still freeable
}

TEST(ApiTest, StatsBasics) {
    FastAllocStats before = fast_alloc_stats();

    void* p = fast_malloc(64);
    ASSERT_NE(p, nullptr);
    FastAllocStats mid = fast_alloc_stats();
    EXPECT_EQ(mid.small_allocs, before.small_allocs + 1);

    fast_free(p);
    FastAllocStats after = fast_alloc_stats();
    EXPECT_EQ(after.small_frees, before.small_frees + 1);
#if FASTALLOC_DEBUG_ENABLED
    EXPECT_EQ(after.current_live_blocks, before.current_live_blocks); // exact via registry
#endif
}
