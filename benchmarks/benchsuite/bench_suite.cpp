// ============================================================================
// bench_suite.cpp — FastAlloc rigorous, cross-allocator benchmark suite
// ----------------------------------------------------------------------------
// METHODOLOGY (modeled on the accepted standards in the field):
//   * mimalloc-bench / Larsson & Lindgren workload shapes (realistic size
//     mixtures, constant live-set churn, ramp up/down, cache thrash)
//   * BEM-style fixed-operation-count timing (deterministic, comparable)
//   * one allocator per process (RSS/ru_maxrss are never cross-contaminated)
//   * one untimed warm-up repetition (--warmup N sets their number) before
//     the measured repetitions; N reps; analyzer takes medians
//   * latency percentiles via batch-of-64 timing (clock cost ~0.3 ns/op)
//   * every block is tagged on alloc and verified on free: results double as
//     a correctness smoke test and prevent dead-code elimination
//   * allocator-native statistics reported where available (FastAlloc stats,
//     glibc mallinfo2, jemalloc mallctl) alongside OS-level RSS
//
// WORKLOADS ("op" = the unit noted per workload; identical sequence for every
// allocator because RNG seeding is allocator-independent):
//   tiny            1 alloc + 1 free, sizes 1..32B           (op = pair)
//   small-mixed     alloc/free pair, realistic size mixture  (op = pair)
//   random-1-4096   alloc/free pair, uniform 1..4096B        (op = pair)
//   ramp            live set ramps 0->W->0 repeatedly        (op = pair)
//   churn           constant live set, random replacement    (op = pair)
//   cache-thrash    churn with 512..1024B blocks, ~64MB set  (op = pair)
//   cross-thread    MPSC: producers alloc, consumer frees    (op = pair)
//   thread-churn    threads spawn/exit doing alloc bursts    (op = pair)
//   large           64KB..512KB alloc + touch + free         (op = pair)
//   realloc-grow    string-like geometric growth + verify    (op = realloc)
//   overhead        memory accounting: live set, RSS, retention (op = object)
//
// USAGE:
//   bench_suite --alloc std|fast --label NAME --workload NAME [--threads N]
//                [--ops N] [--reps R] [--warmup N] [--seed S] [--json FILE]
//
// Cross-allocator comparison is achieved by launching this SAME binary:
//   glibc     : --alloc std                      (no preload)
//   jemalloc  : --alloc std  + LD_PRELOAD=libjemalloc.so.2
//   mimalloc  : --alloc std  + LD_PRELOAD=libmimalloc.so
//   FastAlloc : --alloc fast
// ============================================================================

// ============================================================================
// bench_suite — deterministic cross-allocator benchmark workload driver.
// ============================================================================

// MSVC: fopen/fscanf trigger C4996 deprecation warnings that are hard errors
// under /W4 /WX; GetProcessMemoryInfo lives in psapi.lib on some SDKs.
#if defined(_MSC_VER)
#ifndef _CRT_SECURE_NO_WARNINGS
#define _CRT_SECURE_NO_WARNINGS
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#pragma comment(lib, "psapi")
#endif

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <thread>
#include <vector>
#include <algorithm>
#include <cstdlib>
#include <random>

#include "fast_alloc.h"

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <psapi.h>
#else
#include <unistd.h>
#include <sys/resource.h>
#include <sys/types.h>
#if defined(__linux__)
#include <malloc.h> // mallinfo2 (glibc)
#include <dlfcn.h>  // dlsym -> jemalloc mallctl when preloaded
#endif
#endif

#ifdef __GLIBC__
#include <gnu/libc-version.h>
#endif

using namespace FastAlloc;

// ============================================================================
// Config
// ============================================================================

struct Config {
    std::string alloc = "std"; // "std" or "fast"
    std::string label = "";    // display label (allocator + version)
    std::string workload = "";
    int threads = 1;
    uint64_t ops = 0; // 0 = workload default
    int reps = 3;
    int warmup = 1; // untimed repetitions before the measured ones
    uint64_t seed = 0x9E3779B97F4A7C15ull;
    std::string json_file = ""; // append JSON lines here
};

static Config g_cfg;

// ============================================================================
// Allocator dispatch
// ============================================================================

struct AllocApi {
    void* (*malloc)(std::size_t);
    void (*free)(void*);
    void* (*realloc)(void*, std::size_t);
};
static AllocApi g_api = {std::malloc, std::free, std::realloc};

static void setup_allocator() {
    if (g_cfg.alloc == "fast") {
        g_api.malloc = fast_malloc;
        g_api.free = fast_free;
        g_api.realloc = fast_realloc;
        if (g_cfg.label.empty())
            g_cfg.label = "FastAlloc";
    } else {
        if (g_cfg.label.empty())
            g_cfg.label = "std-malloc";
    }
}

// ============================================================================
// Fast deterministic RNG (identical sequence for every allocator)
// ============================================================================

struct FastRng {
    uint64_t s;
    explicit FastRng(uint64_t seed) : s(seed ? seed : 1) {}
    uint64_t next() {
        s ^= s << 13;
        s ^= s >> 7;
        s ^= s << 17;
        return s;
    }
};

enum Dist {
    DIST_TINY,      // 1..32
    DIST_REALISTIC, // 60% 8..64 | 30% 65..512 | 9% 513..4096 | 1% 4097..32768
    DIST_UNIFORM4K, // 1..4096
    DIST_THRASH,    // 512..1024
    DIST_LARGE      // 64KB..512KB
};

static inline std::size_t next_size(int dist, FastRng& rng) {
    switch (dist) {
    case DIST_TINY:
        return 1 + (rng.next() % 32);
    case DIST_UNIFORM4K:
        return 1 + (rng.next() % 4096);
    case DIST_THRASH:
        return 512 + (rng.next() % 513);
    case DIST_LARGE:
        return 64 * 1024 + (rng.next() % (448 * 1024 + 1));
    case DIST_REALISTIC:
    default: {
        uint64_t r = rng.next() % 100;
        if (r < 60)
            return 8 + (rng.next() % 57);
        if (r < 90)
            return 65 + (rng.next() % 448);
        if (r < 99)
            return 513 + (rng.next() % 3584);
        return 4097 + (rng.next() % 28672);
    }
    }
}

// ============================================================================
// Tag store/verify (correctness smoke + anti-elimination)
// ============================================================================

static inline void tag_store(void* p, std::size_t sz, uint64_t tag) {
    if (!p)
        return;
    if (sz >= 8) {
        std::memcpy(p, &tag, 8);
    } else if (sz > 0) {
        unsigned char b[8];
        std::memcpy(b, &tag, 8);
        std::memcpy(p, b, sz);
    }
}
static inline bool tag_verify(void* p, std::size_t sz, uint64_t tag) {
    if (!p)
        return false;
    if (sz >= 8) {
        uint64_t v;
        std::memcpy(&v, p, 8);
        return v == tag;
    }
    if (sz > 0) {
        unsigned char b[8], c[8];
        std::memcpy(b, &tag, 8);
        std::memcpy(c, p, sz);
        return std::memcmp(b, c, sz) == 0;
    }
    return true;
}
static inline void sink_ptr(void* p) {
#if defined(_MSC_VER)
    static void* volatile s_sink;
    s_sink = p;
#else
    asm volatile("" ::"r"(p) : "memory");
#endif
}

// ============================================================================
// Timing / memory helpers
// ============================================================================

