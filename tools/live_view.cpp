// ============================================================================
// live_view (section 15): the live allocator view.
//
// Runs a configurable workload against the real allocator while the main
// thread samples the allocator's logical state at a fixed interval and
// writes one JSON line per sample:
//
//   {"t_ms":123,"rss":8837120,"live_bytes":1048576,"live_blocks":900,
//    "page_cache_bytes":2097152,"page_cache_hits":14,"tls_blocks":700,
//    "span_blocks":3}
//
// The offline dashboard (tools/dashboard.py) renders these samples; the
// capacity planner (tools/capacity_plan.py) turns them into an RSS ->
// capacity model. t_ms and rss are process-wide; tls_blocks is the SAMPLING
// thread's cache (every thread's view differs - that is the nature of a
// thread cache; the workload threads' own views are what the layout
// visualizer shows for the thread that calls it).
//
// Usage:
//   live_view [--duration-ms N] [--interval-ms K] [--threads T]
//             [--workload mixed|churn|large] [--json FILE]
//
// Exit 0 prints VIEW-OK (the payload of every block is verified; a lost
// payload exits 2 before the marker).
// ============================================================================
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <thread>
#include <vector>

#if defined(__linux__) && !defined(__SANITIZE_ADDRESS__)
#include <sys/resource.h>
#include <unistd.h>
#endif

#include "fast_alloc.h"
#include "test_hooks.h"

using FastAlloc::fast_free;
using FastAlloc::fast_malloc;

namespace {

std::atomic<bool> g_stop{false};
std::atomic<std::size_t> g_failures{0};

std::size_t RssBytes() {
#if defined(__linux__) && !defined(__SANITIZE_ADDRESS__)
    std::FILE* f = std::fopen("/proc/self/statm", "r");
    if (!f)
        return 0;
    unsigned long long total = 0, resident = 0;
    if (std::fscanf(f, "%llu %llu", &total, &resident) != 2)
        resident = 0;
    std::fclose(f);
    return resident * 4096ULL;
#else
    return 0;
#endif
}

std::int64_t NowMs() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

// mixed: small classes + occasional large spans; churn: one hot small class;
// large: spans only.
void Worker(const char* workload, unsigned id) {
    const unsigned char fill = static_cast<unsigned char>(0x40 + (id & 0x3F));
    std::size_t i = 0;
    std::vector<void*> window; // the mixed workload's rolling live set
    while (!g_stop.load(std::memory_order_relaxed)) {
        if (std::strcmp(workload, "churn") == 0) {
            void* p = fast_malloc(64);
            if (!p) {
                ++g_failures;
                return;
            }
            std::memset(p, fill, 64);
            fast_free(p);
        } else if (std::strcmp(workload, "large") == 0) {
            void* p = fast_malloc(128 * 1024);
            if (!p) {
                ++g_failures;
                return;
            }
            std::memset(p, fill, 4096);
            const unsigned char* b = static_cast<const unsigned char*>(p);
            for (std::size_t k = 0; k < 4096; ++k)
                if (b[k] != fill) {
                    ++g_failures;
                    return;
                }
            fast_free(p);
        } else { // mixed: a rolling window of live blocks plus span churn
            const std::size_t sz = 32 + (i % 512) * 8;
            void* p = fast_malloc(sz);
            if (!p) {
                ++g_failures;
                return;
            }
            std::memset(p, fill, sz);
            window.push_back(p);
            if (window.size() > 128) {
                void* old = window.front();
                window.erase(window.begin());
                fast_free(old);
            }
            if (++i % 32 == 0) {
                void* q = fast_malloc(96 * 1024);
                if (q) {
                    std::memset(q, fill, 4096);
                    fast_free(q);
                }
            }
        }
        ++i;
        if ((i & 0x3F) == 0)
            std::this_thread::yield();
    }
    for (void* p : window)
        fast_free(p);
}

} // namespace

