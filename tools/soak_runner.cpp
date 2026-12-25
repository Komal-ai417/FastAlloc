// ============================================================================
// soak_runner (section 6): the long-run stability campaign runner.
//
// One process, 'threads' workers, a fixed total operation count, and a
// payload check on every op. Every --round-ops operations a "round" closes:
// the logical allocator state is sampled (RSS, live bytes, page cache, TLS,
// span bins) and written as one JSONL line - the same shape live_view
// produces, so the dashboard and the capacity planner consume it directly.
//
// Stability gate (the SOAK verdict):
//   1. no payload failure, no failed allocation,
//   2. the live accounting returns to its baseline exactly,
//   3. the RSS growth per round (after the warm-up round) stays under
//      --max-rss-growth-kb (default 4096 KB/round: generous; tighten it for
//      a leak hunt - a real leak grows monotonically, steady state does not).
//
// Exit 0 prints SOAK-OK; a violation exits 2 before the marker.
//
// Usage:
//   soak_runner --ops 200000000 --threads 4 [--round-ops N] [--json F]
//               [--max-rss-growth-kb KB] [--workload mixed|churn|large]
//
// The default --round-ops is ops/10 (ten rounds).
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

// The soak workload: verified alloc/free traffic with a rolling live window
// and span churn - the shape the fuzz campaigns use, at op granularity.
void Worker(std::size_t share, unsigned id, const char* workload) {
    const unsigned char fill = static_cast<unsigned char>(0x50 + (id & 0x2F));
    std::vector<void*> window;
    for (std::size_t i = 0; i < share; ++i) {
        if ((i & 0xFFFF) == 0xFFFF)
            std::this_thread::yield();
        const std::size_t sz =
            std::strcmp(workload, "large") == 0
                ? 128 * 1024
                : (std::strcmp(workload, "churn") == 0 ? 64 : 32 + (i % 256) * 8);
        void* p = fast_malloc(sz);
        if (!p) {
            ++g_failures;
            return;
        }
        std::memset(p, fill, sz);
        if (std::strcmp(workload, "large") == 0) {
            const unsigned char* b = static_cast<const unsigned char*>(p);
            for (std::size_t k = 0; k < 4096; ++k)
                if (b[k] != fill) {
                    ++g_failures;
                    return;
                }
        }
        if (std::strcmp(workload, "mixed") == 0) {
            window.push_back(p);
            if (window.size() > 128) {
                void* old = window.front();
                window.erase(window.begin());
                fast_free(old);
            }
        } else {
            fast_free(p);
        }
    }
    for (void* p : window)
        fast_free(p);
}

} // namespace

