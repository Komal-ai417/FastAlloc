// ============================================================================
// rdtsc_bench.cpp — standalone cycle-accurate allocator latency harness.
//
// Measures per-operation latency in CPU cycles via RDTSCP (serializing) and
// reports p50 / p90 / p99 / p99.9 / max percentiles plus ns/op and M ops/sec.
// Scenarios cover every public entry point and both container paths:
//
//   1. malloc/free LIFO, per size family (16B / 64B / 256B / 1KB / 4KB)
//   2. malloc/free large spans (64KB / 1MB)
//   3. calloc (zeroing cost) 256B
//   4. realloc grow in-place-class (128B -> 1KB) and shrink (1KB -> 128B)
//   5. aligned alloc/free (256B alignment)
//   6. free_sized (the sized-delete fast path) 64B
//   7. cross-class churn (alloc 32 blocks across classes, free half)
//   8. bin-evict hand-off (fill a TLS bin past its cap -> global flush)
//   9. zero-size malloc + free(nullptr) (degenerate in/out paths)
//
// Usage: ./fast_alloc_rdtsc_bench [warmup] [samples] [profile_cpu_seconds]
// For CPU profiling, repeat complete passes in one process after a single calibration.
// Pin to one core for stable numbers (the CI does: taskset -c 2).
// ============================================================================
#include "fast_alloc.h"
#include "fast_alloc_config.h"

#include <algorithm>
#include <charconv>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <numeric>
#include <vector>

#if defined(__x86_64__) && (defined(__GNUC__) || defined(__clang__))
#include <x86intrin.h>
static inline uint64_t rdtscp_begin() {
    unsigned aux;
    return __rdtscp(&aux);
}
static inline uint64_t rdtscp_end() {
    unsigned aux;
    return __rdtscp(&aux);
}
static bool estimate_tsc_hz(double& out_hz) {
    out_hz = 0;
    // Calibrate TSC against the steady clock over ~50ms.
    unsigned aux;
    uint64_t t0 = __rdtscp(&aux);
    auto c0 = std::chrono::steady_clock::now();
    for (;;) {
        auto d = std::chrono::steady_clock::now() - c0;
        if (d >= std::chrono::milliseconds(50)) {
            uint64_t t1 = __rdtscp(&aux);
            double secs = std::chrono::duration<double>(d).count();
            out_hz = static_cast<double>(t1 - t0) / secs;
            return true;
        }
    }
}
#else
static uint64_t g_fake_tsc = 0;
static inline uint64_t rdtscp_begin() {
    return ++g_fake_tsc;
}
static inline uint64_t rdtscp_end() {
    return g_fake_tsc += 100;
}
static bool estimate_tsc_hz(double& out_hz) {
    out_hz = 1.0;
    return false;
}
#endif

using namespace FastAlloc;

