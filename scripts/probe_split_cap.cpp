// Probe: the parked bytes of the page cache never exceed the global limit
// while cached spans are split.
//
// A request that finds no span of its size takes the smallest cached span
// that is large enough and parks the unused tail in the bin of its own
// size. The tail is an insertion like any other: when its bin has reached
// its cap the tail goes back to the operating system. Since a tail is
// always smaller than the span it came from, a split can only lower the
// parked total; the probe pins that down. It parks 2 MB spans, then asks
// for 64 KB spans again and again, so that the cached 2 MB spans are
// consumed by splitting, and reads the parked bytes after every step.
//
// FASTALLOC_PAGE_CACHE_MB is read once per process; the probe runs with the
// default (64 MB), with 4 MB and with 256 MB.
#include <cstdio>
#include <cstdlib>
#include "fast_alloc.h"

namespace FastAlloc {
std::size_t FastAllocTestPageCacheBytes();
std::size_t FastAllocTestPurgePageCache();
} // namespace FastAlloc

using namespace FastAlloc;

int main(int argc, char** argv) {
    const char* val = argc > 1 ? argv[1] : nullptr;
    if (val)
        setenv("FASTALLOC_PAGE_CACHE_MB", val, 1);
    const std::size_t limit_mb = val ? std::strtoull(val, nullptr, 10) : 64;
    const std::size_t limit = limit_mb * 1024 * 1024;
    int failures = 0;

    // Park 2 MB spans (a request just under 2 MB occupies a 2 MB span).
    void* spans[8];
    for (int i = 0; i < 8; ++i) {
        spans[i] = fast_malloc(2 * 1024 * 1024 - 64);
        if (!spans[i]) {
            std::printf("SETUP-FAIL: cannot allocate a 2 MB block\n");
            return 1;
        }
    }
    for (int i = 0; i < 8; ++i)
        fast_free(spans[i]);
    const std::size_t parked = FastAllocTestPageCacheBytes();
    std::printf("parked after 2MB frees: %zu (limit %zu)\n", parked, limit);
    if (parked > limit) {
        std::printf("FAIL: %zu bytes parked, above the limit of %zu\n", parked, limit);
        ++failures;
    }

    // 64 KB requests consume the cached 2 MB spans by splitting.
    void* small[4096];
    int n = 0;
    for (int i = 0; i < 4096; ++i) {
        small[n] = fast_malloc(60000);
        if (!small[n]) {
            std::printf("SETUP-FAIL: cannot allocate 60000 bytes\n");
            return 1;
        }
        ++n;
        const std::size_t cur = FastAllocTestPageCacheBytes();
        if (cur > limit) {
            std::printf("FAIL: %zu bytes parked after %d splits, above the limit of %zu\n", cur, n,
                        limit);
            ++failures;
            break;
        }
    }
    const std::size_t after = FastAllocTestPageCacheBytes();
    std::printf("after %d 64KB allocs: parked=%zu\n", n, after);

    for (int i = 0; i < n; ++i)
        fast_free(small[i]);
    FastAllocTestPurgePageCache();
    const std::size_t final = FastAllocTestPageCacheBytes();
    std::printf("parked after purge: %zu\n", final);
    if (final != 0) {
        std::printf("FAIL: %zu bytes still parked after the purge\n", final);
        ++failures;
    }

    std::printf(failures ? "PROBE-FAILED failures=%d\n" : "PROBE-DONE\n", failures);
    return failures ? 2 : 0;
}
