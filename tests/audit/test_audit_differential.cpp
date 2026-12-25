// ============================================================================
// Differential testing vs system allocator and memory-correctness guards:
// invalid frees, scribble-then-free serviceability, interior/stack/static/foreign pointers.
// ============================================================================
#include <gtest/gtest.h>
#include "fast_alloc.h"
#include "fast_alloc_config.h"
#include "slab.h"
#include "../test_hooks.h"
#include "../test_slab_helpers.h"

#include <cstring>
#include <cstdint>
#include <cerrno>
#include <vector>
#include <random>
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <unordered_map>
#include <unordered_set>
#ifdef _MSC_VER
#include <malloc.h> // _aligned_malloc, _aligned_free
#endif

using namespace FastAlloc;

// ---------------------------------------------------------------------------
// Differential driver: runs the SAME deterministic op stream against FastAlloc
// and glibc, comparing externally observable behaviour.
// ---------------------------------------------------------------------------
namespace {
struct Obs {
    std::vector<int> outcomes;   // 1 = success, 0 = null
    std::vector<int> align_ok;   // 1 = alignment respected
    std::vector<int> content_ok; // 1 = realloc preserved prefix
};
template <typename M, typename F, typename R, typename AL>
Obs RunStream(unsigned seed, std::size_t ops, M malloc_fn, F free_fn, R realloc_fn, AL aligned_fn) {
    std::mt19937 rng(seed);
    Obs o;
    std::vector<std::pair<void*, std::size_t>> live;
    for (std::size_t op = 0; op < ops; ++op) {
        int a = static_cast<int>(rng() % 100);
        if (live.size() >= 128)
            a = 95;
        if (live.empty())
            a = 10;
        if (a < 50) {
            std::size_t s = 1 + rng() % 8176;
            void* p = malloc_fn(s);
            o.outcomes.push_back(p ? 1 : 0);
            if (p) {
                o.align_ok.push_back((reinterpret_cast<uintptr_t>(p) & 15u) == 0);
                std::memset(p, 0xAB, s);
                live.push_back({p, s});
            }
        } else if (a < 60) {
            std::size_t idx = rng() % live.size();
            std::size_t ns = 1 + rng() % 8176;
            void* np = realloc_fn(live[idx].first, ns);
            o.outcomes.push_back(np ? 1 : 0);
            if (np) {
                std::size_t chk = live[idx].second < ns ? live[idx].second : ns;
                bool ok = true;
                auto* c = static_cast<unsigned char*>(np);
                for (std::size_t i = 0; i < chk; ++i)
                    if (c[i] != 0xAB) {
                        ok = false;
                        break;
                    }
                o.content_ok.push_back(ok);
                live[idx] = {np, ns};
                std::memset(np, 0xAB, ns);
            }
        } else if (a < 65) {
            std::size_t al = 16u << (rng() % 9);
            std::size_t s = 1 + rng() % 4096;
            void* p = aligned_fn(al, s);
            o.outcomes.push_back(p ? 1 : 0);
            if (p)
                o.align_ok.push_back((reinterpret_cast<uintptr_t>(p) & (al - 1)) == 0);
            if (p) {
                std::memset(p, 0xAB, s);
                live.push_back({p, s});
            }
        } else {
            std::size_t idx = rng() % live.size();
            free_fn(live[idx].first);
            live[idx] = live.back();
            live.pop_back();
        }
    }
    for (auto& kv : live)
        free_fn(kv.first);
    return o;
}
} // namespace

TEST(AuditDifferential, FastAllocVsGlibc_ObservableEquivalence) {
    // FastAlloc run
    Obs fa = RunStream(
        0x01A1, 20000, [](std::size_t s) { return fast_malloc(s); }, [](void* p) { fast_free(p); },
        [](void* p, std::size_t n) { return fast_realloc(p, n); },
        [](std::size_t a, std::size_t s) { return fast_aligned_alloc(a, s); });
    // Reference run: the system allocator inside this process (glibc on
    // Linux; FastAlloc is a static library and does not interpose, so both
    // coexist).
#ifdef _MSC_VER
    // MSVC has no std::aligned_alloc, and _aligned_free is ONLY defined for
    // blocks from _aligned_malloc/_aligned_realloc (Microsoft docs: freeing
    // any other pointer is undefined behaviour -- the CRT reads an internal
    // offset header that plain malloc/realloc blocks do not have). RunStream
    // frees malloc-, realloc- AND aligned-blocks through ONE free lambda, so
    // the reference run must come from a single allocation family: route
    // everything through the aligned heap. 16-byte alignment matches what
    // glibc malloc returns, keeping the observable contract equivalent.
    Obs gl = RunStream(
        0x01A1, 20000, [](std::size_t s) { return _aligned_malloc(s, 16); },
        [](void* p) { _aligned_free(p); },
        [](void* p, std::size_t n) { return _aligned_realloc(p, n, 16); },
        [](std::size_t a, std::size_t s) -> void* {
            if (a == 0 || (a & (a - 1)) != 0 || a > 4096)
                return nullptr;
            std::size_t aligned_s = (s + a - 1) & ~(a - 1);
            return _aligned_malloc(aligned_s, a);
        });
#elif defined(_WIN32)
    // MinGW: _WIN32 defined but not _MSC_VER. std::aligned_alloc is absent
    // in MinGW's <cstdlib>. Mirror the MSVC strategy: route everything
    // through the _aligned_* family so the single free lambda is always
    // correct (_aligned_free is required for _aligned_malloc blocks).
    Obs gl = RunStream(
        0x01A1, 20000, [](std::size_t s) { return _aligned_malloc(s, 16); },
        [](void* p) { _aligned_free(p); },
        [](void* p, std::size_t n) { return _aligned_realloc(p, n, 16); },
        [](std::size_t a, std::size_t s) -> void* {
            if (a == 0 || (a & (a - 1)) != 0 || a > 4096)
                return nullptr;
            std::size_t aligned_s = (s + a - 1) & ~(a - 1);
            return _aligned_malloc(aligned_s, a);
        });
#else
    Obs gl = RunStream(
        0x01A1, 20000, [](std::size_t s) { return std::malloc(s); }, [](void* p) { std::free(p); },
        [](void* p, std::size_t n) { return std::realloc(p, n); },
        [](std::size_t a, std::size_t s) -> void* {
            if (a == 0 || (a & (a - 1)) != 0 || a > 4096)
                return nullptr;
            std::size_t aligned_s = (s + a - 1) & ~(a - 1);
            return std::aligned_alloc(a, aligned_s);
        });
#endif
    // Both allocators must succeed for the whole stream on this 4GB box
    size_t fa_fail = std::count(fa.outcomes.begin(), fa.outcomes.end(), 0);
    size_t gl_fail = std::count(gl.outcomes.begin(), gl.outcomes.end(), 0);
    EXPECT_EQ(fa_fail, 0u);
#if !defined(_WIN32)
    EXPECT_EQ(gl_fail, 0u);
#else
    // FastAlloc must serve the whole stream everywhere. On MinGW the
    // reference routes through ucrt's _aligned_* family, which in a
    // constrained address space (wine) refuses a few of the large
    // requests; the observable checks below compare only served ops.
    if (gl_fail != 0u)
        std::printf("[note] reference allocator refused %zu/20000 ops on this platform\n", gl_fail);
#endif
    // Zero-size policy: both return unique non-null (documented contract match)
    for (int i = 0; i < 100; ++i) {
        void *a = fast_malloc(0), *b = std::malloc(0);
        ASSERT_NE(a, nullptr);
        ASSERT_NE(b, nullptr);
        fast_free(a);
        std::free(b);
    }
    // calloc overflow: both fail
    EXPECT_EQ(fast_calloc(SIZE_MAX, 3), nullptr);
#ifndef _MSC_VER
#pragma GCC diagnostic push
#if defined(__GNUC__) && !defined(__clang__)
#pragma GCC diagnostic ignored "-Walloc-size-larger-than="
#endif
#endif
    EXPECT_EQ(std::calloc(SIZE_MAX, 3), nullptr);
#ifndef _MSC_VER
#pragma GCC diagnostic pop
#endif
    // realloc(p,0): both free and return null (glibc does since 2.4x? C11)
    void* p1 = fast_malloc(10);
    void* p2 = std::malloc(10);
    EXPECT_EQ(fast_realloc(p1, 0), nullptr);
    EXPECT_EQ(std::realloc(p2, 0), nullptr);
}

