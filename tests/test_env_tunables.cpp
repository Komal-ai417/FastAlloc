// ============================================================================
// Environment-variable tunables parsing (FASTALLOC_PAGE_CACHE_MB): the limit
// is parsed once, before it is used, and every accepted or rejected value
// has an observable effect on what the page cache retains.
//
// Two layers, in this file:
//   1. the parse itself (PageCacheLimitTextTest): a pure function of the
//      setting's text, tested in process on every platform;
//   2. the running allocator (EnvTunablesTest): the limit is a
//      function-local static captured at the FIRST page-cache interaction,
//      so each value is probed in a fresh process (fork alone inherits the
//      captured static; the child re-execs this binary on POSIX, or spawns
//      a fresh child process via CreateProcessA on Windows).
// ============================================================================
#include <gtest/gtest.h>
#include "fast_alloc.h"
#include "page_cache_limit.h"
#include "log_level_parse.h"
#include "debug_aid.h"
#include "fast_alloc_config.h"
#include "test_hooks.h"

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

#if defined(_WIN32)
#if !defined(NOMINMAX)
#define NOMINMAX
#endif
#if !defined(WIN32_LEAN_AND_MEAN)
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <sys/wait.h>
#include <unistd.h>
#endif

using namespace FastAlloc;

// ----------------------------------------------------------------------------
// The parse of the setting itself. Size is a template parameter so that the
// arithmetic of a 32-bit size_t can be exercised on a 64-bit host: with a
// 32-bit size type, 4096 MB is exactly 2^32 bytes and the byte product
// would wrap.
// ----------------------------------------------------------------------------
TEST(PageCacheLimitTextTest, AcceptedTextIsTheLimitInBytes) {
    constexpr std::size_t MB = 1024 * 1024;
    EXPECT_EQ(detail::PageCacheLimitBytes<std::size_t>("1", 64), 1 * MB);
    EXPECT_EQ(detail::PageCacheLimitBytes<std::size_t>("64", 7), 64 * MB);
    EXPECT_EQ(detail::PageCacheLimitBytes<std::size_t>("+8", 64),
              8 * MB); // strtoull syntax: explicit sign
    EXPECT_EQ(detail::PageCacheLimitBytes<std::size_t>(" 12", 64),
              12 * MB); // strtoull syntax: leading blank
    // 2^20 MB is the largest accepted value: exactly a terabyte.
    const std::size_t terabyte = std::size_t(1) << 40;
    EXPECT_EQ(detail::PageCacheLimitBytes<std::size_t>("1048576", 64), terabyte);
}

TEST(PageCacheLimitTextTest, RejectedTextIsTheDefault) {
    constexpr std::size_t MB = 1024 * 1024;
    for (const char* text : {"0",                    // zero
                             "-5",                   // negative
                             "abc",                  // non-numeric
                             "12x",                  // trailing garbage
                             "+12x",                 // sign, then trailing garbage
                             "",                     // empty
                             "18446744073709551615", // ULLONG_MAX
                             "99999999999999999999", // beyond ULLONG_MAX
                             "17592186044416"}) {    // 2^44: byte product wraps to zero
        EXPECT_EQ(detail::PageCacheLimitBytes<std::size_t>(text, 64), 64 * MB)
            << "FASTALLOC_PAGE_CACHE_MB=" << text;
    }
    // The default is the caller's, not a number of the parse.
    EXPECT_EQ(detail::PageCacheLimitBytes<std::size_t>(nullptr, 9), 9 * MB);
    EXPECT_EQ(detail::PageCacheLimitBytes<std::size_t>("0", 9), 9 * MB);
}

