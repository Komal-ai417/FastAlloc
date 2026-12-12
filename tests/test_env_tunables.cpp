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
//      captured static; the child re-execs this binary). POSIX-only
//      mechanism: fork/execv/readlink. On Windows these cases SKIP with a
//      stated reason.
// ============================================================================
#include <gtest/gtest.h>
#include "fast_alloc.h"
#include "page_cache_limit.h"
#include "test_hooks.h"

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
    EXPECT_EQ(detail::PageCacheLimitBytes<std::size_t>("+8", 64), 8 * MB);    // strtoull syntax: explicit sign
    EXPECT_EQ(detail::PageCacheLimitBytes<std::size_t>(" 12", 64), 12 * MB);  // strtoull syntax: leading blank
    // 2^20 MB is the largest accepted value: exactly a terabyte.
    const std::size_t terabyte = std::size_t(1) << 40;
    EXPECT_EQ(detail::PageCacheLimitBytes<std::size_t>("1048576", 64), terabyte);
}

TEST(PageCacheLimitTextTest, RejectedTextIsTheDefault) {
    constexpr std::size_t MB = 1024 * 1024;
    for (const char* text : {"0",                        // zero
                             "-5",                       // negative
                             "abc",                      // non-numeric
                             "12x",                      // trailing garbage
                             "+12x",                     // sign, then trailing garbage
                             "",                         // empty
                             "18446744073709551615",     // ULLONG_MAX
                             "99999999999999999999",     // beyond ULLONG_MAX
                             "17592186044416"}) {        // 2^44: byte product wraps to zero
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

#if !defined(_WIN32)

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <sys/wait.h>
#include <unistd.h>

// Helper mode: churn large spans of three sizes, more of each than the
// thread cache and the page-cache bin of that size keep together, and give
// all of them back. Under no limit three bins park 2 MB each, 6 MB in all.
//
// The parent states what the page cache may retain, in MB:
//   FA_PROBE_MAX_MB  the upper bound (absent: the documented default, 64)
//   FA_PROBE_MIN_MB  the lower bound (absent: none)
// Exit 0 = the retained bytes lie within the bounds;
//      2 = nothing is retained (the cache is disabled);
//      3 = allocation failed;
//      4 = more is retained than the upper bound allows;
//      5 = less is retained than the lower bound requires.
static int PageCacheProbeMain() {
    const long page_l = sysconf(_SC_PAGESIZE);
    if (page_l <= 0) _exit(3);
    const std::size_t page = static_cast<std::size_t>(page_l);
    const std::size_t kPerBinBytes = 2u * 1024 * 1024;
    for (std::size_t pages : {16u, 32u, 64u}) {
        const std::size_t span = pages * page;
        const std::size_t count = 2 * (kPerBinBytes / span) + 4;
        void** hold = static_cast<void**>(std::malloc(count * sizeof(void*)));
        if (!hold) _exit(3);
        for (std::size_t i = 0; i < count; ++i) {
            hold[i] = fast_malloc(span - 16);
            if (!hold[i]) _exit(3);
        }
        for (std::size_t i = 0; i < count; ++i) fast_free(hold[i]);
        std::free(hold);
    }
    const std::size_t cached = FastAllocTestPageCacheBytes();

    const char* max_env = getenv("FA_PROBE_MAX_MB");
    const char* min_env = getenv("FA_PROBE_MIN_MB");
    const std::size_t kMB = 1024 * 1024;
    const std::size_t max_bytes =
        (max_env ? static_cast<std::size_t>(std::strtoull(max_env, nullptr, 10)) : 64u) * kMB;
    const std::size_t min_bytes =
        (min_env ? static_cast<std::size_t>(std::strtoull(min_env, nullptr, 10)) : 0u) * kMB;

    std::fprintf(stderr, "[fa-probe] cached=%zu allowed=%zu..%zu\n",
                 cached, min_bytes, max_bytes);
    if (cached == 0) _exit(2);
    if (cached > max_bytes) _exit(4);
    if (cached < min_bytes) _exit(5);
    _exit(0);
}

// Pre-main dispatch: the parent fork+execs this same binary with
// FA_PROBE_HELPER_MODE=1; this static initializer runs the probe and
// _exit()s before gtest_main's main() starts. (The suite links
// gtest_main, so argv interception is not available; the allocator's
// lazy singletons are safe to use from a static initializer.)
static const bool fa_probe_dispatch = [] {
    const char* mode = getenv("FA_PROBE_HELPER_MODE");
    if (mode && mode[0] == '1') {
        PageCacheProbeMain();  // noreturn (_exit)
    }
    return true;
}();

namespace {

// Describes a child exit code of the helper in words, for failure messages.
const char* DescribeProbeExit(int rc) {
    switch (rc) {
    case 0:  return "retained bytes within the bounds";
    case 2:  return "nothing retained: the page cache is disabled";
    case 3:  return "allocation failed";
    case 4:  return "more retained than the upper bound allows";
    case 5:  return "less retained than the lower bound requires";
    case 127: return "exec failed";
    case -1: return "the child did not report an exit code";
    default: return "unexpected exit code";
    }
}

// Runs this same binary in helper mode under a FASTALLOC_PAGE_CACHE_MB
// setting (nullptr: the variable is unset) and the retention bounds the
// parent expects; returns the child exit code (or -1).
int RunChildWithEnv(const char* value, const char* max_mb, const char* min_mb) {
    char argv0[4096];
    ssize_t n = readlink("/proc/self/exe", argv0, sizeof(argv0) - 1);
    if (n <= 0) return -1;
    argv0[n] = '\0';
    char* const argv[] = {argv0, nullptr};
    pid_t pid = fork();
    if (pid < 0) return -1;
    if (pid == 0) {
        setenv("FA_PROBE_HELPER_MODE", "1", 1);
        if (value) setenv("FASTALLOC_PAGE_CACHE_MB", value, 1);
        else unsetenv("FASTALLOC_PAGE_CACHE_MB");
        if (max_mb) setenv("FA_PROBE_MAX_MB", max_mb, 1);
        if (min_mb) setenv("FA_PROBE_MIN_MB", min_mb, 1);
        execv(argv0, argv);
        _exit(127);
    }
    int status = 0;
    if (waitpid(pid, &status, 0) < 0) return -1;
    return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
}

// Three bins park 6 MB when no limit cuts them short. A value that is not
// accepted falls back to the documented 64 MB default, which lets all of
// it stay; a value that wrapped to a small limit would retain less.
constexpr const char* kDefaultMax = "64";   // the documented default
constexpr const char* kFullCacheMin = "5";  // more than a 4 MB limit retains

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
                         << " does not keep the default retention: "
                         << DescribeProbeExit(rc);
    }
}

// An accepted value is the limit: the page cache retains no more than it
// says, and the boundary of the accepted range is where the documentation
// puts it.
TEST(EnvTunablesTest, PageCacheMbAcceptedValuesAreTheLimit) {
    struct Case {
        const char* value;
        const char* max_mb;   // null: the documented default
        const char* min_mb;   // null: none
    };
    const Case cases[] = {
        {"1", "1", nullptr},                  // small limit, honoured
        {"4", "4", nullptr},
        {"2", "2", nullptr},
        {"64", "64", kFullCacheMin},          // the default, written out
        {"+8", "8", kFullCacheMin},           // strtoull syntax: explicit sign
        {" 12", "12", kFullCacheMin},         // strtoull syntax: leading blank
        {"1048576", nullptr, kFullCacheMin},  // 2^20 MB: the largest accepted
    };
    for (const Case& c : cases) {
        int rc = RunChildWithEnv(c.value, c.max_mb, c.min_mb);
        EXPECT_EQ(rc, 0) << "FASTALLOC_PAGE_CACHE_MB=" << c.value
                         << " (limit " << (c.max_mb ? c.max_mb : "default") << " MB): "
                         << DescribeProbeExit(rc);
    }
}

#else  // _WIN32

// The setting is read once per process, so each value has to be checked in
// a fresh process. That needs fork/exec; the page cache itself is exercised
// on every platform by LargeAllocTest.PageCachePurgeReleasesMemory.
TEST(EnvTunablesTest, PageCacheMbRejectedValuesFallBackToTheDefault) {
    GTEST_SKIP() << "each value needs a fresh process (fork/exec): POSIX-only";
}

TEST(EnvTunablesTest, PageCacheMbAcceptedValuesAreTheLimit) {
    GTEST_SKIP() << "see PageCacheMbRejectedValuesFallBackToTheDefault";
}

#endif  // !_WIN32
