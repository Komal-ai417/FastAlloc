// What the library asks the operating system for, seen from outside.
//
// The library's sources are linked into this executable with the linker's
// --wrap option on the file entry calls (CMakeLists.txt), so every file the
// library opens is counted here, and a request for /proc/cpuinfo can be
// answered with a text of this test's choosing.
//
// Both properties hold from the first allocation on, and gtest itself has
// usually used the allocator by the time a test body runs, so each case runs
// in a fresh child process: the executable re-runs itself with
// "--child <case>", and the test checks how that child ended.

#include <gtest/gtest.h>

#include <atomic>
#include <cstdarg>
#include <cerrno>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <thread>

#include <fcntl.h>
#include <sys/resource.h>
#include <sys/wait.h>
#include <unistd.h>

#include "fast_alloc.h"

using namespace FastAlloc;

namespace {

// Calls the library made to the file entry points, answered by the wrappers
// at the end of this file.
std::atomic<int> g_fopen_calls{0};
std::atomic<int> g_open_calls{0};
std::atomic<int> g_openat_calls{0};

// Text with which a request for /proc/cpuinfo is answered: a CPU that reports
// support for 5-level paging, as far as the kernel is concerned.
constexpr char kFiveLevelCpuInfo[] =
    "processor\t: 0\n"
    "flags\t\t: fpu vme de pse tsc msr pae mce cx8 apic sep mtrr pge mca cmov pat "
    "pse36 clflush mmx fxsr sse sse2 ht syscall nx pdpe1gb rdtscp lm constant_tsc "
    "arch_perfmon rep_good nopl xtopology cpuid tsc_known_freq pni pclmulqdq ssse3 "
    "fma cx16 pcid sse4_1 sse4_2 x2apic movbe popcnt aes xsave avx f16c rdrand "
    "hypervisor lahf_lm abm 3dnowprefetch invpcid_single la57\n";

// Whether /proc/cpuinfo is answered with kFiveLevelCpuInfo.
std::atomic<bool> g_answer_cpuinfo{false};

int FileCalls() {
    return g_fopen_calls.load(std::memory_order_relaxed) +
           g_open_calls.load(std::memory_order_relaxed) +
           g_openat_calls.load(std::memory_order_relaxed);
}

// Exercises every path that obtains memory from the operating system: small
// blocks out of slabs, large blocks, a large realloc that grows, an
// over-aligned and a zeroed allocation, and a second thread. A few pointers
// that are no blocks are freed along the way. Returns 0 when every
// allocation succeeded.
int ExerciseTheAllocator() {
    for (int i = 0; i < 5000; ++i) {
        void* p = fast_malloc(200);
        if (p == nullptr)
            return 1;
        fast_free(p);
        if (i % 1000 == 999)
            fast_alloc_purge_thread_cache();
    }
    void* big = fast_malloc(3u << 20);
    if (big == nullptr)
        return 1;
    big = fast_realloc(big, 5u << 20);
    if (big == nullptr)
        return 1;
    fast_free(big);

    void* over_aligned = fast_aligned_alloc(4096, 1000);
    if (over_aligned == nullptr)
        return 1;
    fast_free(over_aligned);

    void* zeroed = fast_calloc(64, 300);
    if (zeroed == nullptr)
        return 1;
    fast_free(zeroed);

    void* regrown = fast_realloc(fast_malloc(9000), 2000);
    if (regrown == nullptr)
        return 1;
    fast_free(regrown);

    bool thread_failed = false;
    std::thread worker([&thread_failed] {
        for (int i = 0; i < 2000; ++i) {
            void* p = fast_malloc(120);
            if (p == nullptr) {
                thread_failed = true;
                return;
            }
            fast_free(p);
        }
    });
    worker.join();
    if (thread_failed)
        return 1;

    void* live = fast_malloc(64);
    if (live == nullptr)
        return 1;
    fast_free(nullptr);
    fast_free(reinterpret_cast<void*>(0x10));
    fast_free(static_cast<char*>(live) + 8);
    fast_free(reinterpret_cast<void*>(1ull << 56));
    fast_free(live);
    return 0;
}

// The library's whole life cycle runs without a single file being opened.
int CaseNoFile() {
    const int failed = ExerciseTheAllocator();
    const int calls = FileCalls();
    std::printf("FILE-CALLS fopen=%d open=%d openat=%d\n",
                g_fopen_calls.load(std::memory_order_relaxed),
                g_open_calls.load(std::memory_order_relaxed),
                g_openat_calls.load(std::memory_order_relaxed));
    return (failed != 0 || calls != 0) ? 1 : 0;
}

// Where the operating system keeps its mappings below 2^47, an address at
// that mark is no block whatever a CPU reports about its paging capability:
// it is rejected without anything being read through it, and no file is
// consulted.
int CasePagingCapability() {
    g_answer_cpuinfo.store(true, std::memory_order_relaxed);
    void* const high = reinterpret_cast<void*>(1ull << 47);
    fast_free(high);
    fast_free_sized(high, 64);
    errno = 0;
    const int rejected = (fast_realloc(high, 128) == nullptr && errno == EINVAL) ? 1 : 0;

    // The process is still in working order afterwards.
    void* ordinary = std::malloc(64);
    const int malloc_failed = (ordinary == nullptr) ? 1 : 0;
    std::free(ordinary);

    const int calls = FileCalls();
    std::printf("PAGING-CAPABILITY rejected=%d file-calls=%d\n", rejected, calls);
    return (rejected == 1 && calls == 0 && malloc_failed == 0) ? 0 : 1;
}

int RunCase(const std::string& name) {
    if (name == "io")
        return CaseNoFile();
    if (name == "paging")
        return CasePagingCapability();
    return 2;
}

std::string SelfPath() {
    char buf[4096];
    const ssize_t n = readlink("/proc/self/exe", buf, sizeof(buf) - 1);
    if (n <= 0)
        return std::string();
    buf[n] = '\0';
    return std::string(buf);
}

// Runs one case in a fresh child process and returns its wait status.
int RunChild(const std::string& name) {
    const std::string self = SelfPath();
    const pid_t pid = fork();
    if (pid < 0)
        return -1;
    if (pid == 0) {
        execl(self.c_str(), self.c_str(), "--child", name.c_str(), static_cast<char*>(nullptr));
        _exit(127);
    }
    int status = 0;
    while (waitpid(pid, &status, 0) < 0) {
        if (errno != EINTR)
            return -1;
    }
    return status;
}

std::string DescribeStatus(int status) {
    if (WIFEXITED(status)) {
        return "exited with " + std::to_string(WEXITSTATUS(status));
    }
    if (WIFSIGNALED(status)) {
        const int signal_number = WTERMSIG(status);
        return "killed by signal " + std::to_string(signal_number) + " (" +
               strsignal(signal_number) + ")";
    }
    return "ended with status " + std::to_string(status);
}

// A case that ends by a signal has to show up as a failed test, not leave a
// core dump behind.
void NoCoreDumps() {
    struct rlimit limit {
        0, 0
    };
    setrlimit(RLIMIT_CORE, &limit);
}

} // namespace