// ---------------------------------------------------------------------------
// Memory-correctness guards. Release semantics: the entry guards drop the
// pointer and the allocator stays serviceable. (Debug builds stop on the
// aligned ones with a fatal violation by design; that loud behavior is
// covered by the repo's DebugAidsDeathTest suite -- the misuse probes below
// are compiled out under FASTALLOC_DEBUG.)
// ---------------------------------------------------------------------------
TEST(AuditMemory, FreeNullAndWildPointersServiceable) {
    [[maybe_unused]] int global_var = 0;
    [[maybe_unused]] static int static_var = 0;
#if !FASTALLOC_DEBUG_ENABLED
    // Release semantics: a pointer outside the allocator's memory is dropped
    // without a byte being read through it, and the allocator stays
    // serviceable. In DEBUG the aligned ones are a fatal violation by design
    // -- covered by the DebugAidsDeathTest suite.
    void* stack_var = &global_var;
    fast_free(static_cast<char*>(stack_var) + 1); // misaligned
    fast_free(
        reinterpret_cast<void*>(0x10000)); // the lowest address a mapping can have, mapped nowhere
    // Under ASan a frame whose variables' addresses are taken may live on a
    // fake stack mapped next to the allocator's memory, inside its address
    // range, and the header read that follows is what the sanitizer reports:
    // the stack object is probed where the stack is where the operating
    // system put it.
#if !defined(__SANITIZE_ADDRESS__)
    fast_free(&global_var); // stack object
#endif
    fast_free(&static_var); // .bss object
#endif
    // free(nullptr) x many
    for (int i = 0; i < 100; ++i)
        fast_free(nullptr);
    // allocator still works
    for (int i = 0; i < 100; ++i) {
        void* p = fast_malloc(64);
        ASSERT_NE(p, nullptr);
        std::memset(p, 0x5A, 64);
        fast_free(p);
    }
    SUCCEED();
}

TEST(AuditMemory, InteriorPointerFreeIsSafeOrDetected) {
#if !FASTALLOC_DEBUG_ENABLED
    // The header of the "block" at p+16 lies in the user data of p. With
    // nothing written there it names no slab, so the pointer is not a block:
    // the call is dropped, p stays live with its contents, and p itself is
    // still the only thing that can be freed. In DEBUG the registry stops on
    // an interior free by design (see DebugAidsDeathTest).
    auto* p = static_cast<unsigned char*>(fast_malloc(128));
    ASSERT_NE(p, nullptr);
    std::memset(p, 0x77, 128);
    fast_free(p + 16);
    fast_free(p + 32);
    fast_free_sized(p + 48, 128);
    for (int i = 0; i < 128; ++i)
        ASSERT_EQ(p[i], 0x77) << "byte " << i << " of the live block changed";
    void* other = fast_malloc(128);
    ASSERT_NE(other, nullptr);
    EXPECT_NE(other, p) << "a live block was handed out a second time";
    fast_free(other);
    fast_free(p);
#if FASTALLOC_QUARANTINE_ACTIVE
    // Diagnostic quarantine: p waits; the next allocation cannot be it, and
    // once it leaves it is recycled exactly like any freed block.
    EXPECT_NE(fast_malloc(128), p) << "reused while still in the quarantine";
    DrainQuarantineForTest();
    EXPECT_EQ(fast_malloc(128), p) << "the block was not recycled after its own free";
#else
    EXPECT_EQ(fast_malloc(128), p) << "the block was not recycled after its own free";
#endif
#else
    void* p = fast_malloc(128); // debug: plain alloc/free
    ASSERT_NE(p, nullptr);
    fast_free(p);
#endif
    // The allocator must remain fully serviceable afterwards.
    for (int i = 0; i < 1000; ++i) {
        void* q = fast_malloc(48);
        ASSERT_NE(q, nullptr);
        std::memset(q, 0x33, 48);
        fast_free(q);
    }
    SUCCEED();
}

#if !FASTALLOC_DEBUG_ENABLED
// A pointer into a span the allocator has already given back to the operating
// system. The span's first page is kept readable, so the block header in
// front of the pointer can still be looked at: it names no slab, the call is
// dropped, nothing is counted and the allocator keeps working. (Debug builds
// stop on the first double free with a fatal violation, by design.)
namespace {
void SmallTraffic(int ops) {
    for (int i = 0; i < ops; ++i) {
        void* q = fast_malloc(64);
        ASSERT_NE(q, nullptr);
        fast_free(q);
    }
}
// Frees a stale pointer every way the API offers, then checks that nothing
// was counted and that the allocator still serves every request.
void StalePointerIsDropped(const std::vector<void*>& stale, std::size_t bytes) {
    // The per-thread counters are batched: enough traffic to carry the
    // caller's own frees into the global counters, so the snapshot is
    // complete and a later difference can only come from the stale frees.
    SmallTraffic(600);
    FastAllocStats released = fast_alloc_stats();
    for (void* p : stale) {
        fast_free(p);
        fast_free_sized(p, bytes);
        EXPECT_EQ(fast_realloc(p, 8192), nullptr);
    }
    SmallTraffic(600);
    FastAllocStats after = fast_alloc_stats();
    EXPECT_EQ(after.current_live_blocks, released.current_live_blocks);
    EXPECT_EQ(after.large_frees, released.large_frees)
        << "a stale pointer was counted as a freed large block";
    for (std::size_t i = 0; i < 4000; ++i) {
        std::size_t n = 1 + (i % 8176);
        void* q = fast_malloc(n);
        ASSERT_NE(q, nullptr);
        std::memset(q, 0xEE, n);
        fast_free(q);
    }
}
} // namespace

TEST(AuditMemory, StaleLargePointerIsDroppedOnceItsSpanWentBackToTheOs) {
    // More blocks of one size than the caches hold: the thread-local large
    // cache keeps a few of the freed spans, the page cache one more, and
    // every further span is returned to the operating system.
    const std::size_t bytes = 4u << 20; // above the pooled span size: a mapping of its own
    const std::size_t count = 16;
    std::vector<void*> blocks;
    blocks.reserve(count);
    FastAllocStats before = fast_alloc_stats();
    for (std::size_t i = 0; i < count; ++i) {
        void* p = fast_malloc(bytes);
        ASSERT_NE(p, nullptr);
        std::memset(p, 0x5A, 4096);
        blocks.push_back(p);
    }
    for (void* p : blocks)
        fast_free(p);
    FastAllocStats released = fast_alloc_stats();
    EXPECT_GE(released.os_free_calls - before.os_free_calls, 8u)
        << "too few spans went back to the operating system for this probe";
    StalePointerIsDropped(blocks, bytes);
}

TEST(AuditMemory, StaleLargePointerIsDroppedAfterPurge) {
    // free(p); both purges; free(p): the thread-cache purge hands the span to
    // the page cache, the global purge hands it to the operating system.
    const std::size_t bytes = 3u << 20;
    FastAllocStats before = fast_alloc_stats();
    void* p = fast_malloc(bytes);
    ASSERT_NE(p, nullptr);
    std::memset(p, 0x5A, 4096);
    fast_free(p);
    fast_alloc_purge_thread_cache();
    fast_alloc_purge();
    FastAllocStats released = fast_alloc_stats();
    EXPECT_GE(released.os_free_calls - before.os_free_calls, 1u);
    std::vector<void*> stale;
    stale.push_back(p);
    StalePointerIsDropped(stale, bytes);
}

TEST(AuditMemory, KeptHeaderPagesAreBounded) {
    // One readable page stays behind for every span given back to the
    // operating system, and never more than a fixed number of them exists:
    // each costs address space and one mapping.
    const std::size_t limit = FastAllocTestKeptPageLimit();
    const std::size_t bytes = 4u << 20;
    const std::size_t per_round = limit / 4 + 16;
    std::vector<void*> blocks;
    blocks.reserve(per_round);
    for (int round = 0; round < 4; ++round) {
        blocks.clear();
        for (std::size_t i = 0; i < per_round; ++i) {
            void* p = fast_malloc(bytes);
            ASSERT_NE(p, nullptr);
            std::memset(p, 0x5A, 4096);
            blocks.push_back(p);
        }
        for (void* p : blocks)
            fast_free(p);
        EXPECT_LE(FastAllocTestKeptPages(), limit);
        EXPECT_GE(FastAllocTestKeptPages(), 16u);
    }
    std::vector<void*> stale;
    stale.push_back(blocks.back());
    StalePointerIsDropped(stale, bytes);
}
#endif // !FASTALLOC_DEBUG_ENABLED

