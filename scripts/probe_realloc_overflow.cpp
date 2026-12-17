// Probe: a large block cannot be grown to a size near SIZE_MAX.
//
// The growth path adds the block header to the requested size; for a
// request in [SIZE_MAX - 15, SIZE_MAX] that sum wraps. A wrapped value must
// never pass for a span the block already covers: the call has to fail with
// nullptr and ENOMEM, the block has to stay valid with its contents intact,
// and an ordinary growth afterwards has to succeed and keep the contents.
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

bool ContentsIntact(const unsigned char* p, std::size_t n) {
    for (std::size_t i = 0; i < n; ++i) {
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

    for (std::size_t over : {max, max - 1, max - 8, max - 15, max - 16, max - 17, max - 4096}) {
        errno = 0;
        void* r = fast_realloc(p, over);
        if (r != nullptr) {
            std::printf("FAIL: realloc(1MiB, SIZE_MAX-%zu) returned %p (%s the old pointer)\n",
                        max - over, r, r == static_cast<void*>(p) ? "==" : "!=");
            ++failures;
            if (r != p)
                fast_free(r);
            old_live = false;
            break;
        }
        if (errno != ENOMEM) {
            std::printf("FAIL: realloc(1MiB, SIZE_MAX-%zu) failed with errno %d, not ENOMEM\n",
                        max - over, errno);
            ++failures;
        }
        if (!ContentsIntact(p, kOldSize)) {
            std::printf("FAIL: realloc(1MiB, SIZE_MAX-%zu) altered the block\n", max - over);
            ++failures;
            break;
        }
    }

    if (old_live) {
        // Control: an ordinary growth succeeds and keeps the contents.
        errno = 0;
        unsigned char* grown = static_cast<unsigned char*>(fast_realloc(p, kOldSize * 2));
        if (!grown) {
            std::printf("FAIL: control growth to 2MiB returned nullptr (errno %d)\n", errno);
            ++failures;
        } else {
            if (!ContentsIntact(grown, kOldSize)) {
                std::printf("FAIL: control growth to 2MiB altered the contents\n");
                ++failures;
            }
            fast_free(grown);
        }
    }

    std::printf(failures ? "PROBE-FAILED failures=%d\n" : "PROBE-DONE\n", failures);
    return failures ? 2 : 0;
}
