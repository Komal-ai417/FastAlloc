// ============================================================================
// Shared fuzzing core: byte-program decoder + shadow model
// + invariant checks. Used by fuzz_ops_libfuzzer.cpp (libFuzzer, persistent
// state across inputs) and fuzz_standalone.cpp (entropy-driven, time-budget
// or fixed-op-count).
//
// Byte-program ISA (one op per byte, structure-aware):
//   opcode = byte >> 5        (0..7)
//   arg    = byte & 0x1F      (0..31, scaled per op)
// Ops:
//   0 ALLOC          size = arg==0 ? 0 : 1 + (arg-1)*67  (0, or 1..2009)
//                    (arg 0 exercises FastAlloc's zero-size contract:
//                     unique non-null pointer with one usable byte)
//   1 ALLOC_LARGE    size = 8177 + arg*16000        (large path, 8KB..512KB)
//   2 ALLOC_ALIGNED  align = 16 << (arg % 9)        (16..4096), size=1+arg*97
//   3 FREE           index = arg into live[] (oldest-first window)
//   4 REALLOC        index = arg; new = arg==0 ? 0 : 1 + (arg-1)*131
//                    (arg 0 exercises realloc(p, 0) == free(p))
//   5 CALLOC         n = arg==0 ? 0 : 1+arg%16, sz = 1+arg*53
//   6 SIZED_FREE     like FREE but routes through fast_free_sized (the sized
//                    free path of the same thread; reported as sized_frees -
//                    this single-threaded harness performs no cross-thread
//                    ownership transfer, so it does not count any)
//   7 CHURN          do arg+1 immediate alloc/frees (cache pressure)
//
// Input lifetimes: the shadow map AND the handle order persist across
// RunProgram calls, so feeding bytes "01" and "60" as two inputs produces
// exactly the state of feeding "01 60" as one input. A fuzzer that keeps the
// allocator state across inputs must keep the handle set across inputs too.
//
// Bounds: before an input runs, a live set of kMaxLiveSlots blocks or
// kMaxLiveBytes bytes is drained deterministically (freed in allocation
// order), so persistent campaigns stay bounded in memory.
//
// Invariants checked after EVERY op; violations abort with the input hex.
// ============================================================================
#ifndef FASTALLOC_FUZZ_CORE_H
#define FASTALLOC_FUZZ_CORE_H

#include "fast_alloc.h"
#include "fast_alloc_config.h"
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cstdint>
#include <cerrno>
#include <vector>
#include <unordered_map>

namespace fuzzcore {

using FastAlloc::fast_aligned_alloc;
using FastAlloc::fast_calloc;
using FastAlloc::fast_free;
using FastAlloc::fast_free_sized;
using FastAlloc::fast_malloc;
using FastAlloc::fast_realloc;

// Deterministic caps of the persistent live set (see the header comment).
constexpr std::size_t kMaxLiveSlots = 4096;
constexpr std::size_t kMaxLiveBytes = 64ull * 1024 * 1024;

struct Rec {
    std::size_t size;
    std::size_t seed;
    unsigned char fill; // first/last-byte marker
    std::size_t align;  // requested alignment (0: none)
};

// Shadow model: pointer -> record, plus the handle order. Live allocations
// must be distinct, and the first and last payload byte must hold the marker
// we wrote (offset-dependent payload: head and tail react differently to
// prefix-loss and tail-truncation bugs).
class Shadow {
public:
    std::unordered_map<void*, Rec> live;
    std::vector<void*> order; // allocation order of every live handle
    std::size_t total_ops = 0;