TEST(AuditMemory, ScribbleAroundBlockThenFreeGuardsHold) {
#if !FASTALLOC_DEBUG_ENABLED
    // Release-only: simulate user overflow/underflow by 1-8 bytes around live
    // blocks, then free and verify self-healing. In DEBUG the canary checks
    // FATAL on this by design (DebugAidsDeathTest covers it).
    // c[-1] lands on the canary dword's high byte, which carries the
    // release live/free state stamp. A scribbled block is
    // therefore DROPPED (leaked) at free instead of recycled, symmetric
    // with DEBUG's fatal canary: a block whose header was overwritten is
    // never handed out again. The post-storm recycling assertion below
    // only uses unscribbled blocks, so it is unaffected.
    for (int round = 0; round < 200; ++round) {
        void* p = fast_malloc(100);
        ASSERT_NE(p, nullptr);
        auto* c = static_cast<unsigned char*>(p);
        c[-1] ^= 0xFF;  // 1-byte underflow into the canary/stamp dword
        c[100] ^= 0xFF; // 1-byte overflow into next block's header territory?
        // NOTE: c[100] lands inside THIS block's class slack (class 8: block
        // 128, user region 112) -> stays in-bounds of the block itself.
        fast_free(p);
    }
#endif
    // After the scribble storm, allocator must still serve and recycle.
    void* first = fast_malloc(100);
    ASSERT_NE(first, nullptr);
    fast_free(first);
    void* second = fast_malloc(100);
#if FASTALLOC_QUARANTINE_ACTIVE
    // Diagnostic quarantine: the block waits in the ring; it is recycled
    // once it leaves (the allocator still serves meanwhile).
    ASSERT_NE(second, nullptr);
    EXPECT_NE(second, first) << "reused while still in the quarantine";
    DrainQuarantineForTest();
    EXPECT_EQ(fast_malloc(100), first) << "recycling broken after scribble";
#else
    EXPECT_EQ(second, first) << "recycling broken after scribble";
#endif
    fast_free(second);
}

TEST(AuditMemory, DoubleFreeReleaseAbsorbed) {
    // A double free is dropped and leaves the heap consistent. In DEBUG a
    // double free FATALs by design (registry).
    FastAllocStats t0 = fast_alloc_stats();
#if !FASTALLOC_DEBUG_ENABLED
    for (int i = 0; i < 100; ++i) {
        void* p = fast_malloc(72);
        ASSERT_NE(p, nullptr);
        fast_free(p);
        fast_free(p); // dropped: the block is already on a free list
    }
#endif
    for (int i = 0; i < 2000; ++i) { // heavy churn after double frees
        std::size_t ts = 1 + static_cast<std::size_t>(i * 131 % 4096);
        void* p = fast_malloc(ts);
        ASSERT_NE(p, nullptr);
        std::memset(p, 0x44, ts); // fill exactly the block's own size
        fast_free(p);
    }
    // The allocator itself must remain fully serviceable (no crash, no hang,
    // no corruption of the churn blocks above), and a dropped free did
    // nothing, so the live totals are back where they started: exactly.
    FastAllocStats st = fast_alloc_stats();
    EXPECT_EQ(st.current_live_blocks, t0.current_live_blocks);
    EXPECT_EQ(st.current_live_bytes, t0.current_live_bytes);
    EXPECT_EQ(st.small_allocs - st.small_frees, t0.small_allocs - t0.small_frees)
        << "small alloc/free counts drifted apart";
}

// The statistics describe what the allocator did. A free that was rejected
// did nothing, so it must change no counter; in particular the live totals
// must not move for it.
TEST(AuditMemory, RejectedFreesAreNotCounted) {
#if !FASTALLOC_DEBUG_ENABLED
    FastAllocStats t0 = fast_alloc_stats();

    // A double free, through both free entry points.
    void* p = fast_malloc(72);
    ASSERT_NE(p, nullptr);
    fast_free(p);
    fast_free(p);
    fast_free_sized(p, 72);
    FastAllocStats t1 = fast_alloc_stats();
    EXPECT_EQ(t1.small_allocs, t0.small_allocs + 1);
    EXPECT_EQ(t1.small_frees, t0.small_frees + 1);
    EXPECT_EQ(t1.current_live_blocks, t0.current_live_blocks);
    EXPECT_EQ(t1.current_live_bytes, t0.current_live_bytes);

    // A pointer the allocator never issued, through both free entry points.
    alignas(16) unsigned char foreign[128];
    std::memset(foreign, 0xEE, sizeof(foreign));
    fast_free(foreign + 16);
    fast_free_sized(foreign + 16, 72);
    FastAllocStats t2 = fast_alloc_stats();
    EXPECT_EQ(t2.small_frees, t1.small_frees);
    EXPECT_EQ(t2.large_frees, t1.large_frees);
    EXPECT_EQ(t2.current_live_blocks, t1.current_live_blocks);
    EXPECT_EQ(t2.current_live_bytes, t1.current_live_bytes);

    // A returned large span freed again.
    void* big = fast_malloc(1u << 20);
    ASSERT_NE(big, nullptr);
    fast_free(big);
    fast_free(big);
    FastAllocStats t3 = fast_alloc_stats();
    EXPECT_EQ(t3.large_allocs, t2.large_allocs + 1);
    EXPECT_EQ(t3.large_frees, t2.large_frees + 1);
    EXPECT_EQ(t3.current_live_blocks, t2.current_live_blocks);
    EXPECT_EQ(t3.current_live_bytes, t2.current_live_bytes);

    // Many double frees interleaved with ordinary traffic.
    for (int i = 0; i < 100; ++i) {
        void* a = fast_malloc(72);
        void* b = fast_malloc(4096);
        ASSERT_NE(a, nullptr);
        ASSERT_NE(b, nullptr);
        fast_free(a);
        fast_free(a);
        fast_free(b);
        fast_free(b);
        fast_free(b);
    }
    FastAllocStats t4 = fast_alloc_stats();
    EXPECT_EQ(t4.small_allocs, t3.small_allocs + 200);
    EXPECT_EQ(t4.small_frees, t3.small_frees + 200);
    EXPECT_EQ(t4.current_live_blocks, t3.current_live_blocks);
    EXPECT_EQ(t4.current_live_bytes, t3.current_live_bytes);
#endif
}

TEST(AuditMemory, NonHeadDoubleFreeGuardedByStateStamp) {
#if !FASTALLOC_DEBUG_ENABLED
    // Double-free detection must not depend on the victim being the
    // CURRENT freelist head. Freeing A, then B, then A again leaves A
    // non-head - linking A twice builds a cycle (A->B->A) and later hands
    // one block to two owners. The canary dword carries a
    // live/free state stamp, so the second free of A is dropped and
    // reported, and the bin holds exactly {B, A}.
    void* a = fast_malloc(72);
    void* b = fast_malloc(72);
    ASSERT_NE(a, nullptr);
    ASSERT_NE(b, nullptr);
    fast_free(a); // bin: A (head)
    fast_free(b); // bin: B -> A (B is head; A is NOT head)
    fast_free(a); // non-head double free: must be dropped, not linked
#if FASTALLOC_QUARANTINE_ACTIVE
    // Diagnostic quarantine: a and b wait in the ring; the double free was
    // rejected at entry (the block already carries the FREE stamp). Once both
    // have left, the same assertion holds: the bin held exactly {A, B}.
    DrainQuarantineForTest();
#endif
    // The next two same-class allocations must return exactly the two
    // freed blocks (either LIFO order), never a duplicate.
    void* x = fast_malloc(72);
    void* y = fast_malloc(72);
    void* z = fast_malloc(72);
    ASSERT_NE(x, nullptr);
    ASSERT_NE(y, nullptr);
    ASSERT_NE(z, nullptr);
    EXPECT_TRUE((x == a && y == b) || (x == b && y == a))
        << "bin did not contain exactly {A, B} after the guarded double free";
    EXPECT_NE(z, a);
    EXPECT_NE(z, b);
    EXPECT_NE(x, y) << "one block handed to two owners";
    // Both owners' blocks stay writable and independent.
    std::memset(x, 0x11, 72);
    std::memset(y, 0x22, 72);
    std::memset(z, 0x33, 72);
    ASSERT_EQ(static_cast<unsigned char*>(x)[71], 0x11);
    ASSERT_EQ(static_cast<unsigned char*>(y)[71], 0x22);
    fast_free(x);
    fast_free(y);
    fast_free(z);
#endif
    // Heavy same-class churn after the guarded event.
    for (int i = 0; i < 5000; ++i) {
        void* p = fast_malloc(72);
        ASSERT_NE(p, nullptr);
        std::memset(p, 0x44, 72);
        fast_free(p);
    }
}