TEST(PageCacheLimitTextTest, ByteProductFitsTheNarrowSizeType) {
    // A 32-bit size type holds the product of at most 4095 megabytes.
    using Narrow = std::uint32_t;
    EXPECT_EQ(detail::MaxSaneMb<Narrow>(), 4095u);
    EXPECT_EQ(detail::PageCacheLimitBytes<Narrow>("4095", 64), 4095u * 1024u * 1024u);
    for (const char* text : {"4096", "8192", "1048576", "17592186044416"}) {
        // Unchecked, the product of 4096 MB would wrap to zero bytes, a
        // limit that disables the page cache; larger ones wrap to less than
        // the default.
        EXPECT_EQ(detail::PageCacheLimitBytes<Narrow>(text, 64), 64u * 1024u * 1024u)
            << "FASTALLOC_PAGE_CACHE_MB=" << text;
    }
    // A 64-bit size type holds the product of the whole accepted range.
    EXPECT_EQ(detail::MaxSaneMb<std::uint64_t>(), 1048576ull);
}

// Text that is not a plain positive integer up to one terabyte gives the
// default, whichever way it is malformed: digits behind garbage, a negative
// number (strtoull wraps it to a huge value instead of failing), or one
// megabyte above the cap.
TEST(PageCacheLimitTextTest, GarbageNegativeAndAboveCapAreTheDefault) {
    constexpr std::size_t MB = 1024 * 1024;
    for (const char* text : {"x12",        // garbage in front of the digits
                             "-1",         // negative
                             "1048577"}) { // one megabyte above the terabyte cap
        EXPECT_EQ(detail::PageCacheLimitBytes<std::size_t>(text, 64), 64 * MB)
            << "FASTALLOC_PAGE_CACHE_MB=" << text;
    }
    // Control: a value inside the range is the limit.
    EXPECT_EQ(detail::PageCacheLimitBytes<std::size_t>("16", 64), 16 * MB);
}

// ----------------------------------------------------------------------------
// The parse of FASTALLOC_LOG_LEVEL itself (pure function of the setting's
// text, in process on every platform). The level is applied once, at the
// first use of the logging subsystem; the fresh-process cases below cover
// that wiring.
// ----------------------------------------------------------------------------
TEST(LogLevelTextTest, AcceptedTextIsTheLevel) {
    EXPECT_EQ(detail::ParseLogLevelText("0", 7), 0);
    EXPECT_EQ(detail::ParseLogLevelText("3", 7), 3);
    EXPECT_EQ(detail::ParseLogLevelText("5", 7), 5);
    // strtoll syntax the platform parse accepts: explicit sign, leading blank.
    EXPECT_EQ(detail::ParseLogLevelText("+4", 7), 4);
    EXPECT_EQ(detail::ParseLogLevelText(" 2", 7), 2);
}

TEST(LogLevelTextTest, OutOfRangeTextClampsToTheNearestBound) {
    EXPECT_EQ(detail::ParseLogLevelText("6", 7), 5);
    EXPECT_EQ(detail::ParseLogLevelText("-1", 7), 0);
    // Saturating parses of values no integer can hold: the level clamps to
    // the nearest bound instead of wrapping to the opposite end of the scale.
    EXPECT_EQ(detail::ParseLogLevelText("99999999999999999999", 7), 5);
    EXPECT_EQ(detail::ParseLogLevelText("-99999999999999999999", 7), 0);
    EXPECT_EQ(detail::ParseLogLevelText("2147483648", 7), 5);
    EXPECT_EQ(detail::ParseLogLevelText("9223372036854775807", 7), 5);
}

TEST(LogLevelTextTest, MalformedTextIsTheDefault) {
    for (const char* text : {"x3", // garbage in front of the digits
                             "3x", // trailing garbage
                             "",   // empty
                             " ",  // blank, no digits
                             "--"}) {
        EXPECT_EQ(detail::ParseLogLevelText(text, 4), 4) << "FASTALLOC_LOG_LEVEL=" << text;
    }
    EXPECT_EQ(detail::ParseLogLevelText(nullptr, 4), 4);
    // The default is returned as given: the parse never clamps it.
    EXPECT_EQ(detail::ParseLogLevelText("not-a-level", 7), 7);
}

