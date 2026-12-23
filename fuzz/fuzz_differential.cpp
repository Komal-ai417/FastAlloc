// ============================================================================
// fuzz_differential.cpp — randomized differential testing vs the C library
// allocator.
//
// One deterministic op stream drives BOTH allocators in lockstep; every
// observable must agree between FastAlloc and the system allocator:
//   * liveness parity      — a block freed on one side is freed on the other;
//   * zero semantics       — calloc regions are all-zero in both;
//   * realloc semantics    — the min(old, new) byte prefix survives
//                            realloc byte-for-byte identically in both;
//   * alignment            — fast_aligned_alloc honours the requested
//                            alignment (libc reference: posix_memalign);
//   * capacity             — a successful allocation serves the full
//                            requested size (marker pattern written and
//                            re-verified);
//   * distinctness         — live pointers never alias inside one allocator.
//
// Mismatch => diagnostic + exit code 2 with the op index and both pointer
// values. Clean run prints DIFF-CLEAN (the ctest entry greps for it).
// Set FAST_DIFF_TRACE=1 in the environment to log every op to stderr
// (differential triage aid).
//
// Build (standalone, like fuzz_standalone):
//   g++ -O2 -std=gnu++17 -I../include -I../src fuzz_differential.cpp ../src/*.cpp -pthread
// Usage: ./fuzz_differential [seconds] [seed] [fixed_ops]
//   seconds    > 0, numeric (invalid values are rejected with exit 2, never
//              silently treated as a zero-work "clean" run)
//   seed       optional (default 42)
//   fixed_ops  optional: run exactly N ops instead of a time budget, so a
//              failing campaign replays deterministically with the same seed.
// ============================================================================
#include "fast_alloc.h"
#include "fast_alloc_config.h"

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cerrno>
#include <chrono>
#include <random>
#include <cstdarg>
#include <vector>

#if !defined(_WIN32)
#include <malloc.h> // memalign family availability
#endif

namespace {

using FastAlloc::fast_aligned_alloc;
using FastAlloc::fast_calloc;
using FastAlloc::fast_free;
using FastAlloc::fast_free_sized;
using FastAlloc::fast_malloc;
using FastAlloc::fast_realloc;

struct LivePair {
    void* fa;              // FastAlloc side (aligned: the aligned pointer)
    void* sys;             // system allocator side (aligned: posix_memalign)
    std::size_t size;      // requested size
    std::size_t seq;       // allocation sequence (marker seed)
    std::size_t alignment; // > 0 for the aligned op (fast side contract)
};

std::size_t g_ops = 0;
std::size_t g_seq = 0;

// Deterministic per-allocation fill: 251x+1 LCG over the sequence number.
unsigned char MarkerByte(std::size_t seq, std::size_t i) {
    unsigned x = static_cast<unsigned>(seq * 2654435761u + i * 40503u);
    x ^= x >> 13;
    return static_cast<unsigned char>(0x41 + (x % 26));
}

void FillMarker(void* p, std::size_t seq, std::size_t size) {
    unsigned char* b = static_cast<unsigned char*>(p);
    for (std::size_t i = 0; i < size; ++i)
        b[i] = MarkerByte(seq, i);
}

bool CheckMarker(const char* side, const void* p, std::size_t seq, std::size_t size,
                 const char* where) {
    const unsigned char* b = static_cast<const unsigned char*>(p);
    for (std::size_t i = 0; i < size; ++i) {
        if (b[i] != MarkerByte(seq, i)) {
            std::fprintf(stderr,
                         "[DIFF FAILURE] %s: byte %zu of %zu changed at %s "
                         "(seq=%zu): got %#x want %#x\n",
                         side, i, size, where, seq, b[i], MarkerByte(seq, i));
            return false;
        }
    }
    return true;
}

int g_failures = 0;
bool g_trace = std::getenv("FAST_DIFF_TRACE") != nullptr;
void Trace(const char* fmt, ...) {
    if (!g_trace)
        return;
    va_list ap;
    va_start(ap, fmt);
    std::vfprintf(stderr, fmt, ap);
    va_end(ap);
}

#define FA_CHECK(cond, ...)                                                                        \
    do {                                                                                           \
        if (!(cond)) {                                                                             \
            std::fprintf(stderr, "[DIFF FAILURE] op=%zu: ", g_ops);                                \
            std::fprintf(stderr, __VA_ARGS__);                                                     \
            std::fprintf(stderr, "\n");                                                            \
            ++g_failures;                                                                          \
            return 2;                                                                              \
        }                                                                                          \
    } while (0)

// Random op stream parameters: mostly small sizes, some large, some aligned.
// Includes 0: FastAlloc's zero-size contract (unique non-null pointer, one
// usable byte) is checked through a FastAlloc-specific branch; the libc side
// may return null for size 0 per the C standard and is accepted either way.
std::size_t RandSize(std::mt19937& rng) {
    static const std::size_t sizes[] = {0,   1,    7,    16,   32,   48,   96,   128,   257,
                                        512, 1024, 2048, 4000, 8176, 8192, 9000, 65536, 262144};
    return sizes[rng() % (sizeof(sizes) / sizeof(sizes[0]))];
}

// Strictly-positive numeric budget. A garbage or <= 0 argument is an error,
// not a dry run.
bool ParsePositiveBudget(const char* text, double& out) {
    if (!text || !*text)
        return false;
    char* end = nullptr;
    errno = 0;
    const double v = std::strtod(text, &end);
    if (errno != 0 || end == text || *end != '\0')
        return false;
    if (v <= 0.0)
        return false;
    out = v;
    return true;
}

bool ParsePositiveCount(const char* text, std::size_t& out) {
    if (!text || !*text)
        return false;
    char* end = nullptr;
    errno = 0;
    const unsigned long long v = std::strtoull(text, &end, 10);
    if (errno != 0 || end == text || *end != '\0')
        return false;
    if (v == 0)
        return false;
    out = static_cast<std::size_t>(v);
    return true;
}

void PrintUsage(const char* argv0) {
    std::fprintf(stderr,
                 "usage: %s [seconds] [seed] [fixed_ops]\n"
                 "  seconds    time budget, a number > 0\n"
                 "  seed       RNG seed (default 42)\n"
                 "  fixed_ops  run exactly N ops (deterministic replay with the seed)\n",
                 argv0);
}

} // namespace

