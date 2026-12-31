#pragma once
// ============================================================================
// Page-cache limit from the environment (FASTALLOC_PAGE_CACHE_MB).
//
// The parse is a pure function of the setting's text, so it is unit-tested in
// process on every platform; the fresh-process tests in
// tests/test_env_tunables.cpp cover how the running allocator applies it.
// ============================================================================
#include <cerrno>
#include <cstdlib>
#include <type_traits>

namespace FastAlloc::detail {

// Largest number of megabytes the setting may name: a terabyte of retention,
// and never more than the byte product can hold in Size (4095 MB where Size
// is 32 bits wide).
template <class Size> constexpr Size MaxSaneMb() {
    constexpr unsigned long long kTerabyteMb = (1ull << 40) / (1024 * 1024);
    constexpr unsigned long long kFittingMb =
        static_cast<unsigned long long>(~Size(0)) / (1024 * 1024);
    return static_cast<Size>(kTerabyteMb < kFittingMb ? kTerabyteMb : kFittingMb);
}

// The limit in bytes named by the text of FASTALLOC_PAGE_CACHE_MB: a
// fully-parsed integer in (0, MaxSaneMb<Size>()], in megabytes. Any other
// text (none, empty, zero, trailing garbage, out of range, or one strtoull
// reports as overflowing) yields default_mb megabytes.
template <class Size> Size PageCacheLimitBytes(const char* text, Size default_mb) {
    static_assert(std::is_unsigned_v<Size> && !std::is_same_v<Size, bool>,
                  "Size must be an unsigned integer type");
    Size mb = default_mb;
    if (text && *text) {
        // strtoull, not atol: atol has undefined behavior on overflow and is
        // 32-bit wide on Windows LLP64. strtoull reports overflow via errno.
        char* end = nullptr;
        errno = 0;
        const unsigned long long v = std::strtoull(text, &end, 10);
        if (end && *end == '\0' && errno == 0 && v > 0 &&
            v <= static_cast<unsigned long long>(MaxSaneMb<Size>())) {
            mb = static_cast<Size>(v);
        }
    }
    // Cannot wrap: mb is at most MaxSaneMb<Size>().
    return mb * 1024 * 1024;
}

} // namespace FastAlloc::detail