namespace {

struct PercentileReport {
    double p50, p90, p99, p999, max, mean;
};

PercentileReport report(std::vector<uint64_t> cycles) {
    std::sort(cycles.begin(), cycles.end());
    auto pick = [&](double q) -> double {
        if (cycles.empty())
            return 0;
        size_t i = static_cast<size_t>(q * static_cast<double>(cycles.size() - 1));
        return static_cast<double>(cycles[i]);
    };
    double sum = std::accumulate(cycles.begin(), cycles.end(), 0.0);
    return {pick(0.50),
            pick(0.90),
            pick(0.99),
            pick(0.999),
            static_cast<double>(cycles.back()),
            sum / static_cast<double>(cycles.size())};
}

void print_report(const char* name, const PercentileReport& r, size_t n, double tsc_hz) {
    std::printf("%-36s n=%-8zu p50=%7.1f p90=%7.1f p99=%7.1f p99.9=%7.1f "
                "max=%9.1f mean=%7.1f cycles\n",
                name, n, r.p50, r.p90, r.p99, r.p999, r.max, r.mean);
    if (tsc_hz > 1e9 && r.mean > 0) {
        // mean cycles -> ns/op = cycles / GHz; ops/sec = Hz / cycles.
        std::printf("%-36s    | ~%.1f ns/op mean | ~%.2f M ops/sec (TSC %.3f GHz)\n", "",
                    r.mean / (tsc_hz / 1e9), (tsc_hz / 1e6) / r.mean, tsc_hz / 1e9);
    }
}

// Times one op: 'body' must be a callable; the harness measures around it.
template <class F> std::vector<uint64_t> sample_ops(F&& body, size_t warmup, size_t samples) {
    for (size_t i = 0; i < warmup; ++i)
        body();
    std::vector<uint64_t> cyc;
    cyc.reserve(samples);
    for (size_t i = 0; i < samples; ++i) {
        uint64_t t0 = rdtscp_begin();
        body();
        uint64_t t1 = rdtscp_end();
        cyc.push_back(t1 - t0);
    }
    return cyc;
}

void run_scenarios(size_t warmup, size_t samples, double tsc_hz) {
    // 1. malloc/free LIFO per size family (paired op = alloc + free).
    {
        static const struct {
            const char* name;
            std::size_t sz;
        } fam[] = {
            {"malloc+free 16B", 16},   {"malloc+free 64B", 64},   {"malloc+free 256B", 256},
            {"malloc+free 1KB", 1024}, {"malloc+free 4KB", 4096},
        };
        for (const auto& f : fam) {
            void* keep = fast_malloc(f.sz);
            auto cyc = sample_ops(
                [&] {
                    void* p = fast_malloc(f.sz);
                    fast_free(p);
                },
                warmup / 8, samples / 5);
            print_report(f.name, report(std::move(cyc)), samples / 5, tsc_hz);
            fast_free(keep);
        }
    }

    // 2. Large spans (bypass TLS/slabs -> page cache / mmap path).
    {
        static const struct {
            const char* name;
            std::size_t sz;
        } fam[] = {
            {"malloc+free 64KB", 64 * 1024},
            {"malloc+free 1MB", 1024 * 1024},
        };
        for (const auto& f : fam) {
            auto cyc = sample_ops(
                [&] {
                    void* p = fast_malloc(f.sz);
                    fast_free(p);
                },
                warmup / 16, samples / 10);
            print_report(f.name, report(std::move(cyc)), samples / 10, tsc_hz);
        }
    }

    // 3. calloc (zeroing cost) 256B.
    {
        auto cyc = sample_ops(
            [&] {
                void* p = fast_calloc(1, 256);
                fast_free(p);
            },
            warmup / 8, samples / 5);
        print_report("calloc+free 256B", report(std::move(cyc)), samples / 5, tsc_hz);
    }

    // 4. realloc grow (128B -> 1KB) and shrink (1KB -> 128B).
    {
        {
            void* base = fast_malloc(128);
            void* grown = base;
            auto cyc = sample_ops(
                [&] {
                    grown = fast_realloc(grown, 1024);
                    grown = fast_realloc(grown, 128);
                },
                warmup / 16, samples / 10);
            // Each sample is TWO reallocs: halve for per-op numbers.
            for (auto& c : cyc)
                c /= 2;
            print_report("realloc grow/shrink 128<->1KB", report(std::move(cyc)), samples / 10,
                         tsc_hz);
            fast_free(grown);
            (void)base;
        }
        {
            // Realloc grow that crosses to the large path.
            void* p = fast_malloc(512);
            auto cyc = sample_ops(
                [&] {
                    void* q = fast_realloc(p, 128 * 1024);
                    p = fast_realloc(q, 512);
                },
                warmup / 32, samples / 20);
            for (auto& c : cyc)
                c /= 2;
            print_report("realloc 512B <-> 128KB", report(std::move(cyc)), samples / 20, tsc_hz);
            fast_free(p);
        }
    }

    // 5. Aligned alloc/free (256B alignment).
    {
        auto cyc = sample_ops(
            [&] {
                void* p = fast_aligned_alloc(256, 256);
                fast_free(p);
            },
            warmup / 16, samples / 10);
        print_report("aligned_alloc+free 256B/256", report(std::move(cyc)), samples / 10, tsc_hz);
    }

    // 6. free_sized (sized-delete fast path) 64B.
    {
        auto cyc = sample_ops(
            [&] {
                void* p = fast_malloc(64);
                fast_free_sized(p, 64);
            },
            warmup / 8, samples / 5);
        print_report("malloc+free_sized 64B", report(std::move(cyc)), samples / 5, tsc_hz);
    }

    // 7. Cross-class churn: 32 blocks over rotating classes, free half.
    {
        void* slots[32];
        std::memset(slots, 0, sizeof(slots));
        unsigned rot = 0;
        auto cyc = sample_ops(
            [&] {
                for (int i = 0; i < 32; ++i) {
                    slots[i] = fast_malloc(16 + ((rot + i) % 32) * 128);
                }
                for (int i = 0; i < 16; ++i)
                    fast_free(slots[i]);
                for (int i = 16; i < 32; ++i)
                    fast_free(slots[i]);
                ++rot;
            },
            256, samples / 100);
        print_report("churn 32 classes / half-free", report(std::move(cyc)), samples / 100, tsc_hz);
    }

    // 8. Bin-evict hand-off: fill a TLS bin past its cap (CACHE_LIMITS[0]
    //    is 16384 for 16B blocks) -> the overflow flushes to the global
    //    heap / pending queues.
    {
        constexpr std::size_t kFill = 17000;
        std::vector<void*> blocks;
        blocks.reserve(kFill + 1);
        auto cyc = sample_ops(
            [&] {
                for (std::size_t i = 0; i < kFill; ++i) {
                    blocks.push_back(fast_malloc(16));
                }
                for (void* p : blocks)
                    fast_free(p);
                blocks.clear();
            },
            2, 6);
        print_report("TLS bin fill+evict 16B x17000", report(std::move(cyc)), 6, tsc_hz);
    }

    // 9. Degenerate paths: zero-size malloc and free(nullptr).
    {
        {
            auto cyc = sample_ops(
                [&] {
                    void* p = fast_malloc(0);
                    fast_free(p);
                },
                warmup / 8, samples / 10);
            print_report("malloc(0)+free", report(std::move(cyc)), samples / 10, tsc_hz);
        }
        {
            auto cyc = sample_ops([] { fast_free(nullptr); }, warmup / 8, samples / 10);
            print_report("free(nullptr)", report(std::move(cyc)), samples / 10, tsc_hz);
        }
    }
}

} // namespace