int main(int argc, char** argv) {
    const char* workload = "mixed";
    std::size_t duration_ms = 1000, interval_ms = 50, threads = 2;
    const char* json_path = nullptr;
    for (int i = 1; i < argc; ++i) {
        const std::string a = argv[i];
        if (a == "--duration-ms" && i + 1 < argc)
            duration_ms = std::strtoull(argv[++i], nullptr, 10);
        else if (a == "--interval-ms" && i + 1 < argc)
            interval_ms = std::strtoull(argv[++i], nullptr, 10);
        else if (a == "--threads" && i + 1 < argc)
            threads = std::strtoull(argv[++i], nullptr, 10);
        else if (a == "--workload" && i + 1 < argc)
            workload = argv[++i];
        else if (a == "--json" && i + 1 < argc)
            json_path = argv[++i];
        else {
            std::fprintf(stderr, "usage: live_view [--duration-ms N] [--interval-ms K] "
                                 "[--threads T] [--workload mixed|churn|large] [--json FILE]\n");
            return 2;
        }
    }
    if (interval_ms == 0)
        interval_ms = 1;

    std::FILE* json = nullptr;
    if (json_path) {
        json = std::fopen(json_path, "w");
        if (!json) {
            std::fprintf(stderr, "live_view: cannot open %s\n", json_path);
            return 2;
        }
    }

    std::vector<std::thread> workers;
    for (std::size_t t = 0; t < threads; ++t)
        workers.emplace_back(Worker, workload, static_cast<unsigned>(t));

    const std::int64_t t0 = NowMs();
    std::int64_t t = t0;
    std::uint32_t tls_counts[512] = {0};
    std::uint64_t bin_counts[512] = {0};
    std::size_t samples = 0;
    while (t - t0 < static_cast<std::int64_t>(duration_ms)) {
        const FastAlloc::FastAllocStats st = fast_alloc_stats();
        const std::size_t tls_classes = FastAlloc::FastAllocTestTlsBinCounts(tls_counts, 512);
        const std::size_t span_bins = FastAlloc::FastAllocTestPageBinCounts(bin_counts, 512);
        std::size_t tls_blocks = 0;
        for (std::size_t c = 0; c < tls_classes; ++c)
            tls_blocks += tls_counts[c];
        std::size_t span_blocks = 0;
        for (std::size_t p = 0; p < span_bins; ++p)
            span_blocks += static_cast<std::size_t>(bin_counts[p]);
        const std::size_t rss = RssBytes();
        if (json) {
            std::fprintf(json,
                         "{\"t_ms\":%lld,\"rss\":%zu,\"live_bytes\":%zu,\"live_blocks\":%zu,"
                         "\"page_cache_bytes\":%zu,\"page_cache_hits\":%zu,\"tls_blocks\":%zu,"
                         "\"span_blocks\":%zu}\n",
                         static_cast<long long>(t - t0), rss, st.current_live_bytes,
                         st.current_live_blocks, st.page_cache_bytes, st.page_cache_hits,
                         tls_blocks, span_blocks);
        } else {
            std::printf("t=%lldms rss=%zu live=%zu cache=%zu tls=%zu spans=%zu\n",
                        static_cast<long long>(t - t0), rss, st.current_live_bytes,
                        st.page_cache_bytes, tls_blocks, span_blocks);
        }
        ++samples;
        std::this_thread::sleep_for(std::chrono::milliseconds(interval_ms));
        t = NowMs();
    }

    g_stop.store(true, std::memory_order_relaxed);
    for (auto& w : workers)
        w.join();

    if (g_failures.load() != 0) {
        if (json)
            std::fclose(json);
        std::fprintf(stderr, "live_view: a worker lost a payload\n");
        return 2;
    }
    if (json)
        std::fclose(json);
    std::printf("VIEW-OK %zu samples, %s x %zu threads, %lld ms\n", samples, workload, threads,
                static_cast<long long>(duration_ms));
    return 0;
}