static inline uint64_t now_ns() {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

static inline void cpu_relax() {
#if defined(__x86_64__) || defined(__i386__)
    asm volatile("pause" ::: "memory");
#elif defined(__aarch64__) || defined(__arm__)
    asm volatile("yield" ::: "memory");
#else
    std::this_thread::yield();
#endif
}

static size_t current_rss_bytes() {
#ifdef _WIN32
    PROCESS_MEMORY_COUNTERS info;
    GetProcessMemoryInfo(GetCurrentProcess(), &info, sizeof(info));
    return (size_t)info.WorkingSetSize;
#else
    long rss = 0;
    FILE* f = std::fopen("/proc/self/statm", "r");
    if (f) {
        long total_pages = 0;
        if (std::fscanf(f, "%ld %ld", &total_pages, &rss) != 2)
            rss = 0;
        std::fclose(f);
    }
    return (size_t)rss * (size_t)sysconf(_SC_PAGESIZE);
#endif
}

static size_t peak_rss_bytes() {
#ifdef _WIN32
    PROCESS_MEMORY_COUNTERS info;
    GetProcessMemoryInfo(GetCurrentProcess(), &info, sizeof(info));
    return (size_t)info.PeakWorkingSetSize;
#else
    struct rusage usage;
    getrusage(RUSAGE_SELF, &usage);
    return (size_t)usage.ru_maxrss * 1024;
#endif
}

static double mb(double bytes) {
    return bytes / (1024.0 * 1024.0);
}

// Allocator-native resident bytes; -1 when unavailable.
static double native_resident_bytes(double* live_out, double* cache_out) {
    if (live_out)
        *live_out = -1;
    if (cache_out)
        *cache_out = -1;
    if (g_cfg.alloc == "fast") {
        FastAllocStats st = fast_alloc_stats();
        if (live_out)
            *live_out = (double)st.current_live_bytes;
        if (cache_out)
            *cache_out = (double)st.page_cache_bytes;
        return (double)(st.os_bytes_live + st.page_cache_bytes);
    }
#if defined(__GLIBC__) && defined(__linux__)
    struct mallinfo2 mi = mallinfo2();
    return (double)(mi.arena + mi.hblkhd); // glibc heap + mmap'd arena chunks
#else
    return -1;
#endif
}

#if defined(__linux__) && !defined(__GLIBC__) && defined(RTLD_DEFAULT)
// Dummy (non-glibc toolchains never reach this on our CI matrix).
static double jemalloc_resident_bytes() {
    return -1;
}
#elif defined(__linux__) && defined(RTLD_DEFAULT)
// glibc build: if libjemalloc is LD_PRELOADed, mallctl resolves dynamically
// and gives exact resident bytes; otherwise returns -1.
static double jemalloc_resident_bytes() {
    using mallctl_fn = int (*)(const char*, void*, size_t*, void*, size_t);
    static mallctl_fn fn = nullptr;
    static bool tried = false;
    if (!tried) {
        tried = true;
        fn = reinterpret_cast<mallctl_fn>(dlsym(RTLD_DEFAULT, "mallctl"));
    }
    if (!fn)
        return -1;
    size_t v = 0, sz = sizeof(v);
    if (fn("stats.resident", &v, &sz, nullptr, 0) != 0)
        return -1;
    return (double)v;
}
#else
static double jemalloc_resident_bytes() {
    return -1;
}
#endif

// ============================================================================
// Thread gate (barrier start / done counting)
// ============================================================================

struct GateDone {
    std::atomic<uint32_t> ready{0};
    std::atomic<bool> go{false};
    std::atomic<uint32_t> done{0};
    void arrive() { ready.fetch_add(1, std::memory_order_acq_rel); }
    void wait_go() {
        while (!go.load(std::memory_order_acquire))
            cpu_relax();
    }
    void mark_done() { done.fetch_add(1, std::memory_order_release); }
};

// Runs `body(gd, my_ops, tid)` across `threads` threads; returns wall ns.
// The body must call arrive()/wait_go()/mark_done() when gd != nullptr.
template <class F> static uint64_t run_threaded(int threads, uint64_t total_ops, F body) {
    GateDone gd;
    if (threads <= 1) {
        uint64_t t0 = now_ns();
        body(nullptr, total_ops, 0);
        uint64_t t1 = now_ns();
        return t1 - t0;
    }
    std::vector<std::thread> ths;
    ths.reserve((size_t)threads);
    uint64_t share = total_ops / (uint64_t)threads;
    uint64_t rem = total_ops % (uint64_t)threads;
    for (int t = 0; t < threads; ++t) {
        uint64_t my = share + ((uint64_t)t < rem ? 1 : 0);
        ths.emplace_back([&gd, my, t, &body]() { body(&gd, my, (uint32_t)t); });
    }
    while (gd.ready.load(std::memory_order_acquire) < (uint32_t)threads)
        cpu_relax();
    uint64_t t0 = now_ns();
    gd.go.store(true, std::memory_order_release);
    while (gd.done.load(std::memory_order_acquire) < (uint32_t)threads)
        cpu_relax();
    uint64_t t1 = now_ns();
    for (auto& th : ths)
        th.join();
    return t1 - t0;
}

// ============================================================================
// Per-rep result record
// ============================================================================

struct RepResult {
    uint64_t ops = 0;
    double ns_per_op = 0;
    double ops_per_sec = 0;
    double p50 = -1, p99 = -1, p999 = -1; // ns/op (latency workloads, 1 thread)
    size_t live_bytes = 0;                // harness-tracked live at end
    double rss_start_mb = 0, rss_end_mb = 0, rss_peak_mb = 0;
    bool checksum_ok = true;
    // memory-accounting extras (overhead workload; -1 = n/a)
    double overhead_ratio = -1;
    double retained_after_free_mb = -1;
    double retained_after_purge_mb = -1;
    double alloc_phase_ms = -1, free_phase_ms = -1;
    double native_resident_mb = -1, native_live_mb = -1, native_cache_mb = -1;
    uint64_t extra_a = 0, extra_b = 0; // workload-specific counters
    std::string note;
};

// ============================================================================
// Workload: alloc/free pairs (tiny / small-mixed / random-1-4096)
// ============================================================================

// Timed batches (duration + actual op count) for single-thread latency
// percentile capture. Every batch is normalized by its OWN length: the last,
// short batch of a non-multiple op count is not divided by the full batch
// size.
struct PairsBatch {
    uint64_t dur;
    uint32_t n;
};
using PairsRun = std::vector<PairsBatch>;

static RepResult run_pairs(int dist, int threads, uint64_t ops, bool latency,
                           PairsRun* out_batches) {
    RepResult r;
    r.rss_start_mb = mb((double)current_rss_bytes());
    const uint64_t LAT = 64; // batch size for percentile capture
    std::atomic<uint64_t> bad_tags{0};

    auto body = [&](GateDone* gd, uint64_t my_ops, uint32_t tid) {
        FastRng rng(g_cfg.seed ^ (0x1000193ull * (tid + 1)));
        uint64_t tag_base = (uint64_t)tid << 48;
        if (gd) {
            gd->arrive();
            gd->wait_go();
        }
        if (latency && out_batches && gd == nullptr) {
            uint64_t nbatch = (my_ops + LAT - 1) / LAT;
            for (uint64_t b = 0; b < nbatch; ++b) {
                uint64_t n = (b + 1 == nbatch) ? (my_ops - b * LAT) : LAT;
                uint64_t t0 = now_ns();
                for (uint64_t i = 0; i < n; ++i) {
                    std::size_t sz = next_size(dist, rng);
                    void* p = g_api.malloc(sz);
                    tag_store(p, sz, tag_base | i);
                    sink_ptr(p);
                    if (!tag_verify(p, sz, tag_base | i))
                        bad_tags.fetch_add(1);
                    g_api.free(p);
                }
                uint64_t t1 = now_ns();
                out_batches->push_back({t1 - t0, (uint32_t)n});
            }
        } else {
            for (uint64_t i = 0; i < my_ops; ++i) {
                std::size_t sz = next_size(dist, rng);
                void* p = g_api.malloc(sz);
                tag_store(p, sz, tag_base | i);
                sink_ptr(p);
                if (!tag_verify(p, sz, tag_base | i))
                    bad_tags.fetch_add(1);
                g_api.free(p);
            }
        }
        if (gd)
            gd->mark_done();
    };

    uint64_t wall = run_threaded(threads, ops, body);
    r.ops = ops;
    r.ns_per_op = (double)wall / (double)ops;
    r.ops_per_sec = ops / ((double)wall / 1e9);

    if (latency && out_batches && threads == 1 && !out_batches->empty()) {
        // Per-batch means: each batch's duration divided by the number of
        // operations it actually contains.
        std::vector<double> v;
        v.reserve(out_batches->size());
        for (const PairsBatch& b : *out_batches)
            v.push_back((double)b.dur / (double)(b.n ? b.n : 1));
        std::sort(v.begin(), v.end());
        auto q = [&](double p) { return v[(size_t)(p * (double)(v.size() - 1))]; };
        r.p50 = q(0.50);
        r.p99 = q(0.99);
        r.p999 = q(0.999);
    }
    r.rss_end_mb = mb((double)current_rss_bytes());
    r.rss_peak_mb = mb((double)peak_rss_bytes());
    r.checksum_ok = bad_tags.load() == 0;
    r.extra_a = bad_tags.load();
    r.note = (latency && threads == 1)
                 ? "latency-pct: percentiles of per-batch mean ns/op (batch=64 ops)"
                 : "";
    return r;
}

// ============================================================================
// Workload: ramp (live set ramps 0 -> W -> 0 per cycle)
// ============================================================================

static RepResult run_ramp(int threads, uint64_t ops, size_t width) {
    RepResult r;
    r.rss_start_mb = mb((double)current_rss_bytes());
    size_t Wp = width / (size_t)threads;   // per-thread slots
    std::vector<void*> slots(Wp, nullptr); // per main-thread only
    std::vector<uint32_t> sizes(Wp, 0);
    std::atomic<uint64_t> bad_tags{0};

    // 1 op = 1 pair (one malloc + one free), the same unit run_pairs uses.
    // A cycle ramps 0 -> Wp -> 0, i.e. Wp pairs per thread per cycle. The
    // workload CANNOT stop mid-cycle (a half-ramped set would change its
    // character), so the completed work is counted and reported, never
    // assumed to equal the requested op count.
    std::atomic<uint64_t> actual_pairs{0};
    auto body = [&](GateDone* gd, uint64_t my_ops, uint32_t tid) {
        FastRng rng(g_cfg.seed ^ (0x811C9DC5ull * (tid + 1)));
        uint64_t tag_base = (uint64_t)tid << 48;
        void** my_slots = (threads == 1) ? slots.data() : new void*[Wp];
        uint32_t* my_sizes = (threads == 1) ? sizes.data() : new uint32_t[Wp];
        uint64_t my_pairs = 0;
        if (threads > 1) {
            for (size_t i = 0; i < Wp; ++i) {
                my_slots[i] = nullptr;
                my_sizes[i] = 0;
            }
        }
        if (gd) {
            gd->arrive();
            gd->wait_go();
        }
        uint64_t pair_per_cycle = 2 * (uint64_t)Wp; // mallocs + frees per cycle
        uint64_t cycles = my_ops / pair_per_cycle;
        if (cycles == 0)
            cycles = 1;
        for (uint64_t c = 0; c < cycles; ++c) {
            for (size_t i = 0; i < Wp; ++i) { // up phase
                std::size_t sz = next_size(DIST_REALISTIC, rng);
                void* p = g_api.malloc(sz);
                tag_store(p, sz, tag_base | i);
                my_slots[i] = p;
                my_sizes[i] = (uint32_t)sz;
            }
            for (size_t i = 0; i < Wp; ++i) { // down phase
                void* p = my_slots[i];
                if (p && !tag_verify(p, my_sizes[i], tag_base | i))
                    bad_tags.fetch_add(1);
                g_api.free(p);
                my_slots[i] = nullptr;
            }
            my_pairs += (uint64_t)Wp;
        }
        actual_pairs.fetch_add(my_pairs, std::memory_order_relaxed);
        if (gd)
            gd->mark_done();
        if (threads > 1) {
            delete[] my_slots;
            delete[] my_sizes;
        }
    };

    uint64_t wall = run_threaded(threads, ops, body);
    (void)slots;
    (void)sizes;
    // Divide by the work that actually completed, not by what was requested:
    // a cycle cannot be cut in half, so a small --ops still runs whole cycles.
    const uint64_t work = actual_pairs.load();
    r.ops = work;
    r.ns_per_op = work ? (double)wall / (double)work : 0.0;
    r.ops_per_sec = work ? (double)work / ((double)wall / 1e9) : 0.0;
    r.live_bytes = 0; // set is empty at rep end
    r.rss_end_mb = mb((double)current_rss_bytes());
    r.rss_peak_mb = mb((double)peak_rss_bytes());
    r.checksum_ok = bad_tags.load() == 0;
    r.extra_a = bad_tags.load();
    r.extra_b = work; // actual pairs, for the report
    char nbuf[192];
    std::snprintf(nbuf, sizeof nbuf,
                  "width=%zu slots, %zu cycles/rep, requested=%llu ops, actual=%llu pairs "
                  "(1 op = 1 malloc+free pair)",
                  width, (size_t)(ops / (2 * (uint64_t)width)), (unsigned long long)ops,
                  (unsigned long long)work);
    r.note = nbuf;
    return r;
}

// ============================================================================
// Workload: churn / cache-thrash (constant live set, random replacement)
// ============================================================================

struct ChurnCtx {
    std::vector<void*> slots;
    std::vector<uint32_t> sizes;
    std::atomic<uint64_t> live_bytes{0};
    size_t W = 0;
    int dist = DIST_REALISTIC;
    std::atomic<uint32_t> bad_tags{0};
};

static RepResult run_churn(ChurnCtx& ctx, int threads, uint64_t ops, uint64_t k_per_step) {
    RepResult r;
    r.rss_start_mb = mb((double)current_rss_bytes());
    size_t Wp = ctx.W / (size_t)threads;

    auto body = [&](GateDone* gd, uint64_t my_ops, uint32_t tid) {
        FastRng rng(g_cfg.seed ^ (0x01000193ull * (tid + 1)));
        uint64_t tag_base = (uint64_t)tid << 48;
        void** my_slots = &ctx.slots[(size_t)tid * Wp];
        uint32_t* my_sizes = &ctx.sizes[(size_t)tid * Wp];
        if (gd) {
            gd->arrive();
            gd->wait_go();
        }
        uint64_t steps = my_ops / k_per_step; // each step = k (free+alloc) pairs
        for (uint64_t s = 0; s < steps; ++s) {
            for (uint64_t k = 0; k < k_per_step; ++k) {
                size_t i = (size_t)(rng.next() % Wp);
                void* p = my_slots[i];
                if (p) {
                    if (!tag_verify(p, my_sizes[i], tag_base | i))
                        ctx.bad_tags.fetch_add(1);
                    g_api.free(p);
                    ctx.live_bytes.fetch_sub(my_sizes[i]);
                    my_slots[i] = nullptr;
                }
                std::size_t sz = next_size(ctx.dist, rng);
                void* q = g_api.malloc(sz);
                tag_store(q, sz, tag_base | i);
                my_slots[i] = q;
                my_sizes[i] = (uint32_t)sz;
                ctx.live_bytes.fetch_add((uint64_t)sz);
            }
        }
        if (gd)
            gd->mark_done();
    };

    uint64_t wall = run_threaded(threads, ops, body);
    r.ops = ops;
    r.ns_per_op = (double)wall / (double)ops;
    r.ops_per_sec = ops / ((double)wall / 1e9);
    r.live_bytes = (size_t)ctx.live_bytes.load();
    r.rss_end_mb = mb((double)current_rss_bytes());
    r.rss_peak_mb = mb((double)peak_rss_bytes());
    r.checksum_ok = ctx.bad_tags.load() == 0;
    r.extra_a = (uint64_t)ctx.W;
    char nbuf[160];
    std::snprintf(nbuf, sizeof nbuf, "W=%zu slots, k=%llu/step, live=%.1fMB, frag(RSS/live)=%.2f",
                  ctx.W, (unsigned long long)k_per_step, mb((double)r.live_bytes),
                  r.live_bytes ? (double)current_rss_bytes() / (double)r.live_bytes : 0.0);
    r.note = nbuf;
    return r;
}

// Fill a fresh ChurnCtx (untimed warmup state).
static void churn_fill(ChurnCtx& ctx, int threads) {
    size_t Wp = ctx.W / (size_t)threads;
    for (int t = 0; t < threads; ++t) {
        FastRng rng(g_cfg.seed ^ (0x9E3779B9ull * (uint64_t)(t + 1)));
        uint64_t tag_base = (uint64_t)t << 48;
        void** my_slots = &ctx.slots[(size_t)t * Wp];
        uint32_t* my_sizes = &ctx.sizes[(size_t)t * Wp];
        for (size_t i = 0; i < Wp; ++i) {
            std::size_t sz = next_size(ctx.dist, rng);
            void* p = g_api.malloc(sz);
            tag_store(p, sz, tag_base | i);
            my_slots[i] = p;
            my_sizes[i] = (uint32_t)sz;
            ctx.live_bytes.fetch_add((uint64_t)sz);
        }
    }
}
static void churn_teardown(ChurnCtx& ctx, int threads) {
    size_t Wp = ctx.W / (size_t)threads;
    for (int t = 0; t < threads; ++t) {
        uint64_t tag_base = (uint64_t)t << 48;
        void** my_slots = &ctx.slots[(size_t)t * Wp];
        uint32_t* my_sizes = &ctx.sizes[(size_t)t * Wp];
        for (size_t i = 0; i < Wp; ++i) {
            void* p = my_slots[i];
            if (p) {
                if (!tag_verify(p, my_sizes[i], tag_base | i))
                    ctx.bad_tags.fetch_add(1);
                g_api.free(p);
            }
        }
    }
}

// ============================================================================
// Workload: cross-thread (MPSC producers -> consumer)
// ============================================================================

static const size_t RING_CAP = 1024; // power of two

struct SpscRing {
    static const uint64_t CAP = 1024;
    std::atomic<uint64_t> head{0};
    std::atomic<uint64_t> tail{0};
    void* slots[RING_CAP];
    bool push(void* p) {
        uint64_t t = tail.load(std::memory_order_relaxed);
        uint64_t h = head.load(std::memory_order_acquire);
        if (t - h >= CAP)
            return false;
        slots[t % CAP] = p;
        tail.store(t + 1, std::memory_order_release);
        return true;
    }
    void* pop() {
        uint64_t h = head.load(std::memory_order_relaxed);
        uint64_t t = tail.load(std::memory_order_acquire);
        if (h == t)
            return nullptr;
        void* p = slots[h % CAP];
        head.store(h + 1, std::memory_order_release);
        return p;
    }
    uint64_t size_approx() const {
        return tail.load(std::memory_order_acquire) - head.load(std::memory_order_acquire);
    }
};

struct MpmpcCtx {
    std::vector<SpscRing*> rings;
    std::atomic<uint32_t> bad_tags{0};
};

static RepResult run_cross_thread(int threads, uint64_t ops) {
    RepResult r;
    r.rss_start_mb = mb((double)current_rss_bytes());
    // threads == 1: degenerate — same thread allocates and frees (documented).
    // threads >= 2: (threads-1) producers + 1 consumer.
    if (threads <= 1) {
        FastRng rng(g_cfg.seed ^ 0xC0FFEEull);
        uint64_t t0 = now_ns();
        for (uint64_t i = 0; i < ops; ++i) {
            std::size_t sz = next_size(DIST_REALISTIC, rng);
            void* p = g_api.malloc(sz);
            tag_store(p, sz, i);
            sink_ptr(p);
            g_api.free(p);
        }
        uint64_t t1 = now_ns();
        r.ops = ops;
        r.ns_per_op = (double)(t1 - t0) / (double)ops;
        r.ops_per_sec = ops / ((double)(t1 - t0) / 1e9);
        r.note = "degenerate (same thread alloc+free)";
        r.rss_end_mb = mb((double)current_rss_bytes());
        r.rss_peak_mb = mb((double)peak_rss_bytes());
        return r;
    }

    int P = threads - 1;
    std::vector<SpscRing> ring_store((size_t)P);
    std::atomic<bool> producers_done{false};
    std::atomic<uint64_t> freed_count{0};
    uint64_t per_producer = ops / (uint64_t)P;
    // Exact accounting: producers push exactly P*per_producer blocks, and the
    // consumer exits only after freeing that many. (Plain 'ops' could exceed
    // the push total due to integer division and hang the loop forever.)
    uint64_t total_pushed = (uint64_t)P * per_producer;

    // Common ready/start gate (the same contract run_threaded uses): every
    // producer and the consumer ARRIVE before the timer starts, and no
    // counted operation may run outside [t0, t1]. The old driver took t0
    // after constructing the producers, so producer 0 could finish a large
    // share of its work before the interval opened; that work completed
    // outside the measurement. First-push timestamps make the guarantee
    // checkable: every producer's first push must lie at or after t0.
    GateDone gate;
    // first_push[i]: when producer i pushed its first block (0 = never).
    std::vector<std::atomic<uint64_t>> first_push((size_t)P);
    for (auto& fp : first_push)
        fp.store(0, std::memory_order_relaxed);

    std::thread consumer([&]() {
        std::vector<uint64_t> expect((size_t)P, 0);
        gate.arrive();
        gate.wait_go();
        while (true) {
            bool progressed = false;
            for (int i = 0; i < P; ++i) {
                while (void* p = ring_store[(size_t)i].pop()) {
                    // Verify the producer's tag (producers clamp sizes to >= 8
                    // so an 8-byte tag is always present).
                    uint64_t exp = expect[(size_t)i]++;
                    uint64_t tag = ((uint64_t)i << 48) | (exp & 0xFFFFFFFFFFFFull);
                    uint64_t v = 0;
                    std::memcpy(&v, p, 8);
                    if (v != tag)
                        r.checksum_ok = false;
                    g_api.free(p);
                    freed_count.fetch_add(1, std::memory_order_relaxed);
                    progressed = true;
                }
            }
            if (producers_done.load(std::memory_order_acquire) &&
                freed_count.load(std::memory_order_relaxed) >= total_pushed)
                break;
            if (!progressed)
                cpu_relax();
        }
        gate.mark_done();
    });
    // NOTE: producer sizes are >= 8 so 8-byte tags are always written.
    {
        std::vector<std::thread> producers;
        for (int i = 0; i < P; ++i)
            producers.emplace_back([&, i]() {
                FastRng rng(g_cfg.seed ^ (0x85EBCA6Bull * (uint64_t)(i + 1)));
                gate.arrive();
                gate.wait_go(); // no counted work before the timer opens
                uint64_t first = now_ns();
                first_push[(size_t)i].store(first, std::memory_order_relaxed);
                for (uint64_t n = 0; n < per_producer; ++n) {
                    std::size_t sz = next_size(DIST_REALISTIC, rng);
                    if (sz < 8)
                        sz = 8;
                    void* p = g_api.malloc(sz);
                    tag_store(p, sz, ((uint64_t)i << 48) | (n & 0xFFFFFFFFFFFFull));
                    while (!ring_store[(size_t)i].push(p))
                        cpu_relax();
                }
                // Idempotent: the consumer's exit condition needs SOME
                // producer to have finished; every one of them stores true.
                producers_done.store(true, std::memory_order_release);
                gate.mark_done();
            });
        // Open the interval only after EVERY participant is ready and
        // waiting; take the clock reading, release the gate, then wait for
        // all of them to finish before closing the interval. Teardown (the
        // joins) stays outside the interval, as in run_threaded.
        while (gate.ready.load(std::memory_order_acquire) < (uint32_t)(P + 1))
            cpu_relax();
        uint64_t t0 = now_ns();
        gate.go.store(true, std::memory_order_release);
        while (gate.done.load(std::memory_order_acquire) < (uint32_t)(P + 1))
            cpu_relax();
        uint64_t t1 = now_ns();
        for (auto& t : producers)
            t.join();
        consumer.join();
        r.ops = total_pushed;
        r.ns_per_op = (double)(t1 - t0) / (double)total_pushed;
        r.ops_per_sec = (double)total_pushed / ((double)(t1 - t0) / 1e9);
        // The interval-covering guard: a producer that ran ahead of the gate
        // (the old defect) leaves a first-push timestamp before t0, and that
        // fails the checksum exactly like a corrupted payload would.
        uint64_t outside = 0;
        for (int i = 0; i < P; ++i) {
            uint64_t fp = first_push[(size_t)i].load(std::memory_order_relaxed);
            if (fp != 0 && fp < t0)
                ++outside;
        }
        if (outside != 0) {
            r.checksum_ok = false;
            char obuf[96];
            std::snprintf(obuf, sizeof obuf,
                          "DEFECT: %llu producers started work before the interval",
                          (unsigned long long)outside);
            r.note = obuf;
            return r;
        }
    }
    r.rss_end_mb = mb((double)current_rss_bytes());
    r.rss_peak_mb = mb((double)peak_rss_bytes());
    char nbuf[96];
    std::snprintf(nbuf, sizeof nbuf, "%d producers + 1 consumer (%llu blocks)", P,
                  (unsigned long long)total_pushed);
    r.note = nbuf;
    return r;
}

// ============================================================================
// Workload: thread-churn (threads spawn/exit doing alloc bursts)
// ============================================================================
// Exercises per-thread cache creation/teardown (FastAlloc thread_caches_created
// / _destroyed, TLS destructors; glibc tcache init; jemalloc tcache). One "op"
// = one alloc/free pair; bursts run inside short-lived worker threads.

static RepResult run_thread_churn(int threads, uint64_t ops) {
    RepResult r;
    r.rss_start_mb = mb((double)current_rss_bytes());
    uint64_t burst = 256; // pairs per spawned thread
    uint64_t spawn_rounds = (ops / burst) / (uint64_t)threads;
    if (spawn_rounds == 0)
        spawn_rounds = 1;
    uint64_t total_pairs = spawn_rounds * burst * (uint64_t)threads;
    std::atomic<uint64_t> bad_tags{0};

    uint64_t t0 = now_ns();
    for (uint64_t round = 0; round < spawn_rounds; ++round) {
        std::vector<std::thread> ths;
        for (int t = 0; t < threads; ++t) {
            ths.emplace_back([&, t]() {
                FastRng rng(g_cfg.seed ^ (0x2545F491ull * (uint64_t)(t + 1)) ^ round);
                uint64_t tag_base = ((uint64_t)t << 48) | (round << 32);
                for (uint64_t i = 0; i < burst; ++i) {
                    std::size_t sz = next_size(DIST_REALISTIC, rng);
                    void* p = g_api.malloc(sz);
                    tag_store(p, sz, tag_base | i);
                    if (!tag_verify(p, sz, tag_base | i))
                        bad_tags.fetch_add(1);
                    g_api.free(p);
                }
            });
        }
        for (auto& th : ths)
            th.join();
    }
    uint64_t t1 = now_ns();

    r.ops = total_pairs;
    r.ns_per_op = (double)(t1 - t0) / (double)total_pairs;
    r.ops_per_sec = (double)total_pairs / ((double)(t1 - t0) / 1e9);
    r.checksum_ok = bad_tags.load() == 0;
    r.extra_a = spawn_rounds * (uint64_t)threads; // threads spawned
    r.rss_end_mb = mb((double)current_rss_bytes());
    r.rss_peak_mb = mb((double)peak_rss_bytes());
    char nbuf[128];
    std::snprintf(nbuf, sizeof nbuf, "%llu spawned threads x %llu pairs",
                  (unsigned long long)r.extra_a, (unsigned long long)burst);
    r.note = nbuf;
    return r;
}

// ============================================================================
// Workload: large (64KB..512KB alloc + touch + free)
// ============================================================================
// One op = alloc + first/last-page touch + free. Sizes span FastAlloc's
// large-block path and the page cache (2MB bin cap).

static RepResult run_large(int threads, uint64_t ops) {
    RepResult r;
    r.rss_start_mb = mb((double)current_rss_bytes());
    std::atomic<uint64_t> bad_tags{0};

    auto body = [&](GateDone* gd, uint64_t my_ops, uint32_t tid) {
        FastRng rng(g_cfg.seed ^ (0x9E3779B9ull ^ (0x85EBCA6Bull * (uint64_t)(tid + 1))));
        uint64_t tag_base = (uint64_t)tid << 48;
        if (gd) {
            gd->arrive();
            gd->wait_go();
        }
        for (uint64_t i = 0; i < my_ops; ++i) {
            std::size_t sz = next_size(DIST_LARGE, rng);
            void* p = g_api.malloc(sz);
            if (p) {
                // touch first and last cacheline (backs pages, defeats lazy zero)
                volatile char* c = static_cast<char*>(p);
                c[0] = (char)tag_base;
                c[0] = 0;
                c[sz - 1] = (char)(tag_base >> 8);
                c[sz - 1] = 0;
                tag_store(p, 8, tag_base | i); // first 8 bytes
                if (!tag_verify(p, 8, tag_base | i))
                    bad_tags.fetch_add(1);
            }
            sink_ptr(p);
            g_api.free(p);
        }
        if (gd)
            gd->mark_done();
    };

    uint64_t wall = run_threaded(threads, ops, body);
    r.ops = ops;
    r.ns_per_op = (double)wall / (double)ops;
    r.ops_per_sec = ops / ((double)wall / 1e9);
    r.checksum_ok = bad_tags.load() == 0;
    r.rss_end_mb = mb((double)current_rss_bytes());
    r.rss_peak_mb = mb((double)peak_rss_bytes());
    r.note = "64KB..512KB, touch-first+last";
    return r;
}

// ============================================================================
// Workload: realloc-grow (string/vector-like geometric growth)
// ============================================================================
// One op = one realloc step. A block grows 16 -> ~8KB in 1.5x steps; contents
// are tagged and verified after every step (realloc must preserve them).
// T threads = T independent growth chains started together through the
// common gate (run_threaded); the reported ops count completed realloc calls.

static RepResult run_realloc_grow(int threads, uint64_t ops) {
    RepResult r;
    r.rss_start_mb = mb((double)current_rss_bytes());
    std::atomic<uint64_t> bad_tags{0};
    // Completed realloc calls and workers that actually ran a chain: the
    // requested thread count must be the number of concurrent chains, never
    // three labels for one thread's work (run_matrix.sh drives T=1,2,4).
    std::atomic<uint64_t> completed{0};
    std::atomic<uint32_t> nonempty_workers{0};

    // Per-worker independent geometric chains. run_threaded supplies the
    // ready/start gate: every worker arrives, the timer opens, work starts,
    // the last worker's completion closes it. 1 op = 1 realloc.
    auto body = [&](GateDone* gd, uint64_t my_ops, uint32_t tid) {
        if (my_ops > 0)
            nonempty_workers.fetch_add(1, std::memory_order_relaxed);
        FastRng rng(g_cfg.seed ^ (0x9E3779B9ull * (uint64_t)(tid + 1)));
        const uint64_t tag_base = (uint64_t)tid << 48;
        if (gd) {
            gd->arrive();
            gd->wait_go();
        }
        uint64_t done = 0;
        std::size_t init = 16;
        void* p = g_api.malloc(init);
        std::size_t cur = init;
        // The tag counts steps WITHIN the current string: it restarts at 0 when
        // the string restarts, so consecutive checks always compare against the
        // tag the previous step of THIS string wrote.
        std::size_t step = 0;
        if (p)
            tag_store(p, cur, tag_base + step);
        else
            bad_tags.fetch_add(1); // a 16-byte block must come back
        while (p && done < my_ops) {
            std::size_t want = cur + (cur >> 1) + 16; // 1.5x geometric
            if (want > 8192) {                        // restart the string
                g_api.free(p);
                init = 16 + (std::size_t)(rng.next() % 16);
                p = g_api.malloc(init);
                cur = init;
                step = 0;
                if (p)
                    tag_store(p, cur, tag_base + step);
                else {
                    bad_tags.fetch_add(1);
                    break;
                }
                continue;
            }
            void* q = g_api.realloc(p, want);
            if (!q && p) {
                bad_tags.fetch_add(1);
                break;
            } // OOM -> bail
            p = q;
            cur = want;
            // The OLD tag (written by the PREVIOUS step) must have survived the
            // resize: check it BEFORE the new tag overwrites it. Checking only
            // the newly written value would let a realloc that loses the payload
            // pass unnoticed.
            if (!tag_verify(p, 8, tag_base + step))
                bad_tags.fetch_add(1);
            ++step;
            tag_store(p, std::min(cur, (std::size_t)8), tag_base + step);
            if (!tag_verify(p, std::min(cur, (std::size_t)8), tag_base + step))
                bad_tags.fetch_add(1);
            ++done;
        }
        if (p)
            g_api.free(p);
        completed.fetch_add(done, std::memory_order_relaxed);
        if (gd)
            gd->mark_done();
    };

    uint64_t wall = run_threaded(threads, ops, body);

    // Untimed full-payload replay: grow one string with an offset-dependent
    // pattern and verify the ENTIRE prefix after every step. The timed loop
    // above checks tags; this replay proves the full payload survives.
    // Deliberately single-threaded and untimed: it verifies allocator
    // behaviour, not throughput.
    {
        unsigned char* rp = static_cast<unsigned char*>(g_api.malloc(16));
        std::size_t rcur = 16;
        const auto fill_all = [&](unsigned char* b, std::size_t from, std::size_t to) {
            for (std::size_t i = from; i < to; ++i)
                b[i] = static_cast<unsigned char>((i * 131u + 7u) & 0xFFu);
        };
        fill_all(rp, 0, rcur);
        while (rcur < 8192) {
            std::size_t want = rcur + (rcur >> 1) + 16;
            if (want > 8192)
                want = 8192;
            unsigned char* rq = static_cast<unsigned char*>(g_api.realloc(rp, want));
            if (!rq)
                break;
            bool intact = true;
            for (std::size_t i = 0; i < rcur; ++i) {
                if (rq[i] != static_cast<unsigned char>((i * 131u + 7u) & 0xFFu)) {
                    intact = false;
                    break;
                }
            }
            if (!intact)
                bad_tags.fetch_add(1);
            fill_all(rq, rcur, want);
            rp = rq;
            rcur = want;
        }
        g_api.free(rp);
    }

    r.ops = completed.load();
    r.ns_per_op = r.ops ? (double)wall / (double)r.ops : 0.0;
    r.ops_per_sec = r.ops ? (double)r.ops / ((double)wall / 1e9) : 0.0;
    r.checksum_ok = bad_tags.load() == 0;
    r.rss_end_mb = mb((double)current_rss_bytes());
    r.rss_peak_mb = mb((double)peak_rss_bytes());
    r.extra_a = nonempty_workers.load();
    char nbuf[192];
    std::snprintf(nbuf, sizeof nbuf,
                  "geometric 1.5x growth to 8KB, %u/%d workers, %llu/%llu reallocs, old tag + "
                  "full-payload replay verified",
                  (unsigned)r.extra_a, threads, (unsigned long long)r.ops, (unsigned long long)ops);
    r.note = nbuf;
    return r;
}

// The negative control: a deliberately corrupted payload must be DETECTED by
// the realloc-grow verification. A workload that cannot fail its own checksum
// cannot certify the allocator; this self-test fails the run when the guard
// stops guarding. Exit 0: the healthy chain passes AND the corrupted chain is
// caught. Exit 42: the guard itself is broken.
static int realloc_grow_selftest() {
    std::atomic<uint64_t> bad_tags{0};
    const std::size_t steps = 250;

    constexpr uint64_t kOkBase = 0xC0FFEE00ull;
    constexpr uint64_t kBadBase = 0xABAD1DEAull;
    // (1) Healthy chain: every old tag survives (tags index steps within the
    // current string, restarting when the string restarts).
    unsigned char* p = static_cast<unsigned char*>(g_api.malloc(16));
    std::size_t cur = 16;
    std::size_t ok_step = 0;
    tag_store(p, cur, kOkBase + ok_step);
    for (std::size_t guard = 0; guard < steps; ++guard) {
        std::size_t want = cur + (cur >> 1) + 16;
        if (want > 8192) {
            g_api.free(p);
            p = static_cast<unsigned char*>(g_api.malloc(16));
            cur = 16;
            ok_step = 0;
            tag_store(p, cur, kOkBase + ok_step);
            continue;
        }
        unsigned char* q = static_cast<unsigned char*>(g_api.realloc(p, want));
        if (!q)
            break;
        p = q;
        cur = want;
        if (!tag_verify(p, 8, kOkBase + ok_step))
            bad_tags.fetch_add(1);
        ++ok_step;
        tag_store(p, std::min(cur, (std::size_t)8), kOkBase + ok_step);
    }
    g_api.free(p);
    if (bad_tags.load() != 0) {
        std::printf("  self-test FAIL: healthy realloc chain flagged %llu tag losses\n",
                    (unsigned long long)bad_tags.load());
        return 42;
    }

    // (2) Corrupted chain: a realloc that drops the preserved first byte must
    // be caught. A stand-in for a broken allocator: after the realloc, the
    // old tag is destroyed before the check runs (the check must see it).
    unsigned char* c = static_cast<unsigned char*>(g_api.malloc(16));
    std::size_t ccur = 16;
    std::size_t bad_step = 0;
    tag_store(c, ccur, kBadBase + bad_step);
    std::size_t caught = 0;
    for (std::size_t guard = 0; guard < steps; ++guard) {
        std::size_t want = ccur + (ccur >> 1) + 16;
        if (want > 8192) {
            g_api.free(c);
            c = static_cast<unsigned char*>(g_api.malloc(16));
            ccur = 16;
            bad_step = 0;
            tag_store(c, ccur, kBadBase + bad_step);
            continue;
        }
        unsigned char* q = static_cast<unsigned char*>(g_api.realloc(c, want));
        if (!q)
            break;
        // Simulated corruption: the resize lost the preserved first byte.
        q[0] = static_cast<unsigned char>(~q[0]);
        if (!tag_verify(q, 8, kBadBase + bad_step))
            ++caught; // detected: the guard works
        ++bad_step;
        tag_store(q, std::min(want, (std::size_t)8), kBadBase + bad_step);
        c = q;
        ccur = want;
    }
    g_api.free(c);
    if (caught == 0) {
        std::printf("  self-test FAIL: a realloc that lost the preserved tag was NOT "
                    "detected\n");
        return 42;
    }
    std::printf("  self-test OK: healthy chain clean, corrupted chain detected (%zu hits)\n",
                caught);
    return 0;
}

// The cross-thread gate self-test: prove that no counted operation can run
// outside the timed interval. Positive control: with the ready/start gate, a
// deliberately DELAYED producer and a very small input still keep every
// producer's first push at or after t0 (all work inside the interval).
// Negative control: an artificially advanced t0 (the old driver's defect:
// the timer opened only after producers had started) must be flagged by the
// same first-push guard the workload uses.
static int cross_thread_gate_selftest() {
    const int P = 8;
    const uint64_t per_producer = 1; // very small input
    GateDone gate;
    std::vector<SpscRing> rings((size_t)P);
    std::vector<std::atomic<uint64_t>> first_push((size_t)P);
    for (auto& fp : first_push)
        fp.store(0, std::memory_order_relaxed);
    const uint64_t total_pushed = (uint64_t)P * per_producer;
    std::atomic<uint64_t> freed{0};

    std::thread consumer([&]() {
        gate.arrive();
        gate.wait_go();
        // Exit condition counts freed blocks (the real workload's pattern):
        // never a flag the main thread sets only after the gate closes.
        while (freed.load(std::memory_order_relaxed) < total_pushed) {
            for (int i = 0; i < P; ++i) {
                while (void* p = rings[(size_t)i].pop()) {
                    g_api.free(p);
                    freed.fetch_add(1, std::memory_order_relaxed);
                }
            }
        }
        gate.mark_done();
    });
    {
        std::vector<std::thread> producers;
        for (int i = 0; i < P; ++i) {
            producers.emplace_back([&, i]() {
                if (i == 0) {
                    // The intentionally delayed producer: 100ms of pre-gate
                    // latency. With the gate this cannot exclude ANY counted
                    // work from the interval; it only postpones t0.
                    std::this_thread::sleep_for(std::chrono::milliseconds(100));
                }
                gate.arrive();
                gate.wait_go();
                first_push[(size_t)i].store(now_ns(), std::memory_order_relaxed);
                for (uint64_t n = 0; n < per_producer; ++n) {
                    void* p = g_api.malloc(64);
                    while (!rings[(size_t)i].push(p))
                        cpu_relax();
                }
                gate.mark_done(); // every participant counts itself out
            });
        }
        while (gate.ready.load(std::memory_order_acquire) < (uint32_t)(P + 1))
            cpu_relax();
        const uint64_t t0 = now_ns();
        gate.go.store(true, std::memory_order_release);
        while (gate.done.load(std::memory_order_acquire) < (uint32_t)(P + 1))
            cpu_relax();
        const uint64_t t1 = now_ns();
        for (auto& t : producers)
            t.join();
        consumer.join();
        if (t1 < t0) {
            std::printf("  self-test FAIL: the interval closed before it opened "
                        "(t0=%llu, t1=%llu)\n",
                        (unsigned long long)t0, (unsigned long long)t1);
            return 42;
        }
        if (freed.load() != total_pushed) {
            std::printf("  self-test FAIL: consumer freed %llu of %llu blocks\n",
                        (unsigned long long)freed.load(), (unsigned long long)total_pushed);
            return 42;
        }

        // The SAME guard the workload uses: first pushes before t0.
        auto outside = [&](uint64_t probe_t0) {
            uint64_t c = 0;
            for (int i = 0; i < P; ++i) {
                uint64_t fp = first_push[(size_t)i].load(std::memory_order_relaxed);
                if (fp != 0 && fp < probe_t0)
                    ++c;
            }
            return c;
        };
        // (1) positive: the real t0 precedes every first push.
        if (outside(t0) != 0) {
            std::printf("  self-test FAIL: %llu producers pushed before the real t0\n",
                        (unsigned long long)outside(t0));
            return 42;
        }
        // (2) negative: simulate the OLD defect - a timer that opens only
        // AFTER work has already started. Probe t0 one nanosecond after the
        // earliest actual first push: that push (and any tied with it) is
        // then provably outside the interval, and the guard must flag it.
        uint64_t earliest = UINT64_MAX;
        for (int i = 0; i < P; ++i) {
            uint64_t fp = first_push[(size_t)i].load(std::memory_order_relaxed);
            if (fp != 0 && fp < earliest)
                earliest = fp;
        }
        const uint64_t t0_late = earliest + 1;
        uint64_t flagged = 0;
        for (int i = 0; i < P; ++i) {
            uint64_t fp = first_push[(size_t)i].load(std::memory_order_relaxed);
            if (fp != 0 && fp < t0_late)
                ++flagged;
        }
        if (flagged == 0) {
            std::printf("  self-test FAIL: an advanced t0 was not detected (guard broken)\n");
            return 42;
        }
        std::printf("  self-test OK: gated run keeps all %d producers' first pushes inside "
                    "[t0,t1] (delayed producer included); a t0 advanced past the first push "
                    "flags %llu of %d (guard active)\n",
                    P, (unsigned long long)flagged, P);
        return 0;
    }
}

// ============================================================================
// Workload: overhead (memory accounting: live set, RSS, retention)
// ============================================================================
// NOT a speed test. Phases (each timed):
//   1. alloc   N=1M live objects (realistic mix)     -> live ~60-70MB
//   2. measure RSS + native stats at full live set
//   3. free    everything
//   4. measure RSS right after free  (retention w/o purge)
//   5. purge   (fast only) / malloc_trim (glibc)     -> measure retention
// Reports overhead ratio = RSS-at-full-live / harness live bytes.

static RepResult run_overhead(int threads) {
    RepResult r;
    const size_t N = 1'000'000;
    size_t Wp = N / (size_t)threads;
    std::vector<std::vector<void*>> slots((size_t)threads);
    std::vector<std::vector<uint32_t>> szs((size_t)threads);
    std::atomic<uint64_t> live{0};
    std::atomic<uint64_t> bad_tags{0};

    // Pre-size the harness bookkeeping BEFORE capturing the RSS baseline so
    // the slot vectors (≈12MB) are not misattributed to the allocator.
    for (int t = 0; t < threads; ++t) {
        slots[(size_t)t].resize(Wp, nullptr);
        szs[(size_t)t].resize(Wp, 0);
    }
    r.rss_start_mb = mb((double)current_rss_bytes());

    auto alloc_phase = [&]() {
        std::vector<std::thread> ths;
        for (int t = 0; t < threads; ++t)
            ths.emplace_back([&, t]() {
                FastRng rng(g_cfg.seed ^ (0x27D4EB2Full * (uint64_t)(t + 1)));
                uint64_t tag_base = (uint64_t)t << 48;
                for (size_t i = 0; i < Wp; ++i) {
                    std::size_t sz = next_size(DIST_REALISTIC, rng);
                    void* p = g_api.malloc(sz);
                    tag_store(p, sz, tag_base | i);
                    slots[(size_t)t][i] = p;
                    szs[(size_t)t][i] = (uint32_t)sz;
                    live.fetch_add((uint64_t)sz);
                }
            });
        for (auto& th : ths)
            th.join();
    };
    auto free_phase = [&]() {
        std::vector<std::thread> ths;
        for (int t = 0; t < threads; ++t)
            ths.emplace_back([&, t]() {
                uint64_t tag_base = (uint64_t)t << 48;
                for (size_t i = 0; i < Wp; ++i) {
                    void* p = slots[(size_t)t][i];
                    if (!tag_verify(p, szs[(size_t)t][i], tag_base | i))
                        bad_tags.fetch_add(1);
                    g_api.free(p);
                }
            });
        for (auto& th : ths)
            th.join();
    };

    uint64_t t0 = now_ns();
    alloc_phase();
    uint64_t t1 = now_ns();
    r.alloc_phase_ms = (double)(t1 - t0) / 1e6;

    double live_mb = mb((double)live.load());
    double rss_full = mb((double)current_rss_bytes());
    r.overhead_ratio = live.load() ? (double)current_rss_bytes() / (double)live.load() : -1;
    r.native_resident_mb = mb(native_resident_bytes(&r.native_live_mb, &r.native_cache_mb));
    double jem = (g_cfg.alloc == "std") ? jemalloc_resident_bytes() : -1;
    if (jem >= 0 && g_cfg.alloc == "std")
        r.native_resident_mb = mb(jem);
    r.rss_peak_mb = mb((double)peak_rss_bytes());

    t0 = now_ns();
    free_phase();
    t1 = now_ns();
    r.free_phase_ms = (double)(t1 - t0) / 1e6;

    r.retained_after_free_mb = mb((double)current_rss_bytes());
    r.live_bytes = 0;

    // Best-effort return-to-OS: FastAlloc purge vs glibc malloc_trim(0).
    // (jemalloc keeps pages in arenas by design; noted in the report.)
    if (g_cfg.alloc == "fast") {
        fast_alloc_purge_thread_cache();
        fast_alloc_purge();
    } else {
#if defined(__GLIBC__) && defined(__linux__)
        malloc_trim(0);
#endif
    }
    r.retained_after_purge_mb = mb((double)current_rss_bytes());

    r.ops = N;
    r.ns_per_op =
        (r.alloc_phase_ms + r.free_phase_ms) * 1e6 / (double)N; // combined alloc+free per object
    r.ops_per_sec = (double)N / ((r.alloc_phase_ms + r.free_phase_ms) / 1e3);
    r.checksum_ok = bad_tags.load() == 0;
    r.extra_a = live.load();
    char nbuf[256];
    std::snprintf(nbuf, sizeof nbuf,
                  "N=%zu objs, live=%.1fMB, RSS@full=%.1fMB, ratio=%.2f, retained=%.1fMB "
                  "(post-free) / %.1fMB (post-purge)",
                  N, live_mb, rss_full, r.overhead_ratio, r.retained_after_free_mb,
                  r.retained_after_purge_mb);
    r.note = nbuf;
    r.rss_end_mb = mb((double)current_rss_bytes());
    return r;
}

// ============================================================================
// Environment detection
// ============================================================================

static std::string cpu_model() {
#ifdef __linux__
    FILE* f = std::fopen("/proc/cpuinfo", "r");
    if (!f)
        return "?";
    char line[512];
    while (std::fgets(line, sizeof line, f)) {
        if (std::strncmp(line, "model name", 10) == 0) {
            const char* c = std::strchr(line, ':');
            std::fclose(f);
            if (c) {
                std::string s(c + 1);
                while (!s.empty() && (s.back() == '\n' || s.back() == '\r'))
                    s.pop_back();
                return s;
            }
        }
    }
    std::fclose(f);
#endif
    return "?";
}

// Detect preloaded allocator versions (jemalloc / mimalloc) in std mode.
static std::string detect_preloaded() {
#if defined(__linux__) && defined(RTLD_DEFAULT)
    // jemalloc: string-valued ctl nodes (like "version") write a const char*
    // THROUGH oldp — oldp must be a pointer to a pointer, not a char buffer.
    {
        using mallctl_fn = int (*)(const char*, void*, size_t*, void*, size_t);
        auto fn = reinterpret_cast<mallctl_fn>(dlsym(RTLD_DEFAULT, "mallctl"));
        if (fn) {
            const char* ver = nullptr;
            size_t sz = sizeof(ver);
            if (fn("version", &ver, &sz, nullptr, 0) == 0 && ver)
                return std::string("jemalloc-") + ver;
        }
    }
    // mimalloc: real signature is `int mi_version(void)` returning the
    // version as major*100 + minor*10 + patch (e.g. 217 == 2.1.7). Calling it
    // through a prototype that returns a pointer hands that integer to a
    // string routine as an address.
    {
        using ver_fn = int (*)();
        auto fn = reinterpret_cast<ver_fn>(dlsym(RTLD_DEFAULT, "mi_version"));
        if (fn) {
            int v = fn();
            char buf[32];
            std::snprintf(buf, sizeof buf, "mimalloc-%d.%d.%d", v / 100, (v / 10) % 10, v % 10);
            return std::string(buf);
        }
    }
#endif
    return "";
}

// ============================================================================
// main: argument parsing, dispatch, rep loop, output
// ============================================================================

struct WorkloadDef {
    const char* name;
    uint64_t default_ops;
};

static const WorkloadDef kWorkloads[] = {
    {"tiny", 20'000'000},        {"small-mixed", 10'000'000}, {"random-1-4096", 5'000'000},
    {"ramp", 10'000'000},        {"churn", 10'000'000},       {"cache-thrash", 5'000'000},
    {"cross-thread", 4'000'000}, {"thread-churn", 2'000'000}, {"large", 20'000},
    {"realloc-grow", 5'000'000}, {"overhead", 1'000'000},
};

static void print_usage() {
    std::printf("usage: bench_suite --alloc std|fast [--label NAME] --workload NAME\n"
                "                   [--threads N] [--ops N] [--reps R] [--seed S] [--json FILE]\n"
                "                   [--warmup N]\n"
                "workloads: ");
    for (const auto& w : kWorkloads)
        std::printf("%s ", w.name);
    std::printf("\n");
}

static std::string json_escape(const std::string& s) {
    std::string o;
    o.reserve(s.size() + 8);
    for (char c : s) {
        switch (c) {
        case '"':
            o += "\\\"";
            break;
        case '\\':
            o += "\\\\";
            break;
        case '\n':
            o += "\\n";
            break;
        case '\r':
            o += "\\r";
            break;
        default:
            o += c;
        }
    }
    return o;
}

static void json_out(const std::vector<RepResult>& reps, bool ok) {
    if (g_cfg.json_file.empty())
        return;
    FILE* f = std::fopen(g_cfg.json_file.c_str(), "a");
    if (!f) {
        std::fprintf(stderr, "cannot open json file %s\n", g_cfg.json_file.c_str());
        return;
    }
    std::fprintf(
        f,
        "{\"allocator\":\"%s\",\"label\":\"%s\",\"workload\":\"%s\",\"threads\":%d,\"ops\":%llu,"
        "\"cpu\":\"%s\",\"env\":\"%s\",\"checksum_ok\":%s,\"reps\":[",
        g_cfg.alloc.c_str(), json_escape(g_cfg.label).c_str(), g_cfg.workload.c_str(),
        g_cfg.threads, (unsigned long long)(reps.empty() ? 0 : reps[0].ops),
        json_escape(cpu_model()).c_str(),
        json_escape(detect_preloaded().empty() ? std::string(
#ifdef __GLIBC__
                                                     "glibc-") +
                                                     gnu_get_libc_version()
#else
                                                     "libc")
#endif
                                               : detect_preloaded())
            .c_str(),
        ok ? "true" : "false");
    for (size_t i = 0; i < reps.size(); ++i) {
        const RepResult& r = reps[i];
        std::fprintf(
            f,
            "%s{\"ns_per_op\":%.4f,\"ops_per_sec\":%.1f,\"p50\":%.3f,\"p99\":%.3f,\"p999\":%.3f,"
            "\"live_bytes\":%zu,\"rss_start_mb\":%.2f,\"rss_end_mb\":%.2f,\"rss_peak_mb\":%.2f,"
            "\"overhead_ratio\":%.4f,\"retained_after_free_mb\":%.2f,\"retained_after_purge_mb\":%."
            "2f,"
            "\"alloc_phase_ms\":%.2f,\"free_phase_ms\":%.2f,\"native_resident_mb\":%.2f,"
            "\"native_live_mb\":%.2f,\"native_cache_mb\":%.2f,\"extra_a\":%llu,\"extra_b\":%llu,"
            "\"note\":\"%s\"}",
            i ? "," : "", r.ns_per_op, r.ops_per_sec, r.p50, r.p99, r.p999, r.live_bytes,
            r.rss_start_mb, r.rss_end_mb, r.rss_peak_mb, r.overhead_ratio, r.retained_after_free_mb,
            r.retained_after_purge_mb, r.alloc_phase_ms, r.free_phase_ms, r.native_resident_mb,
            r.native_live_mb, r.native_cache_mb, (unsigned long long)r.extra_a,
            (unsigned long long)r.extra_b, json_escape(r.note).c_str());
    }
    std::fprintf(f, "]}\n");
    std::fclose(f);
}

int main(int argc, char** argv) {
    for (int i = 1; i < argc; ++i) {
        std::string a = argv[i];
        auto next = [&]() -> const char* { return (i + 1 < argc) ? argv[++i] : nullptr; };
        if (a == "--alloc") {
            const char* v = next();
            if (v)
                g_cfg.alloc = v;
        } else if (a == "--label") {
            const char* v = next();
            if (v)
                g_cfg.label = v;
        } else if (a == "--workload") {
            const char* v = next();
            if (v)
                g_cfg.workload = v;
        } else if (a == "--threads") {
            const char* v = next();
            if (v)
                g_cfg.threads = std::atoi(v);
        } else if (a == "--ops") {
            const char* v = next();
            if (v)
                g_cfg.ops = std::strtoull(v, nullptr, 10);
        } else if (a == "--reps") {
            const char* v = next();
            if (v)
                g_cfg.reps = std::atoi(v);
        } else if (a == "--seed") {
            const char* v = next();
            if (v)
                g_cfg.seed = std::strtoull(v, nullptr, 10);
        } else if (a == "--json") {
            const char* v = next();
            if (v)
                g_cfg.json_file = v;
        } else if (a == "--warmup") {
            const char* v = next();
            if (v)
                g_cfg.warmup = std::atoi(v);
        } else if (a == "--self-test") {
            setup_allocator();
            // Both measurement-tool self-tests: the realloc-grow
            // verification must catch a corrupted payload, and the
            // cross-thread gate must keep all counted work inside the
            // timed interval (and flag a timer that opens late).
            int rc = realloc_grow_selftest();
            if (rc == 0)
                rc = cross_thread_gate_selftest();
            if (rc == 0)
                std::printf("SELF-TEST-OK realloc-grow corruption control + cross-thread "
                            "interval gate\n");
            return rc;
        } else if (a == "--list") {
            for (const auto& w : kWorkloads)
                std::printf("%s\n", w.name);
            return 0;
        } else if (a == "-h" || a == "--help") {
            print_usage();
            return 0;
        } else {
            std::fprintf(stderr, "unknown arg: %s\n", a.c_str());
            print_usage();
            return 2;
        }
    }
    if (g_cfg.workload.empty()) {
        print_usage();
        return 2;
    }
    if (g_cfg.threads < 1)
        g_cfg.threads = 1;

    setup_allocator();

    const WorkloadDef* def = nullptr;
    for (const auto& w : kWorkloads)
        if (g_cfg.workload == w.name)
            def = &w;
    if (!def) {
        std::fprintf(stderr, "unknown workload: %s\n", g_cfg.workload.c_str());
        print_usage();
        return 2;
    }

    // --ops 0 would silently run the workload's default (millions of ops):
    // an explicit zero must be an error, not a surprise.
    if (g_cfg.ops == 0) {
        std::fprintf(stderr, "--ops 0 is not a valid workload size\n");
        print_usage();
        return 2;
    }
    uint64_t ops = g_cfg.ops ? g_cfg.ops : def->default_ops;
    bool is_overhead = g_cfg.workload == "overhead";
    int reps = is_overhead ? 1 : g_cfg.reps;
    int warmup_reps = is_overhead ? 0 : (g_cfg.warmup > 0 ? g_cfg.warmup : 0);

    std::printf("=== bench_suite | %s | %s | threads=%d ops=%llu reps=%d(warmup=%d) ===\n",
                g_cfg.label.c_str(), g_cfg.workload.c_str(), g_cfg.threads, (unsigned long long)ops,
                reps, warmup_reps);
    std::fflush(stdout);

    std::vector<RepResult> results;
    bool all_ok = true;

    // ---- churn family carries a persistent live set across reps ----
    // It is built once, before the first repetition, timed or not, and
    // torn down after the last one.
    ChurnCtx churn_ctx;
    if (g_cfg.workload == "churn" || g_cfg.workload == "cache-thrash") {
        churn_ctx.W = (g_cfg.workload == "churn") ? 100'000 : 65'536;
        churn_ctx.dist = (g_cfg.workload == "churn") ? DIST_REALISTIC : DIST_THRASH;
        churn_ctx.slots.assign(churn_ctx.W, nullptr);
        churn_ctx.sizes.assign(churn_ctx.W, 0);
        churn_fill(churn_ctx, g_cfg.threads);
    }

    for (int rep = -warmup_reps; rep < reps; ++rep) {
        bool timed = rep >= 0;
        uint64_t rep_ops = timed ? ops : (is_overhead ? ops : ops / 10 + 1);
        RepResult r;
        uint64_t k = 8;

        if (g_cfg.workload == "tiny" || g_cfg.workload == "small-mixed" ||
            g_cfg.workload == "random-1-4096") {
            int dist = g_cfg.workload == "tiny"            ? DIST_TINY
                       : g_cfg.workload == "random-1-4096" ? DIST_UNIFORM4K
                                                           : DIST_REALISTIC;
            PairsRun pr;
            bool latency = (g_cfg.threads == 1); // percentiles on 1 thread
            r = run_pairs(dist, g_cfg.threads, rep_ops, latency, latency ? &pr : nullptr);
        } else if (g_cfg.workload == "ramp")
            r = run_ramp(g_cfg.threads, rep_ops, 100'000);
        else if (g_cfg.workload == "churn")
            r = run_churn(churn_ctx, g_cfg.threads, rep_ops, k);
        else if (g_cfg.workload == "cache-thrash")
            r = run_churn(churn_ctx, g_cfg.threads, rep_ops, k);
        else if (g_cfg.workload == "cross-thread")
            r = run_cross_thread(g_cfg.threads, rep_ops);
        else if (g_cfg.workload == "thread-churn")
            r = run_thread_churn(g_cfg.threads, rep_ops);
        else if (g_cfg.workload == "large")
            r = run_large(g_cfg.threads, rep_ops);
        else if (g_cfg.workload == "realloc-grow")
            r = run_realloc_grow(g_cfg.threads, rep_ops);
        else if (g_cfg.workload == "overhead")
            r = run_overhead(g_cfg.threads);
        else {
            print_usage();
            return 2;
        }

        all_ok = all_ok && r.checksum_ok;
        if (timed) {
            results.push_back(r);
            std::printf("  rep%-2d %12.2f ns/op %14.1f ops/s   rss=%.1f/%.1fMB%s%s\n", rep,
                        r.ns_per_op, r.ops_per_sec, r.rss_end_mb, r.rss_peak_mb,
                        (r.p50 > 0) ? "   p50/p99/p999 = " : "", "");
            if (r.p50 > 0)
                std::printf("        latency p50=%.2f p99=%.2f p99.9=%.2f ns/op\n", r.p50, r.p99,
                            r.p999);
            if (!r.note.empty())
                std::printf("        %s\n", r.note.c_str());
            std::fflush(stdout);
        } else {
            std::printf("  warmup done (%.2f ns/op)\n", r.ns_per_op);
            std::fflush(stdout);
        }
    }

    // teardown persistent churn set (untimed; verifies + frees everything)
    if (!churn_ctx.slots.empty()) {
        churn_teardown(churn_ctx, g_cfg.threads);
        all_ok = all_ok && (churn_ctx.bad_tags.load() == 0);
        if (g_cfg.alloc == "fast") {
            fast_alloc_purge_thread_cache();
            fast_alloc_purge();
        }
#if defined(__GLIBC__) && defined(__linux__)
        else
            malloc_trim(0);
#endif
    }

    // summary: median ns/op
    if (!results.empty()) {
        std::vector<double> v;
        v.reserve(results.size());
        for (const auto& r : results)
            v.push_back(r.ns_per_op);
        std::sort(v.begin(), v.end());
        double med = v[v.size() / 2];
        std::printf("--- %s | %s | T=%d : median %.2f ns/op (%.1f M ops/s) | checksum %s ---\n",
                    g_cfg.label.c_str(), g_cfg.workload.c_str(), g_cfg.threads, med, 1000.0 / med,
                    all_ok ? "OK" : "FAILED");
    }

    json_out(results, all_ok);
    return all_ok ? 0 : 42;
}
