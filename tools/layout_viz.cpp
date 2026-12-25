// ============================================================================
// layout_viz (section 15): memory-layout visualization.
//
// Runs a short deterministic workload against the real allocator, then
// renders where the memory sits:
//
//   * per size class: blocks parked in the CALLING thread's TLS cache
//   * per page-size bin: spans parked in the global page cache
//
// Output:
//   text     an occupancy map (terminal; bars of '#')
//   --svg F  the same map as a self-contained SVG (one row per class/bin,
//            scaled bars, no external dependencies)
//   --json F the raw numbers as JSONL (class, blocks / bin, spans)
//
// Exit 0 prints LAYOUT-OK.
// ============================================================================
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include "fast_alloc.h"
#include "test_hooks.h"

using FastAlloc::fast_free;
using FastAlloc::fast_malloc;

namespace {

void Workload() {
    // A mixed deterministic pattern: six size classes with different
    // retentions, plus large spans that park in the page cache.
    std::vector<void*> held;
    for (std::size_t round = 0; round < 4; ++round) {
        for (std::size_t c = 0; c < 6; ++c) {
            const std::size_t request = 48 + c * 160;
            for (std::size_t i = 0; i < 24; ++i) {
                void* p = fast_malloc(request);
                if (!p)
                    continue;
                std::memset(p, 0x5A, request);
                held.push_back(p);
            }
        }
        for (void* p : held)
            fast_free(p);
        held.clear();
        fast_alloc_purge_thread_cache();
    }
    // Leave some spans parked: allocate and free a batch of large spans.
    for (std::size_t i = 0; i < 8; ++i) {
        void* p = fast_malloc(128 * 1024);
        if (p) {
            std::memset(p, 0x33, 4096);
            fast_free(p);
        }
    }
    fast_alloc_purge_thread_cache();
}

std::string Bar(std::size_t value, std::size_t max, std::size_t width) {
    std::string s;
    const std::size_t n = max == 0 ? 0 : (value * width + max / 2) / max;
    for (std::size_t i = 0; i < width; ++i)
        s += i < n ? '#' : '.';
    return s;
}

} // namespace