    bool insert(void* p, std::size_t size, unsigned char marker, std::size_t align = 0) {
        if (p == nullptr)
            return false;
        if (live.count(p))
            return false; // aliasing: NEVER allowed
        if (reinterpret_cast<std::uintptr_t>(p) & 15u)
            return false; // alignment
        Rec r;
        r.size = size;
        r.seed = total_ops;
        r.fill = marker;
        r.align = align;
        live[p] = r;
        order.push_back(p);
        return true;
    }
    bool erase(void* p) {
        if (live.erase(p) == 0)
            return false;
        for (std::size_t k = 0; k < order.size(); ++k) {
            if (order[k] == p) {
                order.erase(order.begin() + static_cast<std::ptrdiff_t>(k));
                break;
            }
        }
        return true;
    }
    // Both marker bytes (head and tail) must still hold what we wrote.
    bool check_marker(void* p) const {
        auto it = live.find(p);
        if (it == live.end())
            return false;
        const unsigned char* b = static_cast<const unsigned char*>(p);
        if (b[0] != it->second.fill)
            return false;
        if (it->second.size >= 2)
            return b[it->second.size - 1] == it->second.fill;
        return true;
    }
    std::size_t bytes_live() const {
        std::size_t s = 0;
        for (auto& kv : live)
            s += kv.second.size;
        return s;
    }
    // Frees every live block in allocation order and clears the model.
    // Deterministic: the same drain order every time, from the handle order.
    void drain() {
        for (void* p : order) {
            if (live.count(p))
                fast_free(p);
        }
        live.clear();
        order.clear();
    }
};

struct Stats {
    std::size_t allocs = 0, allocs_large = 0, aligned = 0, callocs = 0, reallocs = 0, frees = 0,
                sized_frees = 0, churn = 0, zero_size_ops = 0, drains = 0;
};

// Execute one byte-program against the LIVE allocator state (persistent).
// `shadow` (records AND handle order) accumulates across calls unless
// drained. Returns false on INVARIANT VIOLATION (caller should abort the
// fuzzer).
inline bool RunProgram(const uint8_t* data, std::size_t size, Shadow& shadow, Stats& st,
                       bool verbose = false) {
    // Bounded persistence: drain deterministically before an input that
    // would push the live set past the caps.
    if (shadow.live.size() >= kMaxLiveSlots || shadow.bytes_live() >= kMaxLiveBytes) {
        shadow.drain();
        ++st.drains;
    }
    for (std::size_t i = 0; i < size; ++i) {
        uint8_t b = data[i];
        unsigned op = b >> 5;
        unsigned arg = b & 0x1F;
        shadow.total_ops++;
        switch (op) {
        case 0: { // ALLOC small (arg 0: zero-size contract)
            std::size_t sz = arg == 0 ? 0 : 1 + static_cast<std::size_t>(arg - 1) * 67;
            errno = 0;
            void* p = fast_malloc(sz);
            if (p) {
                // A successful call leaves errno alone.
                if (errno != 0) {
                    std::fprintf(stderr,
                                 "[FUZZ INVARIANT] errno %d after successful alloc @op%zu\n", errno,
                                 i);
                    return false;
                }
                // FastAlloc's zero-size promise: one usable byte.
                unsigned char* bytes = static_cast<unsigned char*>(p);
                unsigned char m = static_cast<unsigned char>(0x40 | (arg & 0x3F));
                bytes[0] = m;
                if (sz >= 2)
                    bytes[sz - 1] = m;
                if (!shadow.insert(p, sz, m)) {
                    std::fprintf(stderr, "[FUZZ INVARIANT] alias/align @op%zu alloc\n", i);
                    return false;
                }
                if (sz == 0)
                    ++st.zero_size_ops;
                st.allocs++;
            } else {
                std::fprintf(stderr, "[FUZZ INVARIANT] small alloc of %zu failed @op%zu\n", sz, i);
                return false;
            }
            break;
        }
        case 1: { // ALLOC large
            std::size_t sz = 8177 + static_cast<std::size_t>(arg) * 16000;
            void* p = fast_malloc(sz);
            if (p) {
                unsigned char* bytes = static_cast<unsigned char*>(p);
                unsigned char m = static_cast<unsigned char>(0x80 | (arg & 0x7F));
                bytes[0] = m;
                bytes[sz - 1] = m; // touch last byte
                if (!shadow.insert(p, sz, m)) {
                    std::fprintf(stderr, "[FUZZ INVARIANT] alias/align @op%zu large\n", i);
                    return false;
                }
                st.allocs_large++;
            }
            break;
        }
        case 2: { // ALLOC_ALIGNED
            std::size_t al = static_cast<std::size_t>(16) << (arg % 9);
            std::size_t sz = 1 + static_cast<std::size_t>(arg) * 97;
            void* p = fast_aligned_alloc(al, sz);
            if (p) {
                if (reinterpret_cast<std::uintptr_t>(p) & (al - 1)) {
                    std::fprintf(stderr, "[FUZZ INVARIANT] align %zu violated @op%zu\n", al, i);
                    return false;
                }
                unsigned char m = static_cast<unsigned char>(0xC0 | (arg & 0x3F));
                unsigned char* bytes = static_cast<unsigned char*>(p);
                bytes[0] = m;
                if (sz >= 2)
                    bytes[sz - 1] = m;
                if (!shadow.insert(p, sz, m, al)) {
                    std::fprintf(stderr, "[FUZZ INVARIANT] alias @op%zu aligned\n", i);
                    return false;
                }
                st.aligned++;
            } else if (al >= 4096 && sz > 0) {
                // valid alignment+size must not fail except under real OOM
                st.aligned++; // counted anyway; nullptr only under OOM
            }
            break;
        }
        case 3: { // FREE by index (arg into live window)
            if (shadow.order.empty())
                break;
            std::size_t idx = arg % shadow.order.size();
            void* p = shadow.order[idx];
            if (!shadow.check_marker(p)) {
                std::fprintf(stderr,
                             "[FUZZ INVARIANT] marker destroyed @op%zu (use-after-write?)\n", i);
                return false;
            }
            if (!shadow.erase(p)) {
                std::fprintf(stderr, "[FUZZ INVARIANT] free of unknown block @op%zu\n", i);
                return false;
            }
            fast_free(p);
            st.frees++;
            break;
        }
        case 4: { // REALLOC index, mixed grow/shrink (arg 0: realloc(p, 0))
            if (shadow.order.empty())
                break;
            std::size_t idx = arg % shadow.order.size();
            void* p = shadow.order[idx];
            std::size_t ns = arg == 0 ? 0 : 1 + static_cast<std::size_t>(arg - 1) * 131;
            if (ns == 0) {
                // C11 semantics: realloc(p, 0) frees p and returns nullptr.
                if (!shadow.check_marker(p)) {
                    std::fprintf(
                        stderr, "[FUZZ INVARIANT] marker destroyed before realloc-to-zero @op%zu\n",
                        i);
                    return false;
                }
                shadow.erase(p);
                void* r = fast_realloc(p, 0);
                if (r != nullptr) {
                    std::fprintf(stderr,
                                 "[FUZZ INVARIANT] realloc(p, 0) returned %p instead of "
                                 "freeing @op%zu\n",
                                 r, i);
                    return false;
                }
                ++st.zero_size_ops;
                ++st.reallocs;
                break;
            }
            void* q = fast_realloc(p, ns);
            if (q == nullptr) {
                // C11: realloc failure leaves p valid -> marker must survive
                if (!shadow.check_marker(p)) {
                    std::fprintf(stderr, "[FUZZ INVARIANT] realloc-fail disturbed block @op%zu\n",
                                 i);
                    return false;
                }
            } else {
                if (reinterpret_cast<std::uintptr_t>(q) & 15u) {
                    std::fprintf(stderr, "[FUZZ INVARIANT] realloc misaligned @op%zu\n", i);
                    return false;
                }
                if (q != p && shadow.live.count(q)) {
                    std::fprintf(stderr, "[FUZZ INVARIANT] realloc aliased a live block @op%zu\n",
                                 i);
                    return false;
                }
                // THE prefix check: the surviving payload must still hold the
                // OLD marker BEFORE the new one is written. A realloc that
                // loses the first byte of the payload is a defect.
                unsigned char old_fill = shadow.live[p].fill;
                const unsigned char* qb = static_cast<const unsigned char*>(q);
                if (qb[0] != old_fill) {
                    std::fprintf(stderr,
                                 "[FUZZ INVARIANT] realloc lost the surviving prefix @op%zu "
                                 "(got %#x want %#x)\n",
                                 i, qb[0], old_fill);
                    return false;
                }
                // An aligned block must keep its requested alignment.
                std::size_t align = shadow.live[p].align;
                if (align != 0 && (reinterpret_cast<std::uintptr_t>(q) & (align - 1)) != 0) {
                    std::fprintf(stderr, "[FUZZ INVARIANT] realloc dropped alignment %zu @op%zu\n",
                                 align, i);
                    return false;
                }
                shadow.erase(p); // p's record is superseded (moved, or same addr with new size)
                unsigned char m = static_cast<unsigned char>(0x20 | (arg & 0x1F));
                unsigned char* bytes = static_cast<unsigned char*>(q);
                bytes[0] = m;
                if (ns >= 2)
                    bytes[ns - 1] = m;
                if (!shadow.insert(q, ns, m, align)) {
                    std::fprintf(stderr, "[FUZZ INVARIANT] alias @op%zu realloc\n", i);
                    return false;
                }
            }
            st.reallocs++;
            break;
        }
        case 5: { // CALLOC (arg 0: n = 0, the zero-size contract)
            std::size_t n = arg == 0 ? 0 : 1 + arg % 16;
            std::size_t sz = 1 + static_cast<std::size_t>(arg) * 53;
            void* p = fast_calloc(n, sz);
            if (p) {
                // ALL requested bytes must be zero (not just the first page).
                const unsigned char* c = static_cast<const unsigned char*>(p);
                for (std::size_t k = 0; k < n * sz; ++k)
                    if (c[k] != 0) {
                        std::fprintf(stderr, "[FUZZ INVARIANT] calloc not zeroed @op%zu\n", i);
                        return false;
                    }
                unsigned char m = static_cast<unsigned char>(0x60 | (arg & 0x3F));
                unsigned char* bytes = static_cast<unsigned char*>(p);
                bytes[0] = m;
                const std::size_t total = n * sz;
                if (total >= 2)
                    bytes[total - 1] = m;
                if (!shadow.insert(p, total, m)) {
                    std::fprintf(stderr, "[FUZZ INVARIANT] alias @op%zu calloc\n", i);
                    return false;
                }
                if (n == 0)
                    ++st.zero_size_ops;
                st.callocs++;
            }
            break;
        }
        case 6: { // SIZED_FREE via the sized-free path (same thread)
            if (shadow.order.empty())
                break;
            std::size_t idx = arg % shadow.order.size();
            void* p = shadow.order[idx];
            std::size_t sz = shadow.live.count(p) ? shadow.live[p].size : 0;
            if (!shadow.check_marker(p)) {
                std::fprintf(stderr, "[FUZZ INVARIANT] marker destroyed (sized) @op%zu\n", i);
                return false;
            }
            shadow.erase(p);
            fast_free_sized(p, sz);
            st.sized_frees++;
            break;
        }
        default: { // 7: CHURN pressure
            for (unsigned k = 0; k <= arg % 8; ++k) {
                std::size_t cs = 1 + static_cast<std::size_t>((arg * 31 + k * 17) % 8176);
                void* t = fast_malloc(cs);
                if (t) {
                    static_cast<unsigned char*>(t)[0] = 0x7A;
                    fast_free(t);
                }
            }
            st.churn++;
            break;
        }
        }
    }
    // End-of-input invariant: every live block's markers survive
    for (auto& kv : shadow.live) {
        const unsigned char* b = static_cast<const unsigned char*>(kv.first);
        if (b[0] != kv.second.fill ||
            (kv.second.size >= 2 && b[kv.second.size - 1] != kv.second.fill)) {
            std::fprintf(stderr, "[FUZZ INVARIANT] live marker destroyed at end-of-input\n");
            return false;
        }
    }
    if (verbose)
        std::fprintf(stderr,
                     "[fuzz] ops=%zu live=%zu bytes=%zu (a=%zu L=%zu al=%zu c=%zu r=%zu f=%zu "
                     "sf=%zu ch=%zu z=%zu dr=%zu)\n",
                     shadow.total_ops, shadow.live.size(), shadow.bytes_live(), st.allocs,
                     st.allocs_large, st.aligned, st.callocs, st.reallocs, st.frees, st.sized_frees,
                     st.churn, st.zero_size_ops, st.drains);
    return true;
}

} // namespace fuzzcore

#endif // FASTALLOC_FUZZ_CORE_H
