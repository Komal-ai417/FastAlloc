// Probe: FASTALLOC_PAGE_CACHE_MB is parsed before it is used.
//
// The limit is the value in megabytes times 2^20. A value that does not fit
// that product must neither disable the cache (a limit of 0) nor raise it (a
// limit far above the default): it falls back to the default of 64 MB. The
// variable is read once per process, so every value runs in a fresh process.
//
// The probe fills the page cache with spans of many sizes, more than a 64 MB
// cache holds (each size class of spans has its own retention cap, so one
// size alone cannot fill the cache). Something must be parked afterwards,
// and never more than the default limit.
#include <cstdio>
#include <cstdlib>
#include <unistd.h>
#include "fast_alloc.h"

// Test seam (defined in the library).
namespace FastAlloc {
std::size_t FastAllocTestPageCacheBytes();
}

using namespace FastAlloc;

namespace {

constexpr std::size_t kDefaultLimit = 64u * 1024 * 1024;
constexpr std::size_t kMinSpanPages = 16; // 64 KB spans on a 4 KB page
constexpr std::size_t kMaxSpanPages = 63;
constexpr std::size_t kPerBinBytes = 2u * 1024 * 1024;

} // namespace

int main(int argc, char** argv) {
    const char* val = argc > 1 ? argv[1] : nullptr;
    if (val)
        setenv("FASTALLOC_PAGE_CACHE_MB", val, 1);

    // For every span size: take more spans than the thread cache and the
    // page-cache bin of that size keep together, then give all of them back.
    const std::size_t page = static_cast<std::size_t>(sysconf(_SC_PAGESIZE));
    int failures = 0;
    for (std::size_t pages = kMinSpanPages; pages <= kMaxSpanPages; ++pages) {
        const std::size_t span = pages * page;
        const std::size_t bin_cap = span ? kPerBinBytes / span : 0;
        const std::size_t count = 2 * bin_cap + 4;
        void** hold = static_cast<void**>(std::malloc(count * sizeof(void*)));
        if (!hold) {
            std::printf("SETUP-FAIL: out of memory\n");
            return 1;
        }
        std::size_t got = 0;
        for (; got < count; ++got) {
            hold[got] = fast_malloc(span > 16 ? span - 16 : 16);
            if (!hold[got])
                break;
        }
        for (std::size_t i = 0; i < got; ++i)
            fast_free(hold[i]);
        std::free(hold);
        if (got != count) {
            std::printf("SETUP-FAIL: cannot allocate %zu spans\n", count);
            return 1;
        }
    }

    const std::size_t cached = FastAllocTestPageCacheBytes();
    std::printf("PAGE_CACHE_MB=%s -> cached_bytes=%zu\n", val ? val : "(default 64)", cached);
    // The values this probe is run with (unset, 2^44, 2^44 + 1, 2^48 and
    // 2^40 + 1, the last one above the accepted range) all resolve to the
    // default limit. The churn fills the cache to that limit: a limit of
    // 0 parks nothing, a limit above the default parks more than the
    // default allows, and one below it parks less than half of it.
    if (cached == 0) {
        std::printf("FAIL: nothing is parked in the page cache (a limit of 0 disables it)\n");
        ++failures;
    } else if (cached <= kDefaultLimit / 2) {
        std::printf("FAIL: only %zu bytes parked, half of the default limit of %zu at most\n",
                    cached, kDefaultLimit);
        ++failures;
    }
    if (cached > kDefaultLimit) {
        std::printf("FAIL: %zu bytes parked, above the default limit of %zu\n", cached,
                    kDefaultLimit);
        ++failures;
    }

    std::printf(failures ? "PROBE-FAILED failures=%d\n" : "PROBE-DONE\n", failures);
    return failures ? 2 : 0;
}