int main(int argc, char** argv) {
    double budget = 20.0;
    std::size_t fixed_ops = 0;
    if (argc > 1 && !ParsePositiveBudget(argv[1], budget)) {
        std::fprintf(stderr, "invalid budget: '%s' (must be a number > 0)\n", argv[1]);
        PrintUsage(argv[0]);
        return 2;
    }
    if (argc > 3 && !ParsePositiveCount(argv[3], fixed_ops)) {
        std::fprintf(stderr, "invalid op count: '%s' (must be an integer > 0)\n", argv[3]);
        PrintUsage(argv[0]);
        return 2;
    }
    const unsigned seed = argc > 2 ? static_cast<unsigned>(std::atoi(argv[2])) : 42u;

    std::mt19937 rng(seed);
    std::vector<LivePair> live;
    live.reserve(4096);

    const auto start = std::chrono::steady_clock::now();

    std::size_t allocs = 0, callocs = 0, aligneds = 0, reallocs = 0, frees = 0, sized_frees = 0,
                drains = 0, peak_live = 0;

    for (;;) {
        if (fixed_ops == 0) {
            const double elapsed =
                std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
            if (elapsed >= budget)
                break;
        } else if (g_ops >= fixed_ops) {
            break;
        }

        ++g_ops;
        peak_live = live.size() > peak_live ? live.size() : peak_live;
        const unsigned op = static_cast<unsigned>(rng() % 100);

        if (op < 30 || live.empty()) { // ALLOC
            const std::size_t size = RandSize(rng);
            Trace("op=%zu ALLOC %zu\n", g_ops, size);
            void* fa = fast_malloc(size);
            void* sys = std::malloc(size);
            if (size == 0) {
                // FastAlloc-specific zero-size branch: the documented contract
                // is a UNIQUE NON-NULL pointer with one usable byte. libc is
                // allowed to return null for size 0, so only the FastAlloc
                // side is required to be non-null, and the byte is written.
                FA_CHECK(fa != nullptr, "fast_malloc(0) returned nullptr (contract: non-null)");
                static_cast<unsigned char*>(fa)[0] = 0x5A;
            } else {
                FA_CHECK(fa != nullptr, "fast_malloc(%zu) returned nullptr", size);
                FA_CHECK(sys != nullptr, "std::malloc(%zu) returned nullptr", size);
            }
            const std::size_t seq = ++g_seq;
            FillMarker(fa, seq, size);
            FillMarker(sys, seq, size);
            live.push_back({fa, sys, size, seq, 0});
            ++allocs;
        } else if (op < 40) { // CALLOC (zero semantics, both sides; n=0 covered)
            const std::size_t n = (rng() % 16 == 0) ? 0 : 1 + rng() % 64;
            const std::size_t esz = 1 + rng() % 256;
            Trace("op=%zu CALLOC %zux%zu\n", g_ops, n, esz);
            const std::size_t size = n * esz;
            void* fa = fast_calloc(n, esz);
            void* sys = std::calloc(n, esz);
            if (n == 0) {
                // Same zero-size contract as malloc(0): FastAlloc must return
                // a unique non-null pointer; libc may legally return null.
                FA_CHECK(fa != nullptr, "fast_calloc(%zu, %zu) returned nullptr (contract)", n,
                         esz);
            } else {
                FA_CHECK(fa != nullptr, "fast_calloc(%zu,%zu) failed", n, esz);
                FA_CHECK(sys != nullptr, "std::calloc(%zu,%zu) failed", n, esz);
            }
            const std::size_t seq = ++g_seq;
            if (size > 0 && fa && sys)
                FA_CHECK(std::memcmp(fa, sys, size) == 0,
                         "calloc regions differ: fast %p vs sys %p (n=%zu esz=%zu)", fa, sys, n,
                         esz);
            FillMarker(fa, seq, size);
            FillMarker(sys, seq, size);
            live.push_back({fa, sys, size, seq, 0});
            ++callocs;
        } else if (op < 48) { // ALIGNED (fast side: fast_aligned_alloc)
            static const std::size_t aligns[] = {16, 32, 64, 128, 256, 512, 1024, 2048, 4096};
            const std::size_t alignment = aligns[rng() % 9];
            const std::size_t size = RandSize(rng);
            Trace("op=%zu ALIGNED %zu size=%zu\n", g_ops, alignment, size);
            void* fa = fast_aligned_alloc(alignment, size);
#if !defined(_WIN32)
            void* sys = nullptr;
            if (size == 0) {
                // posix_memalign(align, 0) is implementation-defined (a null
                // pointer or a unique one on success), and memory checkers
                // reject the call outright (memcheck: "invalid size value").
                // The reference takes the null outcome the standard permits;
                // the FastAlloc side must still return its unique non-null
                // block, and with its alignment (both checked below).
            } else {
                FA_CHECK(posix_memalign(&sys,
                                        alignment < sizeof(void*) * 2
                                            ? 2 * sizeof(void*)
                                            : alignment,
                                        size) == 0,
                         "posix_memalign(%zu, %zu) failed", alignment, size);
            }
#else
            void* sys = std::malloc(size);
            FA_CHECK(sys != nullptr, "std::malloc failed");
#endif
            FA_CHECK(fa != nullptr, "fast_aligned_alloc(%zu, %zu) failed", alignment, size);
            FA_CHECK((reinterpret_cast<std::uintptr_t>(fa) & (alignment - 1)) == 0,
                     "fast_aligned_alloc misaligned: %p %% %zu != 0", fa, alignment);
            const std::size_t seq = ++g_seq;
            FillMarker(fa, seq, size);
            FillMarker(sys, seq, size);
            live.push_back({fa, sys, size, seq, alignment});
            ++aligneds;
        } else if (op < 70) { // REALLOC (prefix survival, byte-identical)
            if (live.empty())
                continue;
            const std::size_t idx = rng() % live.size();
            LivePair& pair = live[idx];
            const std::size_t old_size = pair.size;
            Trace("op=%zu REALLOC idx=%zu old=%zu ptr=%p\n", g_ops, idx, old_size, pair.fa);
            std::size_t new_size = RandSize(rng);
            if (rng() % 2)
                new_size = old_size + 1 + (rng() % 4096);
            else if (rng() % 64 == 0)
                new_size = 0; // realloc(p, 0): the C11 free-and-return-null path

            void* fa = fast_realloc(pair.fa, new_size);
            void* sys = nullptr;
            if (new_size == 0) {
                // realloc(p, 0) is the free-and-return-null path. The
                // reference side frees explicitly instead of calling the
                // libc symbol with size 0 - memory checkers reject that
                // call itself (memcheck: "realloc() with size 0"), and the
                // standard leaves the outcome implementation-defined. The
                // FastAlloc side must still free and return nullptr
                // (checked below).
                std::free(pair.sys);
            } else {
                sys = std::realloc(pair.sys, new_size);
            }
            Trace("   -> new=%zu fa=%p (old ptr %p)\n", new_size, fa, pair.fa);
            if (new_size == 0) {
                // realloc(p, 0) == free(p): both sides are done with the
                // block now.
                FA_CHECK(fa == nullptr, "fast_realloc(p, 0) did not free (returned %p)", fa);
                live.erase(live.begin() + static_cast<std::ptrdiff_t>(idx));
                ++reallocs;
                continue;
            }
            if (old_size == 0) {
                // Growing a zero-size block: both sides hand out a fresh
                // block for the new size; the prefix to compare is empty.
                FA_CHECK(fa != nullptr, "fast_realloc(p, 0 -> %zu) failed", new_size);
                FA_CHECK(sys != nullptr, "std::realloc(p, 0 -> %zu) failed", new_size);
            } else {
                FA_CHECK(fa != nullptr, "fast_realloc(%p, %zu) failed", pair.fa, new_size);
                FA_CHECK(sys != nullptr, "std::realloc(%p, %zu) failed", pair.sys, new_size);
            }
            const std::size_t keep = old_size < new_size ? old_size : new_size;
            // THE differential: the surviving prefix must be byte-identical
            // between the two allocators.
            FA_CHECK(std::memcmp(fa, sys, keep) == 0,
                     "realloc prefix differs: fast %p vs sys %p (old=%zu "
                     "new=%zu keep=%zu)",
                     fa, sys, old_size, new_size, keep);
            if (pair.alignment != 0) {
                // fast_realloc preserves the requested alignment.
                FA_CHECK((reinterpret_cast<std::uintptr_t>(fa) & (pair.alignment - 1)) == 0,
                         "aligned realloc broke alignment: %p %% %zu", fa, pair.alignment);
            }
            // Rewrite the WHOLE block on both sides so later checks
            // compare a uniform marker: the surviving prefix was already
            // verified byte-identical above, and the tail (grown or kept)
            // is allocator-unspecified after the move. Indexing from the
            // block base keeps FillMarker and CheckMarker consistent.
            FillMarker(fa, pair.seq, new_size);
            FillMarker(sys, pair.seq, new_size);
            pair.fa = fa;
            pair.sys = sys;
            pair.size = new_size;
            ++reallocs;
        } else if (op < 90) { // FREE (plain or sized)
            if (live.empty())
                continue;
            const std::size_t idx = rng() % live.size();
            LivePair pair = live[idx];
            Trace("op=%zu FREE idx=%zu size=%zu seq=%zu aligned=%zu\n", g_ops, idx, pair.size,
                  pair.seq, pair.alignment);
            // Full verification before freeing: every live block's content
            // must still be intact on BOTH sides.
            FA_CHECK(CheckMarker("fast", pair.fa, pair.seq, pair.size, "before free"),
                     "marker damaged in fast block before free (seq=%zu)", pair.seq);
            FA_CHECK(CheckMarker("sys", pair.sys, pair.seq, pair.size, "before free"),
                     "marker damaged in sys block before free (seq=%zu)", pair.seq);
            if (rng() % 2) {
                fast_free_sized(pair.fa, pair.size);
                ++sized_frees;
            } else {
                fast_free(pair.fa);
            }
            std::free(pair.sys);
            live.erase(live.begin() + static_cast<std::ptrdiff_t>(idx));
            ++frees;
        } else if (op < 96) { // FULL SWEEP: verify every live block
            for (const LivePair& pair : live) {
                FA_CHECK(CheckMarker("fast", pair.fa, pair.seq, pair.size, "sweep"),
                         "marker damaged in fast block (seq=%zu)", pair.seq);
                FA_CHECK(CheckMarker("sys", pair.sys, pair.seq, pair.size, "sweep"),
                         "marker damaged in sys block (seq=%zu)", pair.seq);
            }
        } else { // DRAIN: free everything, then verify the heaps recover
            for (const LivePair& pair : live) {
                fast_free(pair.fa);
                std::free(pair.sys);
            }
            live.clear();
            ++drains;
            // Post-drain smoke: both allocators must serve immediately.
            void* fa = fast_malloc(128);
            void* sys = std::malloc(128);
            FA_CHECK(fa && sys, "post-drain alloc failed (fast=%p sys=%p)", fa, sys);
            FillMarker(fa, g_seq, 128);
            FillMarker(sys, g_seq, 128);
            fast_free(fa);
            std::free(sys);
        }
    }

    // Final drain: everything the stream left live must free cleanly.
    for (const LivePair& pair : live) {
        fast_free(pair.fa);
        std::free(pair.sys);
    }
    live.clear();

    // A campaign that did no work has no verdict: "clean" must mean "every
    // observable agreed over a non-empty campaign".
    if (g_ops == 0) {
        std::fprintf(stderr, "[differential] campaign did no work: refusing the clean verdict\n");
        return 1;
    }
    if (g_failures != 0)
        return 2;
    std::printf("DIFF-CLEAN ops=%zu allocs=%zu callocs=%zu aligned=%zu "
                "reallocs=%zu frees=%zu sized_frees=%zu sweeps_drains=%zu "
                "peak_live=%zu seed=%u\n",
                g_ops, allocs, callocs, aligneds, reallocs, frees, sized_frees, drains, peak_live,
                seed);
    return 0;
}