static int PageCacheProbeMain() {
#if defined(_WIN32)
    SYSTEM_INFO si{};
    GetSystemInfo(&si);
    const std::size_t page = static_cast<std::size_t>(si.dwPageSize);
    if (page == 0)
        std::_Exit(3);
#else
    const long page_l = sysconf(_SC_PAGESIZE);
    if (page_l <= 0)
        std::_Exit(3);
    const std::size_t page = static_cast<std::size_t>(page_l);
#endif
    const std::size_t kPerBinBytes = 2u * 1024 * 1024;
    for (std::size_t pages : {16u, 32u, 64u}) {
        const std::size_t span = pages * page;
        const std::size_t count = 2 * (kPerBinBytes / span) + 4;
        void** hold = static_cast<void**>(std::malloc(count * sizeof(void*)));
        if (!hold)
            std::_Exit(3);
        for (std::size_t i = 0; i < count; ++i) {
            hold[i] = fast_malloc(span - 16);
            if (!hold[i])
                std::_Exit(3);
        }
        for (std::size_t i = 0; i < count; ++i)
            fast_free(hold[i]);
        std::free(hold);
    }
    const std::size_t cached = FastAllocTestPageCacheBytes();

    const char* max_env = std::getenv("FA_PROBE_MAX_MB");
    const char* min_env = std::getenv("FA_PROBE_MIN_MB");
    const std::size_t kMB = 1024 * 1024;
    const std::size_t max_bytes =
        (max_env ? static_cast<std::size_t>(std::strtoull(max_env, nullptr, 10)) : 64u) * kMB;
    const std::size_t min_bytes =
        (min_env ? static_cast<std::size_t>(std::strtoull(min_env, nullptr, 10)) : 0u) * kMB;

    std::fprintf(stderr, "[fa-probe] cached=%zu allowed=%zu..%zu\n", cached, min_bytes, max_bytes);
    std::fflush(stderr);
    if (cached == 0)
        std::_Exit(2);
    if (cached > max_bytes)
        std::_Exit(4);
    if (cached < min_bytes)
        std::_Exit(5);
    std::_Exit(0);
}

// Pre-main dispatch: the parent spawns this same binary with
// FA_PROBE_HELPER_MODE=1; this static initializer runs the probe and
// _Exit()s before gtest_main's main() starts. (The suite links
// gtest_main, so argv interception is not available; the allocator's
// lazy singletons are safe to use from a static initializer.)
static const bool fa_probe_dispatch = [] {
    const char* mode = std::getenv("FA_PROBE_HELPER_MODE");
    if (mode && mode[0] == '1') {
        PageCacheProbeMain(); // noreturn (std::_Exit)
    }
#if FASTALLOC_LOGGING_ENABLED
    // The log-level helper needs the compiled-in logging subsystem; the
    // first LogGetLevel() of the fresh process performs the environment
    // parse the parent wants to observe.
    const char* log_mode = std::getenv("FA_LOGLEVEL_HELPER_MODE");
    if (log_mode && log_mode[0] == '1') {
        const int level = static_cast<int>(FastAlloc::LogGetLevel());
        std::_Exit(10 + level); // 10..15: the level the allocator applied
    }
#endif
    return true;
}();