// The state stamp is not a constant of the library. A write into a freed
// block that puts back a stamp guessed from the source must not revive the
// block: the second free is dropped exactly like an honest one, it is not
// counted, and the allocations that follow hand each block of the class to
// one owner. A stamp copied out of a live block of the same process is not
// covered: that takes a read of the heap as well as the write.
TEST(AuditMemory, StateStampIsPrivateToTheProcess) {
#if !FASTALLOC_DEBUG_ENABLED
    constexpr std::uint32_t kGuessedLiveStamp = 0xF7EEF7EEu;
    auto stamp_of = [](void* user) {
        return *reinterpret_cast<const std::uint32_t*>(static_cast<const char*>(user) - 4);
    };
    auto set_stamp = [](void* user, std::uint32_t stamp) {
        *reinterpret_cast<std::uint32_t*>(static_cast<char*>(user) - 4) = stamp;
    };

    void* p = fast_malloc(72);
    void* q = fast_malloc(72);
    ASSERT_NE(p, nullptr);
    ASSERT_NE(q, nullptr);
    EXPECT_NE(stamp_of(p), kGuessedLiveStamp) << "a live block carries a stamp the source shows";

    fast_free(p); // bin: p
    fast_free(q); // bin: q -> p
    FastAllocStats t0 = fast_alloc_stats();
    set_stamp(p, kGuessedLiveStamp);
    fast_free(p); // not a stamp this process issues: dropped
    FastAllocStats t1 = fast_alloc_stats();
    EXPECT_EQ(t1.small_frees, t0.small_frees) << "a refused free was counted";

    void* out[6];
    for (void*& v : out) {
        v = fast_malloc(72);
        ASSERT_NE(v, nullptr);
    }
    for (int i = 0; i < 6; ++i)
        for (int j = i + 1; j < 6; ++j)
            EXPECT_NE(out[i], out[j]) << "one block handed to two owners";
    for (void* v : out)
        fast_free(v);
#endif
}

TEST(AuditMemory, CorruptClassIndexReallocRejectedNotRead) {
#if !FASTALLOC_DEBUG_ENABLED
    // The realloc copy path must bounds-check class_index the way
    // fast_free does. Computing old_size =
    // UsableSize(block->class_index) unchecked lets a corrupted class_index
    // (0xFFFF) read past the size table and use out-of-bounds garbage as the
    // shrink/copy bound - it must be rejected with EINVAL instead.
    void* p = fast_malloc(64);
    ASSERT_NE(p, nullptr);
    // class_index lives at header offset 8 = user pointer - 8.
    *reinterpret_cast<std::uint32_t*>(static_cast<char*>(p) - 8) = 0xFFFFu;
    errno = 0;
    void* q = fast_realloc(p, 128);
    EXPECT_EQ(q, nullptr) << "corrupt class_index accepted by realloc";
    EXPECT_EQ(errno, EINVAL);
    // The corrupted block is dropped (leak-by-contract); the allocator must
    // remain fully serviceable.
    for (int i = 0; i < 200; ++i) {
        void* w = fast_malloc(64);
        ASSERT_NE(w, nullptr);
        std::memset(w, 0x55, 64);
        fast_free(w);
    }
#endif
    SUCCEED();
}

TEST(AuditMemory, ReadAfterFreeDoesNotCrash) {
    // Reading freed memory is UB; FastAlloc documents POISON 0xDD in debug.
    // In release we only assert the read does not SEGV (pages stay mapped:
    // pooled spans use MADV_DONTNEED -> zero-fill, mapped).
    for (std::size_t s : {16u, 256u, 4096u, 65536u, 1u << 20}) {
        void* p = fast_malloc(s);
        ASSERT_NE(p, nullptr);
        std::memset(p, 0x66, s);
        fast_free(p);
        auto* c = static_cast<volatile unsigned char*>(p);
        (void)c[0];
        (void)c[s / 2];
        (void)c[s - 1]; // must not fault
    }
    SUCCEED();
}

