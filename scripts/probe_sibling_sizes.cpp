// Probe: growth to an impossible size is refused whichever path the block
// takes, and the block survives.
//
// A small block grown beyond the slab range and a large block grown at all
// end in the same request for a new span. Sizes near SIZE_MAX and just
// below the wrap points of the header and page-rounding sums have to yield
// nullptr, on realloc and on every other entry point, with the block passed
// to realloc still valid.
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <initializer_list>
#include "fast_alloc.h"

using namespace FastAlloc;

namespace {

int Refused(void* p, int err) {
    if (p != nullptr)
        return 0;
    return err == ENOMEM;
}

} // namespace

int main() {
    const std::size_t max = static_cast<std::size_t>(-1);
    int failures = 0;

    // A small block grown to impossible sizes: the generic path asks for a
    // new block of that size.
    unsigned char* p = static_cast<unsigned char*>(fast_malloc(100));
    if (!p) {
        std::printf("SETUP-FAIL: cannot allocate 100 bytes\n");
        return 1;
    }
    for (std::size_t n : {max, max - 1, max - 4096, max - 8176, max - 8177}) {
        errno = 0;
        void* r = fast_realloc(p, n);
        if (!Refused(r, errno)) {
            std::printf("FAIL: realloc(small, SIZE_MAX-%zu) returned %p with errno %d\n", max - n,
                        r, errno);
            ++failures;
            if (r && r != p)
                fast_free(r);
            break;
        }
    }
    fast_free(p);

    // A large block grown to impossible sizes: the growth path and, when
    // that fails, the copy path.
    for (std::size_t n :
         {max, max - 4095, max - 4096, max - 4110, max - 4111, max - 5000, max - (1u << 30)}) {
        void* big = fast_malloc(1u << 20);
        if (!big) {
            std::printf("SETUP-FAIL: cannot allocate 1MiB\n");
            return 1;
        }
        errno = 0;
        void* r = fast_realloc(big, n);
        if (!Refused(r, errno)) {
            std::printf("FAIL: realloc(large, SIZE_MAX-%zu) returned %p with errno %d\n", max - n,
                        r, errno);
            ++failures;
            if (r && r != big)
                fast_free(r);
            if (r == nullptr)
                fast_free(big);
            continue;
        }
        fast_free(big);
    }

    // The other entry points.
    for (std::size_t n : {max, max - 1, max - 4111}) {
        errno = 0;
        void* m = fast_malloc(n);
        if (!Refused(m, errno)) {
            std::printf("FAIL: fast_malloc(SIZE_MAX-%zu) returned %p with errno %d\n", max - n, m,
                        errno);
            ++failures;
        }
        errno = 0;
        void* c = fast_calloc(max, max);
        if (!Refused(c, errno)) {
            std::printf("FAIL: fast_calloc(SIZE_MAX, SIZE_MAX) returned %p with errno %d\n", c,
                        errno);
            ++failures;
        }
        errno = 0;
        void* z = fast_realloc(nullptr, n);
        if (!Refused(z, errno)) {
            std::printf("FAIL: realloc(nullptr, SIZE_MAX-%zu) returned %p with errno %d\n", max - n,
                        z, errno);
            ++failures;
        }
    }

    std::printf(failures ? "PROBE-FAILED failures=%d\n" : "PROBE-DONE\n", failures);
    return failures ? 2 : 0;
}