namespace {

// Describes a child exit code of the helper in words, for failure messages.
const char* DescribeProbeExit(int rc) {
    switch (rc) {
    case 0:
        return "retained bytes within the bounds";
    case 2:
        return "nothing retained: the page cache is disabled";
    case 3:
        return "allocation failed";
    case 4:
        return "more retained than the upper bound allows";
    case 5:
        return "less retained than the lower bound requires";
    case 127:
        return "exec failed";
    case -1:
        return "the child did not report an exit code";
    default:
        return "unexpected exit code";
    }
}

#if defined(_WIN32)

class ScopedWinEnvVar {
public:
    ScopedWinEnvVar(const char* name, const char* value) : name_(name) {
        char buf[512];
        const DWORD len = GetEnvironmentVariableA(name, buf, static_cast<DWORD>(sizeof(buf)));
        if (len > 0 && len < sizeof(buf)) {
            had_prev_ = true;
            prev_.assign(buf, len);
        } else if (len >= sizeof(buf)) {
            std::string large(len, '\0');
            const DWORD len2 = GetEnvironmentVariableA(name, &large[0], len);
            if (len2 > 0 && len2 < len) {
                had_prev_ = true;
                prev_.assign(large.data(), len2);
            }
        }
        SetEnvironmentVariableA(name, value);
    }
    ~ScopedWinEnvVar() { SetEnvironmentVariableA(name_, had_prev_ ? prev_.c_str() : nullptr); }
    ScopedWinEnvVar(const ScopedWinEnvVar&) = delete;
    ScopedWinEnvVar& operator=(const ScopedWinEnvVar&) = delete;

private:
    const char* name_;
    bool had_prev_ = false;
    std::string prev_;
};

int RunChildWithEnv(const char* value, const char* max_mb, const char* min_mb) {
    char exe_path[4096];
    const DWORD n = GetModuleFileNameA(nullptr, exe_path, static_cast<DWORD>(sizeof(exe_path)));
    if (n == 0 || n >= sizeof(exe_path))
        return -1;

    char cmd_line[4104];
    std::snprintf(cmd_line, sizeof(cmd_line), "\"%s\"", exe_path);

    STARTUPINFOA si{};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};
    BOOL ok = FALSE;
    {
        // CreateProcessA copies the parent's PEB environment synchronously, so
        // the RAII guards restore the parent's environment as soon as it returns.
        ScopedWinEnvVar g_mode("FA_PROBE_HELPER_MODE", "1");
        ScopedWinEnvVar g_val("FASTALLOC_PAGE_CACHE_MB", value);
        ScopedWinEnvVar g_max("FA_PROBE_MAX_MB", max_mb);
        ScopedWinEnvVar g_min("FA_PROBE_MIN_MB", min_mb);
        ok = CreateProcessA(exe_path, cmd_line, nullptr, nullptr, TRUE, 0, nullptr, nullptr, &si,
                            &pi);
    }
    if (!ok)
        return -1;

    const DWORD wait_rc = WaitForSingleObject(pi.hProcess, INFINITE);
    DWORD exit_code = static_cast<DWORD>(-1);
    if (wait_rc == WAIT_OBJECT_0) {
        if (!GetExitCodeProcess(pi.hProcess, &exit_code)) {
            exit_code = static_cast<DWORD>(-1);
        }
    }
    CloseHandle(pi.hProcess);
    CloseHandle(pi.hThread);
    return static_cast<int>(exit_code);
}

#if FASTALLOC_LOGGING_ENABLED
// Runs this same binary in the log-level helper mode under a
// FASTALLOC_LOG_LEVEL setting (nullptr: the variable is unset); the child
// exits with 10 + the level the allocator applied (or -1 / 127 on
// spawn/exec failure).
int RunChildWithLogLevel(const char* value) {
    char exe_path[4096];
    const DWORD n = GetModuleFileNameA(nullptr, exe_path, static_cast<DWORD>(sizeof(exe_path)));
    if (n == 0 || n >= sizeof(exe_path))
        return -1;

    char cmd_line[4104];
    std::snprintf(cmd_line, sizeof(cmd_line), "\"%s\"", exe_path);

    STARTUPINFOA si{};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};
    BOOL ok = FALSE;
    {
        ScopedWinEnvVar g_mode("FA_LOGLEVEL_HELPER_MODE", "1");
        if (value) {
            ScopedWinEnvVar g_val("FASTALLOC_LOG_LEVEL", value);
            ok = CreateProcessA(exe_path, cmd_line, nullptr, nullptr, TRUE, 0, nullptr, nullptr,
                                &si, &pi);
        } else {
            ScopedWinEnvVar g_val("FASTALLOC_LOG_LEVEL", nullptr);
            ok = CreateProcessA(exe_path, cmd_line, nullptr, nullptr, TRUE, 0, nullptr, nullptr,
                                &si, &pi);
        }
    }
    if (!ok)
        return -1;

    const DWORD wait_rc = WaitForSingleObject(pi.hProcess, INFINITE);
    DWORD exit_code = static_cast<DWORD>(-1);
    if (wait_rc == WAIT_OBJECT_0) {
        if (!GetExitCodeProcess(pi.hProcess, &exit_code)) {
            exit_code = static_cast<DWORD>(-1);
        }
    }
    CloseHandle(pi.hProcess);
    CloseHandle(pi.hThread);
    return static_cast<int>(exit_code);
}
#endif // FASTALLOC_LOGGING_ENABLED