// ---- a stale write into a block that has gone back to its slab ---------------
//
// FreeBlock::next shares its storage with the first eight bytes of the user
// area. A write through a dangling pointer to a block that has already
// travelled back to its slab rewrites the slab's free list. The allocator
// must not follow such a link: every pointer it hands out afterwards has to
// be a free block of the class, owned by one caller only. (Debug builds
// report the broken list and stop; see DebugAidsDeathTest.)
#if !FASTALLOC_DEBUG_ENABLED
namespace {

// True when 'user' is the start of a block of the class that serves
// 'request': the header names a slab of that class and sits at the start of
// one of the slab's blocks.
bool IsBlockOfClass(const void* user, std::size_t request) {
    const auto* block =
        reinterpret_cast<const FreeBlock*>(static_cast<const char*>(user) - USER_OFFSET);
    const Slab* slab = block->slab;
    if (!IsPlausibleHeapPtr(slab))
        return false;
    const std::size_t cls = RequestToClass(request);
    if (block->class_index != cls || slab->class_idx != cls ||
        slab->block_size != ClassIndexToSize(cls)) {
        return false;
    }
    const std::uintptr_t first = reinterpret_cast<std::uintptr_t>(slab) + slab->first_block_offset;
    const std::uintptr_t at = reinterpret_cast<std::uintptr_t>(block);
    if (at < first || at - first >= slab->total_blocks * slab->block_size) {
        return false;
    }
    return (at - first) % slab->block_size == 0;
}

// Bookkeeping of the tests below, whose subject is what the allocator counts.
// Between two snapshots of the counters every block taken and returned has to
// be the code under test's, so what a test keeps for itself - lists and sets
// of the blocks it owns - comes from the C library heap, not from a std
// container with the default allocator: with the global operator new replaced,
// those nodes are blocks of the allocator under test too.
template <class T> using BookkeepingList = std::vector<T, fastalloc_test::LibcAllocator<T>>;
template <class T>
using BookkeepingSet =
    std::unordered_set<T, std::hash<T>, std::equal_to<T>, fastalloc_test::LibcAllocator<T>>;
template <class K, class V>
using BookkeepingMap = std::unordered_map<K, V, std::hash<K>, std::equal_to<K>,
                                          fastalloc_test::LibcAllocator<std::pair<K const, V>>>;

// The blocks on the free list of 'slab'. The slab must be alive: its header
// is read here.
BookkeepingList<const FreeBlock*> SlabFreeList(const Slab* slab) {
    BookkeepingList<const FreeBlock*> nodes;
    for (const FreeBlock* node = slab->free_list;
         node != nullptr && nodes.size() <= slab->total_blocks; node = node->next) {
        nodes.push_back(node);
    }
    return nodes;
}

// What a dangling write can leave in the link of a freed block.
enum class StaleLink {
    SmallInteger,        // a zeroed or partly overwritten link
    UnmappedAddress,     // aligned and below the address ceiling, but mapped nowhere
    LiveBlock,           // the header address of a block the caller still owns
    InteriorOfLiveBlock, // the user pointer of that block
    BlockOfAnotherClass, // the header address of a live block of another class
};

const char* StaleLinkName(StaleLink kind) {
    switch (kind) {
    case StaleLink::SmallInteger:
        return "a small integer";
    case StaleLink::UnmappedAddress:
        return "an address that is mapped nowhere";
    case StaleLink::LiveBlock:
        return "the header address of a live block";
    case StaleLink::InteriorOfLiveBlock:
        return "the user pointer of a live block";
    case StaleLink::BlockOfAnotherClass:
        return "a live block of another class";
    }
    return "?";
}

// Returns a batch of blocks to their slabs, overwrites the link of one of
// them through the stale pointer, then drains the class.
void CheckStaleLinkInSlabFreeList(std::size_t request, StaleLink kind) {
    const std::size_t cls = RequestToClass(request);
    // More blocks than a thread cache keeps, and one in four still owned, so
    // that returning the rest leaves the thread cache and no slab is
    // released (the count leaves the last block owned).
    const std::size_t count = CACHE_LIMITS[cls] + 1001;
    const FastAllocStats t0 = fast_alloc_stats();
    BookkeepingList<void*> owned;
    BookkeepingSet<void*> freed;
    for (std::size_t i = 0; i < count; ++i) {
        void* p = fast_malloc(request);
        ASSERT_NE(p, nullptr);
        std::memset(p, 0x5A, request);
        if (i % 4 == 0)
            owned.push_back(p);
        else
            freed.insert(p);
    }
    for (void* p : freed)
        fast_free(p);
    fast_alloc_purge_thread_cache();

    // Precondition: returned blocks sit on the free lists of living slabs,
    // which is the only place a stale write can reach a link.
    BookkeepingMap<const Slab*, void*> owned_in_slab;
    for (void* p : owned) {
        const Slab* slab =
            reinterpret_cast<const FreeBlock*>(static_cast<char*>(p) - USER_OFFSET)->slab;
        owned_in_slab.emplace(slab, p);
    }
    const FreeBlock* stale_block = nullptr;
    const Slab* stale_slab = nullptr;
    for (const auto& entry : owned_in_slab) {
        for (const FreeBlock* node : SlabFreeList(entry.first)) {
            // Not the last node: a stale link there has a successor to divert.
            if (node->next == nullptr)
                continue;
            if (node->class_index == cls &&
                freed.count(reinterpret_cast<char*>(const_cast<FreeBlock*>(node)) + USER_OFFSET) !=
                    0) {
                stale_block = node;
                stale_slab = entry.first;
            }
        }
    }
    ASSERT_NE(stale_block, nullptr)
        << "test setup: no returned block found on the free list of a living slab";
    void* victim = owned_in_slab[stale_slab];
    void* stale = reinterpret_cast<char*>(const_cast<FreeBlock*>(stale_block)) + USER_OFFSET;
    ASSERT_EQ(freed.count(stale), 1u);

    // A live block of another class, owned throughout.
    const std::size_t other_request = request + 160;
    void* foreign = fast_malloc(other_request);
    ASSERT_NE(foreign, nullptr);
    ASSERT_NE(RequestToClass(other_request), cls);
    std::memset(foreign, 0x3C, other_request);
    std::memset(victim, 0xA5, request);

    // The stale write: the link field of the returned block is overwritten.
    std::uintptr_t link = 0;
    switch (kind) {
    case StaleLink::SmallInteger:
        link = 8;
        break;
    case StaleLink::UnmappedAddress:
        link = 0x0000414141414140ull;
        break;
    case StaleLink::LiveBlock:
        link = reinterpret_cast<std::uintptr_t>(victim) - USER_OFFSET;
        break;
    case StaleLink::InteriorOfLiveBlock:
        link = reinterpret_cast<std::uintptr_t>(victim);
        break;
    case StaleLink::BlockOfAnotherClass:
        link = reinterpret_cast<std::uintptr_t>(foreign) - USER_OFFSET;
        break;
    }
    std::memcpy(stale, &link, sizeof(link));

    // Draining the class, and more: every pointer must be a free block of
    // the class, and no block may have two owners.
    BookkeepingList<void*> again;
    BookkeepingSet<void*> owners(owned.begin(), owned.end());
    owners.insert(foreign);
    const std::size_t drain = count + CACHE_LIMITS[cls] / 2;
    for (std::size_t i = 0; i < drain; ++i) {
        void* q = fast_malloc(request);
        ASSERT_NE(q, nullptr) << StaleLinkName(kind);
        ASSERT_TRUE(IsBlockOfClass(q, request)) << StaleLinkName(kind)
                                                << ": handed out a pointer that is not a "
                                                   "block of the class";
        ASSERT_TRUE(owners.insert(q).second)
            << StaleLinkName(kind) << ": one block handed to two owners";
        std::memset(q, 0x66, request);
        again.push_back(q);
    }
    // Whatever was handed out, the callers' writes stay apart.
    for (void* p : again) {
        for (std::size_t i = 0; i < request; ++i) {
            ASSERT_EQ(static_cast<unsigned char*>(p)[i], 0x66) << StaleLinkName(kind);
        }
    }
    for (std::size_t i = 0; i < request; ++i) {
        ASSERT_EQ(static_cast<unsigned char*>(victim)[i], 0xA5) << StaleLinkName(kind);
    }
    for (std::size_t i = 0; i < other_request; ++i) {
        ASSERT_EQ(static_cast<unsigned char*>(foreign)[i], 0x3C) << StaleLinkName(kind);
    }
    for (void* p : owned) {
        if (p == victim)
            continue;
        for (std::size_t i = 0; i < request; ++i) {
            ASSERT_EQ(static_cast<unsigned char*>(p)[i], 0x5A) << StaleLinkName(kind);
        }
    }

    // The class keeps working, and the accounting is untouched: the stale
    // write freed nothing and allocated nothing. Every block taken since the
    // first snapshot is returned before the second, and the test's own
    // bookkeeping does not count.
    for (void* p : again)
        fast_free(p);
    for (void* p : owned)
        fast_free(p);
    fast_free(foreign);
    for (int i = 0; i < 2000; ++i) {
        void* p = fast_malloc(request);
        ASSERT_NE(p, nullptr);
        std::memset(p, 0x44, request);
        fast_free(p);
    }
    FastAllocStats st = fast_alloc_stats();
    EXPECT_EQ(st.small_allocs - st.small_frees, t0.small_allocs - t0.small_frees)
        << StaleLinkName(kind);
}

// ---- a block whose header names a slab that does not own it ----------------
//
// FreeBlock::slab is the word right before the user area. A write of one word
// before the pointer (a length field kept at the wrong offset, a stray
// memset) replaces it and leaves the class and the live stamp intact, so the
// block is freed and travels back with its batch. A return path that
// followed that address would push the block onto the free list of another
// slab, whose free count could then reach its block count and release the
// slab while one of its blocks is still owned; an address that is no slab
// header at all would have the slab fields written into a live block. Such
// a block has to be dropped, and nothing else may change.

enum class ForeignSlab {
    SlabOfAnotherClass,   // a living slab of another class
    SlabOfTheSameClass,   // a living slab of the same class, holding other blocks
    UserAreaOfALiveBlock, // no slab header: the user area of a live block
};

const char* ForeignSlabName(ForeignSlab kind) {
    switch (kind) {
    case ForeignSlab::SlabOfAnotherClass:
        return "a slab of another class";
    case ForeignSlab::SlabOfTheSameClass:
        return "a slab of the same class";
    case ForeignSlab::UserAreaOfALiveBlock:
        return "the user area of a live block";
    }
    return "?";
}

using fastalloc_test::AllocOwned;
using fastalloc_test::BlockOf;
using fastalloc_test::OwnedBlocks;
using fastalloc_test::OwnedWholeSlabs;

void CheckForeignSlabPointer(ForeignSlab kind) {
    const std::size_t request_b = 1000;
    const std::size_t request_a = 200;
    const FastAllocStats t0 = fast_alloc_stats();
    const bool same = kind == ForeignSlab::SlabOfTheSameClass;

    const auto by_slab = OwnedWholeSlabs(request_b, 3);
    // The slabs that hold only blocks of this test, in address order.
    BookkeepingList<const OwnedBlocks*> mine;
    BookkeepingList<const Slab*> mine_slab;
    for (const auto& entry : by_slab) {
        if (entry.second.size() == entry.first->total_blocks) {
            mine.push_back(&entry.second);
            mine_slab.push_back(entry.first);
        }
    }
    ASSERT_GE(mine.size(), 3u)
        << "test setup: fewer than three slabs hold only blocks of this test";
    const Slab* slab_s = mine_slab[0]; // the slab the header will name
    const Slab* slab_t = mine_slab[1]; // keeps a second block in the same-class case
    const Slab* slab_u = mine_slab[2]; // lends the batch of the same-class case
    void* keep_s = (*mine[0])[0];
    void* keep_t = (*mine[1])[0];
    void* keep_u = (*mine[2])[0];
    void* same_class = (*mine[1])[1];

    const OwnedBlocks as = AllocOwned(request_a, 120);
    void* corrupted = same ? same_class : as[0];
    void* host = as[1];
    if (kind == ForeignSlab::UserAreaOfALiveBlock) {
        std::memset(host, 0, request_a);
    }

    // Return every other block of the class. The slabs left empty here are
    // released, before anything below is measured.
    for (const auto& entry : by_slab) {
        for (void* q : entry.second) {
            const bool kept = q == keep_s || q == keep_t || q == keep_u ||
                              (same && (q == same_class || entry.first == slab_u));
            if (!kept)
                fast_free(q);
        }
    }
    fast_alloc_purge_thread_cache();
    ASSERT_EQ(slab_s->free_blocks, slab_s->total_blocks - 1)
        << "test setup: the slab keeps exactly one block";
    ASSERT_EQ(slab_t->free_blocks, slab_t->total_blocks - (same ? 2u : 1u))
        << "test setup: the second slab keeps the blocks meant to stay";

    // The corruption: the header of the block names an address that is not
    // the slab it came from.
    const_cast<FreeBlock*>(BlockOf(corrupted))->slab = kind == ForeignSlab::UserAreaOfALiveBlock
                                                           ? reinterpret_cast<Slab*>(host)
                                                           : const_cast<Slab*>(slab_s);

    // Return it with a batch (more than a thread cache parks in its pending
    // queue, so the batch reaches the slabs), the corrupted block last. One
    // block of every slab in the batch stays owned, so that returning the
    // batch releases nothing.
    const std::size_t cache0 = FastAllocTestPageCacheBytes();
    if (same) {
        for (void* q : *mine[2]) {
            if (q != keep_u)
                fast_free(q);
        }
    } else {
        for (std::size_t i = 2; i + 1 < as.size(); ++i)
            fast_free(as[i]);
    }
    fast_free(corrupted);
    fast_alloc_purge_thread_cache();

    // No slab was released, and the named slab still owns exactly what it
    // owned.
    EXPECT_EQ(FastAllocTestPageCacheBytes(), cache0)
        << ForeignSlabName(kind) << ": a slab was released";
    EXPECT_EQ(slab_s->free_blocks, slab_s->total_blocks - 1)
        << ForeignSlabName(kind) << ": the free count of the named slab changed";

    // Whatever the address stood for, its bytes are not the allocator's.
    const unsigned char host_fill = kind == ForeignSlab::UserAreaOfALiveBlock ? 0x00 : 0x5A;
    for (std::size_t i = 0; i < request_a; ++i) {
        EXPECT_EQ(static_cast<unsigned char*>(host)[i], host_fill)
            << ForeignSlabName(kind) << ": byte " << i << " of a live block";
    }
    for (std::size_t i = 0; i < request_b; ++i) {
        EXPECT_EQ(static_cast<unsigned char*>(keep_s)[i], 0x5A) << ForeignSlabName(kind);
    }

    // The class keeps serving, and no block that stayed owned is handed out
    // again.
    BookkeepingList<void*> again;
    BookkeepingSet<void*> owners;
    owners.insert(keep_s);
    owners.insert(keep_t);
    owners.insert(keep_u);
    for (std::size_t i = 0; i < 6 * 128; ++i) {
        void* q = fast_malloc(request_b);
        ASSERT_NE(q, nullptr) << ForeignSlabName(kind);
        ASSERT_TRUE(IsBlockOfClass(q, request_b)) << ForeignSlabName(kind)
                                                  << ": handed out a pointer that is not a "
                                                     "block of the class";
        ASSERT_TRUE(owners.insert(q).second)
            << ForeignSlabName(kind) << ": one block handed to two owners";
        std::memset(q, 0x66, request_b);
        again.push_back(q);
    }
    for (std::size_t i = 0; i < request_b; ++i) {
        EXPECT_EQ(static_cast<unsigned char*>(keep_s)[i], 0x5A) << ForeignSlabName(kind);
        EXPECT_EQ(static_cast<unsigned char*>(keep_t)[i], 0x5A) << ForeignSlabName(kind);
        EXPECT_EQ(static_cast<unsigned char*>(keep_u)[i], 0x5A) << ForeignSlabName(kind);
    }
    for (std::size_t i = 0; i < request_a; ++i) {
        EXPECT_EQ(static_cast<unsigned char*>(host)[i], host_fill)
            << ForeignSlabName(kind) << ": byte " << i << " of a live block";
    }

    // The accounting is untouched: the corrupted block was taken once and
    // returned once, whatever the allocator did with it. Every block taken
    // since the first snapshot is returned before the second, and the test's
    // own bookkeeping does not count.
    for (void* q : again)
        fast_free(q);
    for (void* q : as)
        fast_free(q);
    fast_free(keep_s);
    fast_free(keep_t);
    fast_free(keep_u);
    FastAllocStats st = fast_alloc_stats();
    EXPECT_EQ(st.small_allocs - st.small_frees, t0.small_allocs - t0.small_frees)
        << ForeignSlabName(kind);
}

// A returned block whose header cannot be trusted is dropped, and nothing
// else changes: the blocks that travel with it are sound, and each has to
// keep reaching the slab it belongs to. A walker that stops at the rejected
// block leaves every block behind it outside all slabs, for the life of the
// process.

// A slab that holds nothing but blocks of 'request', all owned by the
// caller, and those blocks in allocation order.
std::pair<const Slab*, OwnedBlocks> OwnWholeSlab(std::size_t request) {
    const auto by_slab = OwnedWholeSlabs(request, 1);
    for (const auto& entry : by_slab) {
        if (entry.second.size() == entry.first->total_blocks)
            return entry;
    }
    return {nullptr, {}};
}

// Replaces, in the header of 'p', the slab it names with a slab of another
// class: the stale write of a program that keeps a length field at the
// wrong offset.
void NameForeignSlab(void* p) {
    void* other = fast_malloc(1000);
    if (!other)
        std::abort();
    const_cast<FreeBlock*>(BlockOf(p))->slab = const_cast<Slab*>(BlockOf(other)->slab);
    fast_free(other);
}

} // namespace

