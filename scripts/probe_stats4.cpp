// Probe: a block that is grown and then shrunk leaves no trace in the live
// counters once it has been returned.
//
// For a small, a large and a very large request: allocate, grow by realloc,
// shrink by realloc, free. Nothing is live between one such cycle and the
// next, so the live block and byte counts read the same before and after
// each cycle: the bytes added by the growth are removed by the shrink and
// the free to the byte.
#include <cstdio>
#include <initializer_list>
#include "fast_alloc.h"

using namespace FastAlloc;

static void Warm() {
    void* warm[64];
    for (int i = 0; i < 64; ++i)
        warm[i] = fast_malloc(1000);
    for (int i = 0; i < 64; ++i)
        fast_free(warm[i]);
}

int main() {
    int failures = 0;
    Warm();
    FastAllocStats a = fast_alloc_stats();
    for (size_t sz : {100u, 9000u, 3000000u}) {
        void* p = fast_malloc(sz);
        p = fast_realloc(p, sz * 2 + 5);
        p = fast_realloc(p, sz / 2 + 1);
        fast_free(p);
        FastAllocStats b = fast_alloc_stats();
        long long d_bytes = (long long)(b.current_live_bytes - a.current_live_bytes);
        long long d_blocks = (long long)(b.current_live_blocks - a.current_live_blocks);
        std::printf("sz=%zu: d_live_bytes=%lld d_blocks=%lld\n", sz, d_bytes, d_blocks);
        if (d_bytes != 0 || d_blocks != 0)
            ++failures; // Live byte or block drift
        a = b;
    }
    std::printf(failures ? "PROBE-FAILED\n" : "PROBE-DONE\n");
    return failures ? 2 : 0;
}