#else // !_WIN32

// Runs this same binary in helper mode under a FASTALLOC_PAGE_CACHE_MB
// setting (nullptr: the variable is unset) and the retention bounds the
// parent expects; returns the child exit code (or -1).
int RunChildWithEnv(const char* value, const char* max_mb, const char* min_mb) {
    char argv0[4096];
    ssize_t n = readlink("/proc/self/exe", argv0, sizeof(argv0) - 1);
    if (n <= 0)
        return -1;
    argv0[n] = '\0';
    char* const argv[] = {argv0, nullptr};
    pid_t pid = fork();
    if (pid < 0)
        return -1;
    if (pid == 0) {
        setenv("FA_PROBE_HELPER_MODE", "1", 1);
        if (value)
            setenv("FASTALLOC_PAGE_CACHE_MB", value, 1);
        else
            unsetenv("FASTALLOC_PAGE_CACHE_MB");
        if (max_mb)
            setenv("FA_PROBE_MAX_MB", max_mb, 1);
        if (min_mb)
            setenv("FA_PROBE_MIN_MB", min_mb, 1);
        execv(argv0, argv);
        std::_Exit(127);
    }
    int status = 0;
    if (waitpid(pid, &status, 0) < 0)
        return -1;
    return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
}

#if FASTALLOC_LOGGING_ENABLED
// Runs this same binary in the log-level helper mode under a
// FASTALLOC_LOG_LEVEL setting (nullptr: the variable is unset); the child
// exits with 10 + the level the allocator applied (or -1 / 127 on
// spawn/exec failure).
int RunChildWithLogLevel(const char* value) {
    char argv0[4096];
    ssize_t n = readlink("/proc/self/exe", argv0, sizeof(argv0) - 1);
    if (n <= 0)
        return -1;
    argv0[n] = '\0';
    char* const argv[] = {argv0, nullptr};
    pid_t pid = fork();
    if (pid < 0)
        return -1;
    if (pid == 0) {
        setenv("FA_LOGLEVEL_HELPER_MODE", "1", 1);
        if (value)
            setenv("FASTALLOC_LOG_LEVEL", value, 1);
        else
            unsetenv("FASTALLOC_LOG_LEVEL");
        execv(argv0, argv);
        std::_Exit(127);
    }
    int status = 0;
    if (waitpid(pid, &status, 0) < 0)
        return -1;
    return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
}
#endif // FASTALLOC_LOGGING_ENABLED

#endif // _WIN32

// Three bins park 6 MB when no limit cuts them short. A value that is not
// accepted falls back to the documented 64 MB default, which lets all of
// it stay; a value that wrapped to a small limit would retain less.
constexpr const char* kDefaultMax = "64";  // the documented default
constexpr const char* kFullCacheMin = "5"; // more than a 4 MB limit retains

} // namespace