int main(int argc, char** argv) {
    const size_t warmup = argc > 1 ? static_cast<size_t>(std::atoi(argv[1])) : 20000;
    const size_t samples = argc > 2 ? static_cast<size_t>(std::atoi(argv[2])) : 200000;
    unsigned profile_seconds = 0;
    if (argc > 3) {
        const char* end = argv[3] + std::strlen(argv[3]);
        const auto parsed = std::from_chars(argv[3], end, profile_seconds);
        if (argc != 4 || parsed.ec != std::errc{} || parsed.ptr != end || profile_seconds == 0) {
            std::fprintf(stderr, "Expected a positive integer for profile_cpu_seconds\n");
            return EXIT_FAILURE;
        }
    }

    std::printf("=== FastAlloc RDTSC Latency Harness ===\n");
    double tsc_hz = 0;
    if (estimate_tsc_hz(tsc_hz)) {
        std::printf("[*] TSC calibrated: %.3f GHz\n", tsc_hz / 1e9);
    } else {
        std::printf("[*] RDTSCP unavailable - synthetic counter, RELATIVE numbers only\n");
    }

    if (profile_seconds == 0) {
        run_scenarios(warmup, samples, tsc_hz);
    } else {
        // On Linux the process clock excludes time descheduled on a shared runner.
        // Check only between passes so the clock never touches a timed operation.
        const auto start = std::clock();
        size_t passes = 0;
        double elapsed = 0;
        do {
            run_scenarios(warmup, samples, tsc_hz);
            ++passes;
            const auto now = std::clock();
            if (start == std::clock_t(-1) || now == std::clock_t(-1) || now < start) {
                std::fprintf(stderr, "Process CPU clock unavailable\n");
                return EXIT_FAILURE;
            }
            elapsed = static_cast<double>(now - start) / CLOCKS_PER_SEC;
        } while (elapsed < profile_seconds);
        std::printf("[*] Profiled %zu passes in %.3f CPU seconds\n", passes, elapsed);
    }

    // Return everything and purge so repeated runs start clean.
    fast_alloc_purge();
    std::printf("[OK] rdtsc harness complete\n");
    return 0;
}