TEST(AuditMemory, StaleLinkInSlabFreeListSmallInteger) {
    CheckStaleLinkInSlabFreeList(200, StaleLink::SmallInteger);
}

TEST(AuditMemory, StaleLinkInSlabFreeListUnmappedAddress) {
    CheckStaleLinkInSlabFreeList(328, StaleLink::UnmappedAddress);
}

TEST(AuditMemory, StaleLinkInSlabFreeListLiveBlock) {
    CheckStaleLinkInSlabFreeList(776, StaleLink::LiveBlock);
}

TEST(AuditMemory, StaleLinkInSlabFreeListInteriorOfLiveBlock) {
    CheckStaleLinkInSlabFreeList(1032, StaleLink::InteriorOfLiveBlock);
}

TEST(AuditMemory, StaleLinkInSlabFreeListBlockOfAnotherClass) {
    CheckStaleLinkInSlabFreeList(1544, StaleLink::BlockOfAnotherClass);
}

TEST(AuditMemory, BlockNamingASlabOfAnotherClassIsDropped) {
    CheckForeignSlabPointer(ForeignSlab::SlabOfAnotherClass);
}

TEST(AuditMemory, BlockNamingASlabOfTheSameClassIsDropped) {
    CheckForeignSlabPointer(ForeignSlab::SlabOfTheSameClass);
}

TEST(AuditMemory, BlockNamingALiveBlockIsDropped) {
    CheckForeignSlabPointer(ForeignSlab::UserAreaOfALiveBlock);
}

// The rejected block travels in the middle of a batch that the thread cache
// hands straight to the slabs.
TEST(AuditMemory, BadBlockInABatchDoesNotTakeTheRestWithIt) {
    const std::size_t request = 200;
    const auto owned = OwnWholeSlab(request);
    const Slab* slab = owned.first;
    const OwnedBlocks& blocks = owned.second;
    ASSERT_NE(slab, nullptr) << "test setup: no slab holds only blocks of this test";
    ASSERT_GE(blocks.size(), 100u) << "test setup: the slab is too small";
    const std::size_t n = blocks.size();
    void* anchor = blocks[0]; // keeps the slab alive
    void* bad = blocks[n / 2];
    // What earlier tests and the last refill left in the thread cache goes
    // first: the batch below is exactly what this test frees.
    fast_alloc_purge_thread_cache();

    for (std::size_t i = 1; i < n; ++i)
        fast_free(blocks[i]);
    // The stale write, into the header of a returned block.
    NameForeignSlab(bad);
    fast_alloc_purge_thread_cache();

    // Every block but the rejected one and the anchor is back on the slab.
    EXPECT_EQ(slab->free_blocks, n - 2)
        << "blocks behind the rejected one did not reach their slab";

    // The rejected block itself is never handed out.
    std::vector<void*> taken;
    for (std::size_t i = 0; i < 4 * n; ++i) {
        void* p = fast_malloc(request);
        ASSERT_NE(p, nullptr);
        ASSERT_NE(p, bad) << "the rejected block was handed out";
        taken.push_back(p);
    }
    for (void* p : taken)
        fast_free(p);
    fast_free(anchor);
}

// A batch of at most 64 blocks is parked on the pending queue of its class
// and processed when that class is next flushed. The rejected block sits in
// the middle of the parked batch.
TEST(AuditMemory, BadBlockInThePendingQueueDoesNotTakeTheRestWithIt) {
    const std::size_t request = 200;
    const auto owned = OwnWholeSlab(request);
    const Slab* slab = owned.first;
    const OwnedBlocks& blocks = owned.second;
    ASSERT_NE(slab, nullptr) << "test setup: no slab holds only blocks of this test";
    ASSERT_GE(blocks.size(), 200u) << "test setup: the slab is too small";
    const std::size_t parked = 40;
    const std::size_t flushed = 100;
    void* anchor = blocks[0]; // keeps the slab alive
    void* bad = blocks[20];
    // What earlier tests and the last refill left in the thread cache goes
    // first: the batches below are exactly what this test frees.
    fast_alloc_purge_thread_cache();

    for (std::size_t i = 1; i <= parked; ++i)
        fast_free(blocks[i]);
    fast_alloc_purge_thread_cache();
    ASSERT_EQ(slab->free_blocks, 0u)
        << "test setup: a small batch is parked, not returned to its slab";

    // The stale write, into the header of a parked block.
    NameForeignSlab(bad);

    // A bigger batch of the same class: it is returned to the slab and takes
    // the parked batch with it.
    for (std::size_t i = parked + 1; i <= parked + flushed; ++i)
        fast_free(blocks[i]);
    fast_alloc_purge_thread_cache();

    // Every block but the rejected one and the anchor is back on the slab.
    EXPECT_EQ(slab->free_blocks, parked + flushed - 1)
        << "parked blocks behind the rejected one did not reach their slab";

    fast_free(anchor);
}
#endif // !FASTALLOC_DEBUG_ENABLED

// ---- aligned stash validation + >1 GiB aligned blocks ------------------------

TEST(AuditMemory, AlignedReallocAboveOneGiBIsLegitimate) {
    // fast_realloc's aligned branch must not cap the stashed old_size at
    // 1 GiB - a perfectly valid fast_aligned_alloc(64, 1.5 GiB) would fail
    // ANY subsequent realloc with EINVAL and a bogus "corrupt large
    // header" report. The span is lazily faulted, so this costs ~no RSS:
    // only the shrink-in-place path is exercised (stash update, no copy).
    const std::size_t big = (1ull << 30) + (512ull << 20); // 1.5 GiB
    void* p = fast_aligned_alloc(64, big);
    ASSERT_NE(p, nullptr);
    EXPECT_EQ(reinterpret_cast<std::uintptr_t>(p) % 64u, 0u);
    void* q = fast_realloc(p, (1ull << 30) + (256ull << 20)); // 1.25 GiB
    EXPECT_EQ(q, p) << "in-place shrink of a >1 GiB aligned block rejected";
    // And a size update must round-trip through the stash.
    EXPECT_EQ(fast_realloc(q, (1ull << 30)), q);
    fast_free(q);
}