// Only fully-parsed integers in (0, 2^20] are accepted. Every other value
// falls back to the documented default of 64 MB: it must neither disable
// the cache (a limit of 0) nor shrink it (a byte product that wrapped), and
// the largest accepted value keeps the cache working as well.
TEST(EnvTunablesTest, PageCacheMbRejectedValuesFallBackToTheDefault) {
    // Control: the variable unset.
    int rc = RunChildWithEnv(nullptr, kDefaultMax, kFullCacheMin);
    EXPECT_EQ(rc, 0) << "default-env control: " << DescribeProbeExit(rc);

    for (const char* v : {"17592186044416",       // 2^44: product wraps to 0
                          "17592186044417",       // 2^44 + 1: product wraps to 1 MB
                          "281474976710656",      // 2^48: product wraps to 0
                          "1099511627777",        // 2^20 + 1 MB: one above the maximum
                          "9223372036854775807",  // LLONG_MAX
                          "18446744073709551615", // ULLONG_MAX
                          "99999999999999999999", // beyond ULLONG_MAX
                          "0",                    // zero
                          "-5",                   // negative
                          "abc",                  // non-numeric
                          "12x",                  // trailing garbage
                          "+12x",                 // sign, then trailing garbage
                          ""}) {                  // empty
        rc = RunChildWithEnv(v, kDefaultMax, kFullCacheMin);
        EXPECT_EQ(rc, 0) << "FASTALLOC_PAGE_CACHE_MB=" << v
                         << " does not keep the default retention: " << DescribeProbeExit(rc);
    }
}

// An accepted value is the limit: the page cache retains no more than it
// says, and the boundary of the accepted range is where the documentation
// puts it.
TEST(EnvTunablesTest, PageCacheMbAcceptedValuesAreTheLimit) {
    struct Case {
        const char* value;
        const char* max_mb; // null: the documented default
        const char* min_mb; // null: none
    };
    const Case cases[] = {
        {"1", "1", nullptr}, // small limit, honoured
        {"4", "4", nullptr},
        {"2", "2", nullptr},
        {"64", "64", kFullCacheMin},         // the default, written out
        {"+8", "8", kFullCacheMin},          // strtoull syntax: explicit sign
        {" 12", "12", kFullCacheMin},        // strtoull syntax: leading blank
        {"1048576", nullptr, kFullCacheMin}, // 2^20 MB: the largest accepted
    };
    for (const Case& c : cases) {
        int rc = RunChildWithEnv(c.value, c.max_mb, c.min_mb);
        EXPECT_EQ(rc, 0) << "FASTALLOC_PAGE_CACHE_MB=" << c.value << " (limit "
                         << (c.max_mb ? c.max_mb : "default") << " MB): " << DescribeProbeExit(rc);
    }
}

#if FASTALLOC_LOGGING_ENABLED
// The level the RUNNING allocator applies, in a fresh process per value
// (the parse happens once, at the first use of the logging subsystem; the
// parent's level may already be cached). The child exits 10 + level.
TEST(EnvTunablesTest, LogLevelTextSetsTheLevelOfAFreshProcess) {
    struct Case {
        const char* value; // null: the variable is unset
        int expected;      // the level the allocator must apply
    };
#if FASTALLOC_DEBUG_ENABLED
    const int unset_or_garbage = static_cast<int>(FastAlloc::LogLevel::Warning);
#else
    const int unset_or_garbage = static_cast<int>(FastAlloc::LogLevel::Off);
#endif
    const Case cases[] = {
        {"5", 5},                     // in range
        {"0", 0},                     // in range, the bottom
        {"99999999999999999999", 5},  // saturating: clamps to Trace, never wraps to Off
        {"2147483648", 5},            // just past INT_MAX, same contract
        {"-99999999999999999999", 0}, // saturating below: clamps to Off
        {"3x", unset_or_garbage},     // malformed: the build default
        {nullptr, unset_or_garbage},  // unset: the build default
    };
    for (const Case& c : cases) {
        int rc = RunChildWithLogLevel(c.value);
        EXPECT_EQ(rc, 10 + c.expected) << "FASTALLOC_LOG_LEVEL=" << (c.value ? c.value : "(unset)");
    }
}
#endif // FASTALLOC_LOGGING_ENABLED