// The wrappers the linker puts in place of fopen, open and openat for every
// caller of this executable. They count the calls and answer a request for
// /proc/cpuinfo with a text of this test's choosing when asked to.
extern "C" {

std::FILE* __real_fopen(const char* path, const char* mode);
int __real_open(const char* path, int flags, ...);
int __real_openat(int dirfd, const char* path, int flags, ...);

std::FILE* __wrap_fopen(const char* path, const char* mode) {
    g_fopen_calls.fetch_add(1, std::memory_order_relaxed);
    if (g_answer_cpuinfo.load(std::memory_order_relaxed) &&
        std::strcmp(path, "/proc/cpuinfo") == 0) {
        return fmemopen(const_cast<char*>(kFiveLevelCpuInfo), sizeof(kFiveLevelCpuInfo) - 1, "r");
    }
    return __real_fopen(path, mode);
}

int __wrap_open(const char* path, int flags, ...) {
    g_open_calls.fetch_add(1, std::memory_order_relaxed);
    mode_t mode = 0;
    if (flags & O_CREAT) {
        va_list ap;
        va_start(ap, flags);
        mode = static_cast<mode_t>(va_arg(ap, int));
        va_end(ap);
    }
    return __real_open(path, flags, mode);
}

int __wrap_openat(int dirfd, const char* path, int flags, ...) {
    g_openat_calls.fetch_add(1, std::memory_order_relaxed);
    mode_t mode = 0;
    if (flags & O_CREAT) {
        va_list ap;
        va_start(ap, flags);
        mode = static_cast<mode_t>(va_arg(ap, int));
        va_end(ap);
    }
    return __real_openat(dirfd, path, flags, mode);
}

} // extern "C"

TEST(FileAccess, TheAllocatorOpensNoFile) {
    EXPECT_EQ(DescribeStatus(RunChild("io")), "exited with 0");
}

TEST(FileAccess, AddressRangeIgnoresTheCpuPagingCapability) {
    EXPECT_EQ(DescribeStatus(RunChild("paging")), "exited with 0");
}

int main(int argc, char** argv) {
    NoCoreDumps();
    if (argc == 3 && std::strcmp(argv[1], "--child") == 0) {
        return RunCase(argv[2]);
    }
    testing::InitGoogleTest(&argc, argv);
    return RUN_ALL_TESTS();
}