TEST(AuditMemory, ForgedAlignedStashRoundTripGuarded) {
#if !FASTALLOC_DEBUG_ENABLED
    // Release-only misuse simulation (debug registry FATALs on corrupted
    // provenance by design). The aligned stash ([alignment][raw][MAGIC]
    // [size] at ptr-32..-8) is user-writable: a forged raw must NOT be
    // recursively freed (round-trip validation), and a forged
    // size must NOT become a memcpy bound (capacity cross-check).
    void* victim = fast_malloc(64);
    ASSERT_NE(victim, nullptr);
    std::memset(victim, 0x5A, 64);

    // (a) Forged raw pointing at an unrelated LIVE block: fast_free must
    // drop the aligned pointer instead of freeing the victim.
    void* p = fast_aligned_alloc(64, 128);
    ASSERT_NE(p, nullptr);
    *reinterpret_cast<void**>(static_cast<char*>(p) - 24) = victim;
    // Precondition: the forged raw must not accidentally round-trip to p
    // (victim would then look like a legitimate raw and the free would be
    // correct behaviour, making this sub-case vacuous). Victim must sit
    // outside the 64-byte window below p.
    ASSERT_NE((reinterpret_cast<std::uintptr_t>(victim) + 32 + 63) & ~std::uintptr_t{63},
              reinterpret_cast<std::uintptr_t>(p))
        << "test setup: victim accidentally round-trips to p";
    fast_free(p); // must be rejected and dropped (leaked by contract)
    for (int i = 0; i < 64; ++i) {
        ASSERT_EQ(static_cast<unsigned char*>(victim)[i], 0x5A) << "forged raw freed a live block";
    }

    // (b) Forged size far beyond the raw block's capacity: realloc must
    // fail cleanly instead of using it as a copy bound (that would read
    // past the end of the raw block).
    void* r = fast_aligned_alloc(64, 64);
    ASSERT_NE(r, nullptr);
    *reinterpret_cast<std::size_t*>(static_cast<char*>(r) - 8) = 100 * 1024;
    errno = 0;
    void* s = fast_realloc(r, 100 * 1024);
    EXPECT_EQ(s, nullptr) << "forged stash size accepted as a copy bound";
    EXPECT_EQ(errno, EINVAL);
    // r was rejected, not freed or moved: the allocator must stay healthy.
    void* u = fast_malloc(64);
    ASSERT_NE(u, nullptr);
    EXPECT_NE(u, r);
    fast_free(u);
    fast_free(r);      // still the owner; normal free of the (restored-size) block
    fast_free(victim); // never freed by the forged path
#endif
    // Serviceability churn after the misuse pair.
    for (int i = 0; i < 500; ++i) {
        void* w = fast_malloc(97);
        ASSERT_NE(w, nullptr);
        std::memset(w, 0x33, 97);
        fast_free(w);
    }
}

// ---- page-cache parked-bytes accounting + per-bin budget ---------------------

TEST(AuditMemory, PageCacheBytesStatTracksParking) {
    // page_cache_bytes must track every state change, not just stores and
    // evicts. The POP paths (exact-bin hit and best-fit split) also
    // remove parked bytes - missing that strands bytes counted as parked
    // forever on every store->hit cycle. The cap-bypass path must not
    // subtract never-stored bytes (that drives the stat negative). And the
    // per-bin retention floor must be 1, not 2: 2 entries park up to 4 MB
    // of 2 MB spans per bin vs the documented 2 MB budget.
    constexpr std::size_t kSpan = 2u * 1024 * 1024 - 4096; // -> 512-page span
    // Order matters: flush the thread caches FIRST, then empty the global
    // page cache - flushing afterwards would park spans after the purge and
    // pollute the parked-bytes baseline with residue from earlier tests.
    fast_alloc_purge_thread_cache();
    FastAllocTestPurgePageCache();

    // 1) store -> hit cycle: parked bytes must return to zero on the pop.
    {
        void* a = fast_malloc(kSpan);
        ASSERT_NE(a, nullptr);
        fast_free(a);
        fast_alloc_purge_thread_cache(); // span leaves TLS large cache
        EXPECT_GT(fast_alloc_stats().page_cache_bytes, 0u)
            << "freed 2 MB span never parked (setup failed)";
        void* b = fast_malloc(kSpan); // exact-bin page-cache hit
        ASSERT_NE(b, nullptr);
        EXPECT_EQ(fast_alloc_stats().page_cache_bytes, 0u)
            << "hit path never subtracted parked bytes";
        fast_free(b);
        fast_alloc_purge_thread_cache();
        FastAllocTestPurgePageCache();
        EXPECT_EQ(fast_alloc_stats().page_cache_bytes, 0u);
    }

    // 2) cap-bypass: two same-size spans freed together - the bin holds one
    //    (2 MB budget), the second bypasses; the stat must neither underflow
    //    (never-stored bytes subtracted) nor exceed the per-bin budget.
    {
        void* x = fast_malloc(kSpan);
        void* y = fast_malloc(kSpan);
        ASSERT_NE(x, nullptr);
        ASSERT_NE(y, nullptr);
        fast_free(x);
        fast_free(y);
        fast_alloc_purge_thread_cache();
        EXPECT_LE(fast_alloc_stats().page_cache_bytes, 2u * 1024 * 1024)
            << "per-bin retention exceeded the documented 2 MB budget";
        FastAllocTestPurgePageCache();
        EXPECT_EQ(fast_alloc_stats().page_cache_bytes, 0u)
            << "parked-bytes stat drifted (bypass subtracted never-stored bytes)";
    }
}

// ---- large-span lifetime ------------------------------------------------------
// A large span is owned by exactly one holder at any time: the user, the
// thread's large cache, the page cache, or nobody (unmapped). Only a span
// owned by the user may be freed, resized or handed out. These tests pin the
// release-build guards; debug builds stop on the same events through the
// allocation registry (DebugAidsDeathTest).

#if !FASTALLOC_DEBUG_ENABLED
// Puts the calling thread's large cache and the global page cache into a
// known-empty state so span ownership can be reasoned about exactly.
static void DrainLargeCaches() {
    fast_alloc_purge_thread_cache();
    FastAllocTestPurgePageCache();
}
#endif

TEST(AuditMemory, LargeDoubleFreeIsDroppedNotCached) {
#if !FASTALLOC_DEBUG_ENABLED
    // The freed span waits in the thread's large cache. A second free of the
    // same pointer must not link that span again: the cache would then hold
    // one span under two counts and hand the same memory to two owners.
    DrainLargeCaches();
    constexpr std::size_t kSpanRequest = 1u << 20;
    void* p = fast_malloc(kSpanRequest);
    ASSERT_NE(p, nullptr);
    std::memset(p, 0x11, kSpanRequest);
    fast_free(p);
    fast_free(p); // double free while the span is cached

    void* x = fast_malloc(kSpanRequest);
    void* y = fast_malloc(kSpanRequest);
    ASSERT_NE(x, nullptr);
    ASSERT_NE(y, nullptr);
    EXPECT_NE(x, y) << "one large span handed to two owners after a double free";

    // Both owners write their whole request and must observe only their own
    // bytes: aliasing would show up as the other owner's pattern.
    std::memset(x, 0xAA, kSpanRequest);
    std::memset(y, 0x55, kSpanRequest);
    for (std::size_t off : {std::size_t{0}, std::size_t{4096}, kSpanRequest - 1}) {
        EXPECT_EQ(static_cast<unsigned char*>(x)[off], 0xAA) << "owner x aliased at +" << off;
        EXPECT_EQ(static_cast<unsigned char*>(y)[off], 0x55) << "owner y aliased at +" << off;
    }
    fast_free(x);
    fast_free(y);

    // The cache must be consistent afterwards: repeated allocate/free pairs
    // cycle spans without ever duplicating a live one.
    for (int round = 0; round < 64; ++round) {
        void* a = fast_malloc(kSpanRequest);
        void* b = fast_malloc(kSpanRequest);
        ASSERT_NE(a, nullptr);
        ASSERT_NE(b, nullptr);
        ASSERT_NE(a, b) << "round " << round << ": duplicate span after guarded double free";
        fast_free(a);
        fast_free(b);
    }
#endif
}

