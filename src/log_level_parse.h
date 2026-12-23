#pragma once
// ============================================================================
// Log level from the environment (FASTALLOC_LOG_LEVEL).
//
// The parse is a pure function of the setting's text, so it is unit-tested
// in process on every platform; the running allocator applies it once, at
// the first use of the logging subsystem (see InitialLogLevel in
// debug_aid.cpp).
// ============================================================================
#include <cerrno>
#include <cstdlib>

namespace FastAlloc::detail {

// The level range the setting may name: the values of LogLevel (0=off ..
// 5=trace). Kept as plain integers so the parse below depends on nothing of
// the logging subsystem it feeds.
constexpr int kMinLogLevel = 0;
constexpr int kMaxLogLevel = 5;

// The level named by the text of FASTALLOC_LOG_LEVEL: a fully-parsed
// integer clamped into [kMinLogLevel, kMaxLogLevel]. A value outside the
// range clamps to the NEAREST bound, so a saturating parse of a number no
// integer can hold (strtol reports those as LONG_MAX/LONG_MIN) still names
// the closest level instead of wrapping to the opposite end. Any other
// text - none, empty, no digits, trailing garbage - yields default_level.
inline int ParseLogLevelText(const char* text, int default_level) {
    if (text && *text) {
        // strtol, not atoi: atoi's result for a value outside the int
        // range is undefined behaviour, and the setting's text is
        // untrusted. strtol is defined there - it saturates and reports
        // ERANGE - and the clamps below fold the saturated value into
        // range.
        errno = 0;
        char* end = nullptr;
        const long v = std::strtol(text, &end, 10);
        if (end != text && *end == '\0') {
            long level = v;
            if (level < kMinLogLevel)
                level = kMinLogLevel;
            if (level > kMaxLogLevel)
                level = kMaxLogLevel;
            return static_cast<int>(level);
        }
    }
    return default_level;
}

} // namespace FastAlloc::detail
