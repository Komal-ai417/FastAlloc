// Probe: an over-aligned allocation cannot be made for a size near SIZE_MAX.
//
// fast_aligned_alloc(alignment, size) asks the allocator for
// size + alignment + a 32-byte stash; near SIZE_MAX that sum can wrap to a
// small value. Such a request has to be refused with nullptr and ENOMEM
// instead of returning a block whose stash lies outside it. A realloc of an
// aligned block to such a size has to fail the same way and leave the block
// untouched. Alignments the allocator does not support are refused with
// EINVAL before any memory is requested.
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <initializer_list>
#include "fast_alloc.h"

using namespace FastAlloc;

int main() {
    const std::size_t max = static_cast<std::size_t>(-1);
    int failures = 0;

    // Sizes around the wrap of size + alignment + 32 (alignment = 4096).
    for (std::size_t sz :
         {max, max - 1, max - 32, max - 33, max - 4096, max - 4127, max - 4128, max - 4129}) {
        errno = 0;
        void* p = fast_aligned_alloc(4096, sz);
        if (p) {
            std::printf("FAIL: aligned_alloc(4096, SIZE_MAX-%zu) returned %p\n", max - sz, p);
            ++failures;
            fast_free(p);
        } else if (errno != ENOMEM) {
            std::printf(
                "FAIL: aligned_alloc(4096, SIZE_MAX-%zu) failed with errno %d, not ENOMEM\n",
                max - sz, errno);
            ++failures;
        }
    }

    // Control: an ordinary over-aligned allocation is aligned and writable.
    unsigned char* ok = static_cast<unsigned char*>(fast_aligned_alloc(4096, 1000));
    if (!ok) {
        std::printf("FAIL: control aligned_alloc(4096, 1000) returned nullptr\n");
        ++failures;
    } else {
        if (reinterpret_cast<std::uintptr_t>(ok) % 4096 != 0) {
            std::printf("FAIL: control aligned_alloc(4096, 1000) returned %p, not 4096-aligned\n",
                        static_cast<void*>(ok));
            ++failures;
        }
        for (int i = 0; i < 1000; ++i)
            ok[i] = static_cast<unsigned char>(i);
        fast_free(ok);
    }

    // Growing an aligned block to a size near SIZE_MAX fails and keeps it.
    unsigned char* a = static_cast<unsigned char*>(fast_aligned_alloc(128, 4096));
    if (!a) {
        std::printf("SETUP-FAIL: cannot allocate an aligned 4096-byte block\n");
        return 1;
    }
    for (std::size_t i = 0; i < 4096; ++i)
        a[i] = static_cast<unsigned char>(i * 7);
    errno = 0;
    void* r = fast_realloc(a, max - 100);
    if (r) {
        std::printf("FAIL: realloc(aligned 4096, SIZE_MAX-100) returned %p\n", r);
        ++failures;
        if (r != a)
            fast_free(r);
    } else {
        if (errno != ENOMEM) {
            std::printf(
                "FAIL: realloc(aligned 4096, SIZE_MAX-100) failed with errno %d, not ENOMEM\n",
                errno);
            ++failures;
        }
        for (std::size_t i = 0; i < 4096; ++i) {
            if (a[i] != static_cast<unsigned char>(i * 7)) {
                std::printf("FAIL: realloc(aligned 4096, SIZE_MAX-100) altered the block\n");
                ++failures;
                break;
            }
        }
        fast_free(a);
    }

    // Alignments outside the supported range are refused with EINVAL.
    for (std::size_t alignment : {0u, 3u, 48u, 8192u}) {
        errno = 0;
        void* p = fast_aligned_alloc(alignment, 64);
        if (p) {
            std::printf("FAIL: aligned_alloc(%zu, 64) returned %p\n", alignment, p);
            ++failures;
            fast_free(p);
        } else if (errno != EINVAL) {
            std::printf("FAIL: aligned_alloc(%zu, 64) failed with errno %d, not EINVAL\n",
                        alignment, errno);
            ++failures;
        }
    }

    std::printf(failures ? "PROBE-FAILED failures=%d\n" : "PROBE-DONE\n", failures);
    return failures ? 2 : 0;
}