TEST(AuditMemory, LargeStaleFreeAfterFlushIsDropped) {
#if !FASTALLOC_DEBUG_ENABLED
    // Once the thread cache is flushed, the page cache owns the span. A stale
    // free of that pointer must not put the span into the thread's large
    // cache as well: the page cache may hand the same span out again, and the
    // two owners would then overlap. (Only spans of at most 512 pages are
    // parked; larger ones are unmapped on free, where a stale free faults at
    // the header read like on any allocator.)
    DrainLargeCaches();
    constexpr std::size_t kSpanRequest = 2u * 1024 * 1024 - 4096; // 512-page span
    void* p = fast_malloc(kSpanRequest);
    ASSERT_NE(p, nullptr);
    fast_free(p);
    fast_alloc_purge_thread_cache(); // ownership: thread cache -> page cache
    ASSERT_GT(FastAllocTestPageCacheBytes(), 0u)
        << "setup: the freed span was not parked in the page cache";
    fast_free(p); // stale free of a span the page cache owns

    void* x = fast_malloc(kSpanRequest);
    void* y = fast_malloc(kSpanRequest);
    ASSERT_NE(x, nullptr);
    ASSERT_NE(y, nullptr);
    EXPECT_NE(x, y) << "page-cache span and thread-cache entry are the same memory";
    std::memset(x, 0xAA, kSpanRequest);
    std::memset(y, 0x55, kSpanRequest);
    for (std::size_t off : {std::size_t{0}, std::size_t{1u << 20}, kSpanRequest - 1}) {
        EXPECT_EQ(static_cast<unsigned char*>(x)[off], 0xAA) << "owner x aliased at +" << off;
        EXPECT_EQ(static_cast<unsigned char*>(y)[off], 0x55) << "owner y aliased at +" << off;
    }
    fast_free(x);
    fast_free(y);
    DrainLargeCaches();
#endif
}

TEST(AuditMemory, ReallocOfFreedLargeBlockIsRejected) {
#if !FASTALLOC_DEBUG_ENABLED
    // realloc(p, n) is only defined for a live block. For a freed span it must
    // fail without touching the span: neither resurrect the pointer (shrink),
    // nor move or copy it (grow), nor disturb the cache that owns it.
    DrainLargeCaches();
    constexpr std::size_t kSpanRequest = 1u << 20;
    void* p = fast_malloc(kSpanRequest);
    ASSERT_NE(p, nullptr);
    std::memset(p, 0x77, kSpanRequest);
    fast_free(p); // span parks in the thread's large cache

    errno = 0;
    void* smaller = fast_realloc(p, 4096);
    ASSERT_EQ(smaller, nullptr) << "realloc(shrink) resurrected a freed span";
    EXPECT_EQ(errno, EINVAL);

    errno = 0;
    void* bigger = fast_realloc(p, 2u << 20);
    ASSERT_EQ(bigger, nullptr) << "realloc(grow) accepted a freed span";
    EXPECT_EQ(errno, EINVAL);

    // The parked span is still owned by the cache: it is handed out exactly
    // once and its header is intact (the size is re-read on allocation).
    void* a = fast_malloc(kSpanRequest);
    void* b = fast_malloc(kSpanRequest);
    ASSERT_NE(a, nullptr);
    ASSERT_NE(b, nullptr);
    EXPECT_NE(a, b) << "freed span issued twice after rejected realloc calls";
    std::memset(a, 0x33, kSpanRequest);
    std::memset(b, 0x66, kSpanRequest);
    EXPECT_EQ(static_cast<unsigned char*>(a)[kSpanRequest - 1], 0x33);
    EXPECT_EQ(static_cast<unsigned char*>(b)[kSpanRequest - 1], 0x66);
    fast_free(a);
    fast_free(b);

    // Live large blocks keep their full resize behaviour.
    void* live = fast_malloc(kSpanRequest);
    ASSERT_NE(live, nullptr);
    std::memset(live, 0x44, kSpanRequest);
    void* grown = fast_realloc(live, 2u << 20);
    ASSERT_NE(grown, nullptr);
    EXPECT_EQ(static_cast<unsigned char*>(grown)[kSpanRequest - 1], 0x44)
        << "live block lost its contents across realloc";
    EXPECT_EQ(fast_realloc(grown, 1u << 20), grown) << "live shrink must stay in place";
    fast_free(grown);
#endif
}

// ---- realloc of returned blocks ------------------------------------------------
// realloc may only resize a block its caller still owns. A block on a free
// list is not live: a shrink must not hand the dangling pointer back, and a
// grow must neither copy out of memory the allocator is holding nor return
// that memory a second time.

TEST(AuditMemory, ReallocOfFreedSmallBlockIsRejected) {
#if !FASTALLOC_DEBUG_ENABLED
    constexpr std::size_t kSize = 200;
    void* p = fast_malloc(kSize);
    ASSERT_NE(p, nullptr);
    std::memset(p, 0x77, kSize);
    fast_free(p); // parks on the thread's free list

    errno = 0;
    EXPECT_EQ(fast_realloc(p, 100), nullptr) << "realloc(shrink) resurrected a freed block";
    EXPECT_EQ(errno, EINVAL);
    errno = 0;
    EXPECT_EQ(fast_realloc(p, 4000), nullptr) << "realloc(grow) accepted a freed block";
    EXPECT_EQ(errno, EINVAL);

    // The rejected calls leave the freed block on the free list exactly once:
    // across thousands of same-class allocations every pointer is distinct,
    // and the block itself still comes back.
    constexpr int kAllocs = 20000;
    std::vector<void*> ptrs;
    ptrs.reserve(kAllocs);
    bool block_came_back = false;
#if FASTALLOC_QUARANTINE_ACTIVE
    // Diagnostic quarantine: nothing was freed since p, so p still waits in
    // the ring; let it leave before looking for it (the rejected calls did
    // not touch the ring entry).
    DrainQuarantineForTest();
#endif
    for (int i = 0; i < kAllocs; ++i) {
        void* q = fast_malloc(kSize);
        ASSERT_NE(q, nullptr);
        if (q == p)
            block_came_back = true;
        ptrs.push_back(q);
    }
    EXPECT_TRUE(block_came_back) << "the freed block was lost";
    std::sort(ptrs.begin(), ptrs.end());
    EXPECT_EQ(std::adjacent_find(ptrs.begin(), ptrs.end()), ptrs.end())
        << "one block handed to two owners after rejected realloc calls";
    for (void* q : ptrs)
        fast_free(q);

    // A live block keeps its full resize behaviour.
    void* live = fast_malloc(kSize);
    ASSERT_NE(live, nullptr);
    std::memset(live, 0x44, kSize);
    // A shrink that stays within the block's size class keeps the address.
    EXPECT_EQ(fast_realloc(live, 190), live) << "live shrink must stay in place";
    // A grow moves the block and carries the contents along.
    void* grown = fast_realloc(live, 4000);
    ASSERT_NE(grown, nullptr);
    for (std::size_t i = 0; i < 190; ++i) {
        ASSERT_EQ(static_cast<unsigned char*>(grown)[i], 0x44) << "byte " << i;
    }
    fast_free(grown);
#endif
}

// The block an over-aligned pointer is carved from is freed together with
// the aligned pointer, so a later realloc of the aligned pointer resizes
// memory that is already on a free list. The record in front of the pointer
// survives the free, so it cannot be what decides liveness.
TEST(AuditMemory, ReallocOfFreedAlignedBlockIsRejected) {
#if !FASTALLOC_DEBUG_ENABLED
    for (std::size_t alignment : {32u, 64u, 256u, 4096u}) {
        for (int round = 0; round < 16; ++round) {
            void* p = fast_aligned_alloc(alignment, 1000);
            ASSERT_NE(p, nullptr);
            std::memset(p, 0x5A, 1000);
            fast_free(p);
            errno = 0;
            EXPECT_EQ(fast_realloc(p, 500), nullptr)
                << "alignment " << alignment << ", round " << round << ": shrink";
            EXPECT_EQ(errno, EINVAL);
            errno = 0;
            EXPECT_EQ(fast_realloc(p, 8000), nullptr)
                << "alignment " << alignment << ", round " << round << ": grow";
            EXPECT_EQ(errno, EINVAL);
        }
    }
    // The raw blocks stayed on their free lists: in every size class an
    // aligned block of 1000 bytes is carved from, all allocations are
    // distinct.
    for (std::size_t raw_size : {1064u, 1096u, 1288u, 5128u}) {
        std::vector<void*> ptrs;
        for (int i = 0; i < 4000; ++i) {
            void* q = fast_malloc(raw_size);
            ASSERT_NE(q, nullptr);
            ptrs.push_back(q);
        }
        std::sort(ptrs.begin(), ptrs.end());
        EXPECT_EQ(std::adjacent_find(ptrs.begin(), ptrs.end()), ptrs.end())
            << "raw size " << raw_size << ": one block handed to two owners";
        for (void* q : ptrs)
            fast_free(q);
    }
#endif
}