int main(int argc, char** argv) {
    const char* svg_path = nullptr;
    const char* json_path = nullptr;
    for (int i = 1; i < argc; ++i) {
        const std::string a = argv[i];
        if (a == "--svg" && i + 1 < argc)
            svg_path = argv[++i];
        else if (a == "--json" && i + 1 < argc)
            json_path = argv[++i];
        else {
            std::fprintf(stderr, "usage: layout_viz [--svg FILE] [--json FILE]\n");
            return 2;
        }
    }

    Workload();

    std::uint32_t tls_counts[512] = {0};
    std::uint64_t bin_counts[512] = {0};
    const std::size_t tls_classes = FastAlloc::FastAllocTestTlsBinCounts(tls_counts, 512);
    const std::size_t span_bins = FastAlloc::FastAllocTestPageBinCounts(bin_counts, 512);

    std::size_t tls_max = 0, bin_max = 0;
    for (std::size_t c = 0; c < tls_classes; ++c)
        if (tls_counts[c] > tls_max)
            tls_max = tls_counts[c];
    for (std::size_t p = 0; p < span_bins; ++p)
        if (bin_counts[p] > bin_max)
            bin_max = static_cast<std::size_t>(bin_counts[p]);

    std::printf("memory layout (calling thread's TLS, then the global page cache)\n");
    std::printf("size class  blocks  occupancy\n");
    for (std::size_t c = 0; c < tls_classes; ++c)
        if (tls_counts[c])
            std::printf("%10zuB  %6u  |%s|\n", (c + 1) * 16, tls_counts[c],
                        Bar(tls_counts[c], tls_max, 40).c_str());
    std::printf("page bin    spans   occupancy\n");
    for (std::size_t p = 0; p < span_bins; ++p)
        if (bin_counts[p])
            std::printf("%9zup  %6llu  |%s|\n", p + 1,
                        static_cast<unsigned long long>(bin_counts[p]),
                        Bar(static_cast<std::size_t>(bin_counts[p]), bin_max, 40).c_str());

    if (json_path) {
        std::FILE* f = std::fopen(json_path, "w");
        if (!f) {
            std::fprintf(stderr, "layout_viz: cannot open %s\n", json_path);
            return 2;
        }
        for (std::size_t c = 0; c < tls_classes; ++c)
            if (tls_counts[c])
                std::fprintf(f, "{\"kind\":\"tls_class\",\"class_bytes\":%zu,\"blocks\":%u}\n",
                             (c + 1) * 16, tls_counts[c]);
        for (std::size_t p = 0; p < span_bins; ++p)
            if (bin_counts[p])
                std::fprintf(f, "{\"kind\":\"page_bin\",\"pages\":%zu,\"spans\":%llu}\n", p + 1,
                             static_cast<unsigned long long>(bin_counts[p]));
        std::fclose(f);
    }

    if (svg_path) {
        std::FILE* f = std::fopen(svg_path, "w");
        if (!f) {
            std::fprintf(stderr, "layout_viz: cannot open %s\n", svg_path);
            return 2;
        }
        std::size_t rows = 0;
        for (std::size_t c = 0; c < tls_classes; ++c)
            if (tls_counts[c])
                ++rows;
        for (std::size_t p = 0; p < span_bins; ++p)
            if (bin_counts[p])
                ++rows;
        const std::size_t row_h = 18;
        const std::size_t height = 40 + rows * row_h;
        const std::size_t label_w = 110;
        const std::size_t bar_w = 560;
        std::fprintf(f,
                     "<svg xmlns=\"http://www.w3.org/2000/svg\" width=\"760\" "
                     "height=\"%zu\" font-family=\"monospace\" font-size=\"12\">\n"
                     "<rect width=\"760\" height=\"%zu\" fill=\"#ffffff\"/>\n"
                     "<text x=\"10\" y=\"24\">FastAlloc memory layout</text>\n",
                     height, height);
        std::size_t y = 40;
        const double tls_scale = tls_max ? static_cast<double>(bar_w) / tls_max : 0.0;
        for (std::size_t c = 0; c < tls_classes; ++c) {
            if (!tls_counts[c])
                continue;
            std::fprintf(f, "<text x=\"10\" y=\"%zu\">class %zuB</text>\n", y + 12, (c + 1) * 16);
            std::fprintf(f,
                         "<rect x=\"%zu\" y=\"%zu\" width=\"%.0f\" height=\"10\" "
                         "fill=\"#2a6f97\"/>\n",
                         label_w, y, static_cast<double>(tls_counts[c]) * tls_scale);
            std::fprintf(f, "<text x=\"%zu\" y=\"%zu\">%u</text>\n", label_w + bar_w + 8, y + 12,
                         tls_counts[c]);
            y += row_h;
        }
        const double bin_scale = bin_max ? static_cast<double>(bar_w) / bin_max : 0.0;
        for (std::size_t p = 0; p < span_bins; ++p) {
            if (!bin_counts[p])
                continue;
            std::fprintf(f, "<text x=\"10\" y=\"%zu\">bin %zup</text>\n", y + 12, p + 1);
            std::fprintf(f,
                         "<rect x=\"%zu\" y=\"%zu\" width=\"%.0f\" height=\"10\" "
                         "fill=\"#bc4749\"/>\n",
                         label_w, y, static_cast<double>(bin_counts[p]) * bin_scale);
            std::fprintf(f, "<text x=\"%zu\" y=\"%zu\">%llu</text>\n", label_w + bar_w + 8, y + 12,
                         static_cast<unsigned long long>(bin_counts[p]));
            y += row_h;
        }
        std::fprintf(f, "</svg>\n");
        std::fclose(f);
    }

    std::printf("LAYOUT-OK\n");
    return 0;
}
