// Probe: requests near SIZE_MAX are refused by every allocation entry point.
//
// The large path of fast_malloc adds the header to the request and rounds
// the sum up to a page; near SIZE_MAX either sum can wrap. The guard refuses
// a request whose rounded size cannot be represented; the remaining sizes
// reach the operating system with an impossible size and fail there. Every
// size around the guard boundary has to yield nullptr and ENOMEM, a
// fast_calloc whose product overflows has to be refused the same way, and
// the zero-operand forms still have to return two distinct usable pointers.
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <initializer_list>
#include <utility>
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

    // Sizes around the guard boundary: the last one that passes the guard
    // (SIZE_MAX - 4111) and its neighbours on both sides.
    for (std::size_t d :
         {0u, 1u, 15u, 16u, 17u, 4094u, 4095u, 4096u, 4110u, 4111u, 4112u, 4127u, 5000u}) {
        errno = 0;
        void* p = fast_malloc(max - d);
        if (!Refused(p, errno)) {
            std::printf("FAIL: fast_malloc(SIZE_MAX-%zu) returned %p with errno %d\n", d, p, errno);
            ++failures;
            if (p)
                fast_free(p);
        }
    }

    // Products that overflow or cannot be represented.
    const std::pair<std::size_t, std::size_t> products[] = {
        {3, (max / 3) + 1},
        {1, max},
        {max, max},
        {2, (max / 2) + 1},
    };
    for (const auto& factors : products) {
        errno = 0;
        void* p = fast_calloc(factors.first, factors.second);
        if (!Refused(p, errno)) {
            std::printf("FAIL: fast_calloc(%zu, %zu) returned %p with errno %d\n", factors.first,
                        factors.second, p, errno);
            ++failures;
            if (p)
                fast_free(p);
        }
    }

    // Zero-operand forms: two distinct pointers that can be freed.
    errno = 0;
    unsigned char* z1 = static_cast<unsigned char*>(fast_calloc(0, 512));
    unsigned char* z2 = static_cast<unsigned char*>(fast_calloc(512, 0));
    if (!z1 || !z2 || z1 == z2) {
        std::printf("FAIL: calloc(0,512)=%p calloc(512,0)=%p (two distinct pointers expected)\n",
                    static_cast<void*>(z1), static_cast<void*>(z2));
        ++failures;
    }
    if (z1)
        fast_free(z1);
    if (z2)
        fast_free(z2);

    std::printf(failures ? "PROBE-FAILED failures=%d\n" : "PROBE-DONE\n", failures);
    return failures ? 2 : 0;
}