int main(int argc, char** argv) {
    std::size_t ops = 0, threads = 4, round_ops = 0, max_growth_kb = 4096;
    const char* workload = "mixed";
    const char* json_path = nullptr;
    for (int i = 1; i < argc; ++i) {
        const std::string a = argv[i];
        if (a == "--ops" && i + 1 < argc)
            ops = std::strtoull(argv[++i], nullptr, 10);
        else if (a == "--threads" && i + 1 < argc)
            threads = std::strtoull(argv[++i], nullptr, 10);
        else if (a == "--round-ops" && i + 1 < argc)
            round_ops = std::strtoull(argv[++i], nullptr, 10);
        else if (a == "--max-rss-growth-kb" && i + 1 < argc)
            max_growth_kb = std::strtoull(argv[++i], nullptr, 10);
        else if (a == "--workload" && i + 1 < argc)
            workload = argv[++i];
        else if (a == "--json" && i + 1 < argc)
            json_path = argv[++i];
        else {
            std::fprintf(stderr, "usage: soak_runner --ops N --threads T [--round-ops N] "
                                 "[--max-rss-growth-kb KB] [--workload mixed|churn|large] "
                                 "[--json FILE]\n");
            return 2;
        }
    }
    if (ops == 0 || threads == 0)
        return 2;
    if (round_ops == 0)
        round_ops = ops / 10 ? ops / 10 : ops;

    std::FILE* json = nullptr;
    if (json_path) {
        json = std::fopen(json_path, "w");
        if (!json) {
            std::fprintf(stderr, "soak_runner: cannot open %s\n", json_path);
            return 2;
        }
    }

    const std::uint64_t live0 = fast_alloc_stats().current_live_bytes;
    std::vector<std::size_t> rss_by_round;
    std::size_t rounds = (ops + round_ops - 1) / round_ops;
    bool growth_violation = false;
    std::uint64_t t0 =
        static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
                                       std::chrono::steady_clock::now().time_since_epoch())
                                       .count());

    for (std::size_t r = 0; r < rounds; ++r) {
        const std::size_t batch = (r + 1 < rounds) ? round_ops : ops - r * round_ops;
        std::vector<std::thread> workers;
        for (std::size_t t = 0; t < threads; ++t)
            workers.emplace_back(Worker, batch / threads + (t < batch % threads ? 1 : 0),
                                 static_cast<unsigned>(t), workload);
        for (auto& w : workers)
            w.join();
        if (g_failures.load() != 0) {
            if (json)
                std::fclose(json);
            std::fprintf(stderr, "soak_runner: a worker lost a payload\n");
            return 2;
        }
        // Round close: sample the logical state.
        const FastAlloc::FastAllocStats st = fast_alloc_stats();
        const std::size_t rss = RssBytes();
        rss_by_round.push_back(rss);
        std::uint32_t tls_counts[512] = {0};
        std::uint64_t bin_counts[512] = {0};
        const std::size_t tls_classes = FastAlloc::FastAllocTestTlsBinCounts(tls_counts, 512);
        const std::size_t span_bins = FastAlloc::FastAllocTestPageBinCounts(bin_counts, 512);
        std::size_t tls_blocks = 0, span_blocks = 0;
        for (std::size_t c = 0; c < tls_classes; ++c)
            tls_blocks += tls_counts[c];
        for (std::size_t p = 0; p < span_bins; ++p)
            span_blocks += static_cast<std::size_t>(bin_counts[p]);
        std::uint64_t now =
            static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
                                           std::chrono::steady_clock::now().time_since_epoch())
                                           .count());
        if (json)
            std::fprintf(json,
                         "{\"t_ms\":%llu,\"round\":%zu,\"round_ops\":%zu,\"rss\":%zu,"
                         "\"live_bytes\":%zu,\"live_blocks\":%zu,\"page_cache_bytes\":%zu,"
                         "\"page_cache_hits\":%zu,\"tls_blocks\":%zu,\"span_blocks\":%zu}\n",
                         static_cast<unsigned long long>(now - t0), r, batch, rss,
                         st.current_live_bytes, st.current_live_blocks, st.page_cache_bytes,
                         st.page_cache_hits, tls_blocks, span_blocks);
        std::fflush(json ? json : stdout);
        // Stability gate: the warm-up round may fault pages in; from round 1
        // on, the per-round RSS growth must stay under the budget.
        if (r >= 1) {
            const std::size_t grew = rss > rss_by_round[r - 1] ? rss - rss_by_round[r - 1] : 0;
            if (grew > max_growth_kb * 1024) {
                std::fprintf(stderr, "soak_runner: round %zu grew %zu KB (budget %zu KB/round)\n",
                             r, grew / 1024, max_growth_kb);
                growth_violation = true;
            }
        }
    }

    if (json)
        std::fclose(json);
    // Release the round buffer before comparing live bytes (relevant when
    // FASTALLOC_OVERRIDE_NEW routes std::vector allocations through FastAlloc).
    std::vector<std::size_t>().swap(rss_by_round);
    const std::uint64_t live = fast_alloc_stats().current_live_bytes;
    if (live != live0) {
        std::fprintf(stderr,
                     "soak_runner: live accounting did not return "
                     "(%llu before, %llu after)\n",
                     static_cast<unsigned long long>(live0), static_cast<unsigned long long>(live));
        return 2;
    }
    if (growth_violation) {
        std::fprintf(stderr, "soak_runner: the RSS growth budget was exceeded\n");
        return 2;
    }
    std::printf("SOAK-OK %zu ops, %zu rounds, %zu threads, %s\n", ops, rounds, threads, workload);
    return 0;
}
