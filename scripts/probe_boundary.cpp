// Probe: a realloc to a size near SIZE_MAX is refused on both sides of the
// two wrap points of the growth path.
//
// The growth path of a large block adds the header to the requested size
// (wrap point one) and rounds the sum up to a page (wrap point two). A
// wrapped value could be mistaken for a span the block already covers, so
// that the old pointer is handed back as a success for an impossible size.
// Every size in [SIZE_MAX - 4110, SIZE_MAX] and the first sizes below that
// range must yield nullptr and ENOMEM, leave the block valid with its
// contents intact, and leave the allocator usable; fast_malloc must refuse
// the same sizes.
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <initializer_list>
#include "fast_alloc.h"

using namespace FastAlloc;

namespace {

constexpr std::size_t kOldSize = 1u << 20;

unsigned char PatternAt(std::size_t i) {
    return static_cast<unsigned char>(i * 31);
}

bool ContentsIntact(const unsigned char* p) {
    for (std::size_t i = 0; i < kOldSize; ++i) {
        if (p[i] != PatternAt(i))
            return false;
    }
    return true;
}

} // namespace

int main() {
    const std::size_t max = static_cast<std::size_t>(-1);
    int failures = 0;
    bool old_live = true;

    unsigned char* p = static_cast<unsigned char*>(fast_malloc(kOldSize));
    if (!p) {
        std::printf("SETUP-FAIL: cannot allocate 1MiB\n");
        return 1;
    }
    for (std::size_t i = 0; i < kOldSize; ++i)
        p[i] = PatternAt(i);

    const std::size_t sizes[] = {
        max,        max - 1,    max - 15,   max - 16,         max - 17,
        max - 100,  max - 4095, max - 4096, max - 4109,       max - 4110, // wrap point two
        max - 4111, max - 4112, max - 5000, max - (1u << 20),             // below it
    };
    for (std::size_t n : sizes) {
        errno = 0;
        void* r = fast_realloc(p, n);
        if (r != nullptr) {
            std::printf("FAIL: realloc(1MiB, SIZE_MAX-%zu) returned %p\n", max - n, r);
            ++failures;
            if (r != p)
                fast_free(r);
            old_live = false;
            break;
        }
        if (errno != ENOMEM) {
            std::printf("FAIL: realloc(1MiB, SIZE_MAX-%zu) failed with errno %d, not ENOMEM\n",
                        max - n, errno);
            ++failures;
        }
        if (!ContentsIntact(p)) {
            std::printf("FAIL: realloc(1MiB, SIZE_MAX-%zu) altered the block\n", max - n);
            ++failures;
            break;
        }
    }

    if (old_live) {
        fast_free(p);
    } else {
        ++failures; // the block's fate is unknown: never a clean result
    }

    for (std::size_t n : sizes) {
        errno = 0;
        void* m = fast_malloc(n);
        if (m) {
            std::printf("FAIL: fast_malloc(SIZE_MAX-%zu) returned %p\n", max - n, m);
            ++failures;
            fast_free(m);
        }
    }

    // The allocator still serves an ordinary request.
    void* after = fast_malloc(1000);
    if (!after) {
        std::printf("FAIL: fast_malloc(1000) failed afterwards\n");
        ++failures;
    }
    fast_free(after);

    std::printf(failures ? "PROBE-FAILED failures=%d\n" : "PROBE-DONE\n", failures);
    return failures ? 2 : 0;
}
