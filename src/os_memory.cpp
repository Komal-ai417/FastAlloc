#include <new>
#include "os_memory.h"
#include "fast_alloc_config.h"

// ============================================================================
// Platform model
// ----------------------------------------------------------------------------
// Linux  : mmap/munmap/madvise. munmap frees EXACTLY the [ptr, size) range,
//          so interior sub-spans can be freed independently and safely.
//          Small spans additionally ride the 4 MB chunk pool below.
// Windows: VirtualAlloc/VirtualFree. VirtualFree(p, 0, MEM_RELEASE) frees the
//          WHOLE reservation that p is the base of and FAILS on interior
//          addresses; VirtualFree(p, size, MEM_DECOMMIT) drops the physical
//          pages but keeps the VA reserved.
// The page cache splits cached spans (best-fit + split): a freed span can
// serve its prefix to the caller and retain the tail. On Windows, interior
// sub-spans cannot be released with MEM_RELEASE directly because VirtualFree
// requires the original allocation base and releases the entire contiguous
// reservation.
//
// Reservation registry: every VirtualAlloc becomes a tracked region
// {base, size, live}. Freeing a span decommits exactly its pages and drops
// the region's live count; the whole reservation is MEM_RELEASE'd only when
// its last live span goes away. This mirrors the Linux span pool semantics
// (per-span MADV_DONTNEED inside a chunk that stays mapped).
//
// FASTALLOC_WINVA_EMULATION (test/diagnostic tool, Linux-only): runs the exact
// reservation-registry code with mmap/mprotect/munmap simulating Windows
// VirtualAlloc/VirtualFree semantics to detect invalid memory access.
//
// Header pages of released spans: a free or a realloc reads the block header
// in front of the pointer before it decides anything. For a pointer into a
// span that was already given back, that read would hit unmapped memory and
// fault. The first page of every span released here therefore stays mapped
// as a fresh zero page - no resident memory until it is read - for the most
// recent OSMemory::KeptHeaderPageLimit() releases. A header of zeroes names
// no slab, so such a pointer is rejected like any other that is not a block.
// ============================================================================
#if defined(FASTALLOC_WINVA_EMULATION) && !defined(_WIN32)
#define FASTALLOC_WINVA 1
#else
#define FASTALLOC_WINVA 0
#endif

#if defined(_WIN32) || FASTALLOC_WINVA
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#if defined(_WIN32)
#include <windows.h>
#else
#include <sys/mman.h>
#include <unistd.h>
#endif
#if FASTALLOC_WINVA
#include <csignal>
#include <execinfo.h>
#endif
#include <map>
#include <mutex>
#include <new>
#else
#include <sys/mman.h>
#include <unistd.h>
#endif

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring> // std::memset
#include <thread>  // std::this_thread::yield

namespace FastAlloc {

namespace {

// ---------------------------------------------------------------------------
// Header pages of released spans (see the platform model at the top).
// ---------------------------------------------------------------------------
constexpr std::size_t kKeptHeaderPageLimit = 1024;

// Zero-initialized static storage: no constructor, safe before main() and
// during static destruction.
void* g_kept_header_pages[kKeptHeaderPageLimit];
std::atomic<std::size_t> g_kept_header_page_next{0};
std::atomic<std::size_t> g_kept_header_page_count{0};
std::atomic_flag g_kept_header_page_lock = ATOMIC_FLAG_INIT;

#if FASTALLOC_EXPERIMENT_R10_ENABLED
// R10 test hook: FreePages() calls (page-granular path only).
std::atomic<std::uint64_t> g_free_pages_calls{0};
#endif

// A kept page is a mapping of its own by the time it is evicted.
void ReleaseKeptHeaderPage(void* page) {
#if defined(_WIN32)
    VirtualFree(page, 0, MEM_RELEASE);
#else
    munmap(page, OSMemory::GetPageSize());
#endif
}

// 'page' is the first page of a span that has just been returned to the
// operating system and has been mapped afresh as a zero page.
void KeepHeaderPage(void* page) {
    void* evicted = nullptr;
    while (g_kept_header_page_lock.test_and_set(std::memory_order_acquire)) {
        std::this_thread::yield();
    }
    const std::size_t slot = g_kept_header_page_next.load(std::memory_order_relaxed);
    evicted = g_kept_header_pages[slot];
    g_kept_header_pages[slot] = page;
    g_kept_header_page_next.store(slot + 1 == kKeptHeaderPageLimit ? 0 : slot + 1,
                                  std::memory_order_relaxed);
    if (!evicted)
        g_kept_header_page_count.fetch_add(1, std::memory_order_relaxed);
    g_kept_header_page_lock.clear(std::memory_order_release);
    if (evicted)
        ReleaseKeptHeaderPage(evicted);
}

#if !defined(_WIN32) && !FASTALLOC_WINVA
// Returns a directly mapped span to the operating system. Everything past
// the first page is unmapped; the first page itself never leaves this
// process, so replacing it with a zero page cannot race with anyone.
void ReturnSpanKeepingHeaderPage(void* ptr, std::size_t size) {
    char* base = static_cast<char*>(ptr);
    const std::size_t page = OSMemory::GetPageSize();
    if (size > page)
        munmap(base + page, size - page);
    if (mmap(base, page, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0) ==
        base) {
        KeepHeaderPage(base);
    }
}
#endif

} // namespace

#if defined(_WIN32) || FASTALLOC_WINVA
// ---------------------------------------------------------------------------
// Reservation registry (Windows + FASTALLOC_WINVA_EMULATION)
// ---------------------------------------------------------------------------
namespace {

// Syscall shim layer: real Windows on MSVC/MinGW, mmap emulation on Linux.
struct WinOps {
#if defined(_WIN32)
    static void* Reserve(std::size_t size) {
        return VirtualAlloc(nullptr, size, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    }
    static bool Decommit(void* ptr, std::size_t size) {
        return VirtualFree(ptr, size, MEM_DECOMMIT) != 0;
    }
    static bool Release(void* base) { return VirtualFree(base, 0, MEM_RELEASE) != 0; }
    // Maps a zero page at the base of a reservation that was just released.
    // Returns false when another allocation has taken the address meanwhile.
    static bool Recommit(void* base) {
        return VirtualAlloc(base, OSMemory::GetPageSize(), MEM_RESERVE | MEM_COMMIT,
                            PAGE_READWRITE) == base;
    }
#else
    // Linux emulation of the Windows calls. Decommitted pages become
    // PROT_NONE: a later touch faults exactly like a decommitted Windows
    // page would (0xC0000005 equivalent).
    static void* Reserve(std::size_t size) {
        void* ptr = mmap(nullptr, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        return ptr == MAP_FAILED ? nullptr : ptr;
    }
    static bool Decommit(void* ptr, std::size_t size) {
        return mprotect(ptr, size, PROT_NONE) == 0;
    }
    static bool Release(void* base) {
        (void)base; // region munmap handled by the registry
        return true;
    }
    static bool Recommit(void* base) {
#ifdef MAP_FIXED_NOREPLACE
        const int fixed = MAP_FIXED_NOREPLACE;
#else
        const int fixed = MAP_FIXED;
#endif
        return mmap(base, OSMemory::GetPageSize(), PROT_READ | PROT_WRITE,
                    MAP_PRIVATE | MAP_ANONYMOUS | fixed, -1, 0) == base;
    }
#endif
};

struct WinRegion {
    std::size_t size; // full reservation bytes
    std::size_t live; // bytes not yet decommitted/released
};

// The registry is used from inside the allocator's own page path, so it
// must never take memory from the allocator: with the global operator new
// replaced, memory obtained from FastAlloc while FastAlloc is waiting for
// its pages would re-enter it on the same thread. Its nodes come from the C
// library heap, which the replacement leaves alone.
template <class T> struct CHeapAllocator {
    using value_type = T;
    CHeapAllocator() noexcept = default;
    template <class U> CHeapAllocator(const CHeapAllocator<U>&) noexcept {}
    T* allocate(std::size_t n) {
        if (n > (static_cast<std::size_t>(-1)) / sizeof(T))
            throw std::bad_alloc();
        if (void* p = std::malloc(n * sizeof(T)))
            return static_cast<T*>(p);
        throw std::bad_alloc();
    }
    void deallocate(T* p, std::size_t) noexcept { std::free(p); }
};

template <class T, class U>
bool operator==(const CHeapAllocator<T>&, const CHeapAllocator<U>&) noexcept {
    return true;
}
template <class T, class U>
bool operator!=(const CHeapAllocator<T>&, const CHeapAllocator<U>&) noexcept {
    return false;
}

class WinReservationRegistry {
public:
    void Add(void* base, std::size_t size) {
        std::lock_guard<std::mutex> guard(mu_);
        regions_[static_cast<char*>(base)] = WinRegion{size, size};
    }

    // Free a (possibly interior) span: decommit its pages, release the whole
    // reservation when its last live span is gone.
    void ReleaseSpan(void* ptr, std::size_t size) {
        if (!ptr || size == 0)
            return;
        std::lock_guard<std::mutex> guard(mu_);
        auto it = FindRegion(static_cast<char*>(ptr), size);
        if (it == regions_.end()) {
            // An unknown span must not be dropped silently - that is a VA
            // leak with no diagnostic trail. Log once; the release attempt
            // is still dropped (there is nothing safe to do with an
            // untracked span).
            static std::atomic<bool> reported{false};
            if (!reported.exchange(true, std::memory_order_relaxed)) {
                std::fprintf(stderr,
                             "[fastalloc-winva] ReleaseSpan: untracked span "
                             "%p (+%zu bytes) - reservation leaked (unknown "
                             "span, nothing safe to release).\n",
                             ptr, size);
                std::fflush(stderr);
            }
            return; // unknown span; nothing safe to do
        }
        char* base = it->first;
        WinRegion& region = it->second;

        // Fast path: full, never-split reservation.
        if (static_cast<char*>(ptr) == base && size == region.size && region.live == region.size) {
            ReleaseRegion(it);
            return;
        }
        // Partial span (e.g. a page-cache split tail): decommit exactly these
        // pages; the reservation (and any sibling spans) stays valid.
        if (!WinOps::Decommit(ptr, size))
            return;
        region.live = (region.live >= size) ? (region.live - size) : 0;
        if (region.live == 0)
            ReleaseRegion(it);
    }

    // realloc shrink: decommit the tail pages in place; the span head stays
    // committed and the reservation stays tracked.
    void DecommitRange(void* ptr, std::size_t size) {
        if (!ptr || size == 0)
            return;
        std::lock_guard<std::mutex> guard(mu_);
        auto it = FindRegion(static_cast<char*>(ptr), size);
        if (it == regions_.end()) {
            // Same log-once treatment as ReleaseSpan - silent VA
            // bookkeeping divergence is invisible without a diagnostic.
            static std::atomic<bool> reported{false};
            if (!reported.exchange(true, std::memory_order_relaxed)) {
                std::fprintf(stderr,
                             "[fastalloc-winva] DecommitRange: untracked span "
                             "%p (+%zu bytes) - decommit skipped (unknown "
                             "span).\n",
                             ptr, size);
                std::fflush(stderr);
            }
            return;
        }
        WinRegion& region = it->second;
        if (!WinOps::Decommit(ptr, size))
            return;
        region.live = (region.live >= size) ? (region.live - size) : 0;
        // live == 0 cannot happen here: the caller still holds the span head.
        // (Defensive: if it ever did, the next ReleaseSpan of the head finds
        // live == 0 already and the region is released below.)
    }

private:
    using RegionMap = std::map<char*, WinRegion, std::less<char*>,
                               CHeapAllocator<std::pair<char* const, WinRegion>>>;

    RegionMap::iterator FindRegion(char* ptr, std::size_t size) {
        // Last region whose base <= ptr, then containment check.
        auto it = regions_.upper_bound(ptr);
        if (it == regions_.begin())
            return regions_.end();
        --it;
        char* base = it->first;
        if (ptr + size > base + it->second.size)
            return regions_.end();
        return it;
    }

    void ReleaseRegion(RegionMap::iterator it) {
        char* base = it->first;
#if defined(_WIN32)
        WinOps::Release(base);
#else
        munmap(base, it->second.size);
#endif
        regions_.erase(it);
        // The first page comes back as a zero page so that a pointer into
        // the span can still be judged (see the platform model). Another
        // allocation may have taken the address in between; then the span
        // is simply gone.
        if (WinOps::Recommit(base))
            KeepHeaderPage(base);
    }

    std::mutex mu_;
    RegionMap regions_;
};

WinReservationRegistry& WinRegistry() {
    // Lives in static storage: obtaining the registry must not allocate
    // either, for the reason given at CHeapAllocator. Never destroyed; the
    // reservations it tracks are released one by one.
    alignas(WinReservationRegistry) static unsigned char storage[sizeof(WinReservationRegistry)];
    static WinReservationRegistry* registry =
        ::new (static_cast<void*>(storage)) WinReservationRegistry();
    return *registry;
}

#if FASTALLOC_WINVA
// Diagnostic signal handler for emulation builds: reports the faulting address
// and backtrace on SIGSEGV/SIGBUS.
void WinVaInstallSegvHandler() {
    struct sigaction sa {};
    sa.sa_sigaction = [](int sig, siginfo_t* info, void*) {
        std::fprintf(stderr,
                     "\n[winva] *** SIGSEGV (Windows 0xC0000005 equivalent) "
                     "faulting address=%p ***\n",
                     info ? info->si_addr : nullptr);
        void* frames[40];
        int n = backtrace(frames, 40);
        backtrace_symbols_fd(frames, n, 2);
        std::fflush(stderr);
        std::_Exit(128 + sig);
    };
    sa.sa_flags = SA_SIGINFO;
    sigaction(SIGSEGV, &sa, nullptr);
    sigaction(SIGBUS, &sa, nullptr);
}
// Installed before main() (static init) so early crashes are captured too.
[[maybe_unused]] const bool kWinVaSegvInstalled = (WinVaInstallSegvHandler(), true);
#endif

} // namespace
#endif // defined(_WIN32) || FASTALLOC_WINVA

// ===========================================================================
// Span pool (Linux): THP-friendly slab/span backing
//
// One mapping per slab would give a churn workload with a ~50 MB live set
// hundreds of separate small VMAs, which transparent huge pages cannot
// collapse (khugepaged works per 2 MB-aligned region inside a VMA), so slab
// memory would fault as 4 KB pages while other allocators reserve multi-MB
// chunks and ride 2 MB huge pages. All spans <= kMaxPooledSpan (2 MB) are
// therefore carved bump-style from 4 MB chunks. Consequences:
//   - a handful of VMAs instead of hundreds -> THP-eligible, tiny dTLB
//     footprint for large working sets;
//   - "freeing" a pooled span is madvise(MADV_DONTNEED) (drops the resident
//     pages, keeps the mapping) - no munmap, so no VMA fragmentation;
//   - spans > 2 MB (which bypass the page cache anyway) stay direct mmap.
//
// The pool is a one-shot budget, not a cache: a carved span keeps its place
// in its chunk for the life of the process and the address space never
// shrinks. It serves at most kMaxChunks chunks (256 MB) of spans in total;
// once no chunk has room for a request, the caller falls back to direct
// mmap. The OS reclaims everything at process exit. Free is
// provenance-aware: freeing a non-pooled pointer (direct mmap, or a moved
// mremap region) still munmaps, so every call site stays correct.
//
// Realloc interplay: in-place mremap growth/shrink of a POOLED span could
// consume or punch holes in bump space the pool does not track, so
// fast_realloc checks IsPoolBacked() and falls back to the copy path for
// pooled spans (spans > 2 MB keep the full mremap fast path).
// ===========================================================================
#if !defined(_WIN32) && defined(__linux__) && !FASTALLOC_WINVA

namespace {

constexpr std::size_t kChunkSize = 4 * 1024 * 1024;     // per-chunk mapping
constexpr std::size_t kMaxPooledSpan = 2 * 1024 * 1024; // <= page-cache span cap
constexpr std::size_t kMaxChunks = 64;                  // 256 MB address-space cap

struct Chunk {
    void* base;
    void* bump;  // next carve position (page-aligned)
    void* limit; // base + kChunkSize
};

struct SpanPool {
    std::atomic_flag lock = ATOMIC_FLAG_INIT;
    Chunk chunks[kMaxChunks]{};
    std::atomic<std::size_t> count{0};

    void* Carve(std::size_t size) {
        // size is page-aligned and <= kMaxPooledSpan.
        int spins = 0;
        while (lock.test_and_set(std::memory_order_acquire)) {
            if (++spins > 64) {
                std::this_thread::yield();
                spins = 0;
            } else {
#if defined(__i386__) || defined(__x86_64__)
                __builtin_ia32_pause();
#elif defined(__aarch64__) || defined(__arm__)
                asm volatile("yield" ::: "memory");
#endif
            }
        }
        void* result = nullptr;
        std::size_t n = count.load(std::memory_order_relaxed);
        for (std::size_t i = 0; i < n; ++i) {
            Chunk& c = chunks[i];
            char* bump = static_cast<char*>(c.bump);
            char* end = bump + size;
            if (end <= c.limit) {
                result = bump;
                c.bump = end;
                break;
            }
        }
        if (!result && n < kMaxChunks) {
            void* base = mmap(nullptr, kChunkSize, PROT_READ | PROT_WRITE,
                              MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
            if (base != MAP_FAILED) {
                Chunk& c = chunks[n];
                c.base = base;
                c.bump = static_cast<char*>(base) + size;
                c.limit = static_cast<char*>(base) + kChunkSize;
                // Release-publish the chunk record, then make it visible to
                // lock-free Contains() readers via the acquire load below.
                count.fetch_add(1, std::memory_order_release);
                result = base;
            }
        }
        lock.clear(std::memory_order_release);
        return result; // may be null -> caller falls back to direct mmap
    }

    bool Contains(void* ptr) const {
        // Lock-free read is safe: chunk base/limit are immutable after
        // publication; 'count' is release-incremented in Carve and
        // acquire-loaded here, which orders the record fields.
        return Find(ptr) != nullptr;
    }

    const Chunk* Find(const void* ptr) const {
        std::size_t n = count.load(std::memory_order_acquire);
        for (std::size_t i = 0; i < n; ++i) {
            if (ptr >= chunks[i].base && ptr < chunks[i].limit)
                return &chunks[i];
        }
        return nullptr;
    }
};

SpanPool& Pool() {
    // Static storage placement new removes heap allocations during bootstrap.
    alignas(SpanPool) static unsigned char storage[sizeof(SpanPool)];
    static SpanPool* pool = ::new (static_cast<void*>(storage)) SpanPool();
    return *pool;
}

inline bool IsPooledSpanSize(std::size_t size) {
    return size != 0 && size <= kMaxPooledSpan && (size % OSMemory::GetPageSize()) == 0;
}

} // namespace

bool OSMemory::IsPoolBacked(void* ptr) {
    return ptr && Pool().Contains(ptr);
}

bool OSMemory::SamePoolChunk(const void* a, const void* b) {
    if (!a || !b)
        return false;
    const Chunk* chunk = Pool().Find(a);
    return chunk && b >= chunk->base && b < chunk->limit;
}

bool OSMemory::ReleaseMergedPoolSpans(void* ptr, std::size_t size) {
    // The R10 merge rule admitted only spans that SamePoolChunk joined, so the
    // whole run is inside one chunk of this pool.
    if (!ptr || size == 0 || !Pool().Contains(ptr))
        return false;
#if FASTALLOC_EXPERIMENT_R10_ENABLED
    g_free_pages_calls.fetch_add(1, std::memory_order_relaxed);
#endif
    return madvise(ptr, size, MADV_DONTNEED) == 0;
}

#else // non-Linux / Windows / emulation: no span pool

bool OSMemory::IsPoolBacked(void*) {
    return false;
}

bool OSMemory::SamePoolChunk(const void*, const void*) {
    return false;
}

bool OSMemory::ReleaseMergedPoolSpans(void*, std::size_t) {
    return false;
}

#endif

void* OSMemory::AllocatePages(std::size_t size) {
#if defined(_WIN32) || FASTALLOC_WINVA
    // One fresh, tracked reservation per allocation.
    void* ptr = WinOps::Reserve(size);
    if (ptr) {
        // Recorded before any pointer into the reservation exists.
        NoteHeapMapping(ptr, size);
        WinRegistry().Add(ptr, size);
    }
    return ptr;
#else
#if !defined(_WIN32) && defined(__linux__) && !FASTALLOC_WINVA
    // Small spans ride the chunk pool (THP + VMA count + no per-slab mmap);
    // oversized requests and pool exhaustion fall back to direct mmap.
    if (IsPooledSpanSize(size)) {
        if (void* p = Pool().Carve(size)) {
            NoteHeapMapping(p, size);
            return p;
        }
    }
#endif
    void* ptr = mmap(nullptr, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (ptr == MAP_FAILED) {
        return nullptr;
    }
    // Fresh VA arrived from the kernel.
    NoteHeapMapping(ptr, size);
    return ptr;
#endif
}

void OSMemory::FreePages(void* ptr, std::size_t size) {
    if (!ptr)
        return;
#if FASTALLOC_EXPERIMENT_R10_ENABLED
    // Page-granular path only (slab/span release); never a per-block counter.
    g_free_pages_calls.fetch_add(1, std::memory_order_relaxed);
#endif
#if defined(_WIN32) || FASTALLOC_WINVA
    // Reservation-aware release: decommit the (possibly interior) span,
    // MEM_RELEASE the whole reservation only when its last live span is
    // gone. A blind VirtualFree(ptr, 0, MEM_RELEASE) here either leaks
    // interior sub-spans or wipes still-cached split tails (0xC0000005).
    WinRegistry().ReleaseSpan(ptr, size);
#else
#if !defined(_WIN32) && defined(__linux__) && !FASTALLOC_WINVA
    if (IsPooledSpanSize(size) && Pool().Contains(ptr)) {
        // Pooled span: drop the resident pages, keep the mapping. Zero-fill
        // on next touch preserves fresh-block semantics (debug checks accept
        // 0x00). No munmap -> no VMA split, chunk stays THP-collapsible.
        madvise(ptr, size, MADV_DONTNEED);
        return;
    }
#endif
    ReturnSpanKeepingHeaderPage(ptr, size);
#endif
}

void OSMemory::DecommitPages(void* ptr, std::size_t size) {
    // Partial in-place release for the large-realloc shrink path.
    // Windows: MEM_DECOMMIT drops the physical pages but keeps the VA
    // reserved; a later touch faults until re-committed. The registry keeps
    // the live-byte count consistent so the eventual span release still
    // frees the whole reservation exactly once.
    if (!ptr || size == 0)
        return;
#if defined(_WIN32) || FASTALLOC_WINVA
    WinRegistry().DecommitRange(ptr, size);
#else
    (void)ptr;
    (void)size; // no-op: other platforms use the copy path
#endif
}

std::size_t OSMemory::GetPageSize() {
    static const std::size_t page_size = []() {
        std::size_t size = 0;
#ifdef _WIN32
        SYSTEM_INFO sysInfo;
        GetSystemInfo(&sysInfo);
        size = sysInfo.dwPageSize;
#else
        size = static_cast<std::size_t>(sysconf(_SC_PAGESIZE));
#endif
        return (size > 0) ? size : 4096;
    }();
    return page_size;
}

std::size_t OSMemory::KeptHeaderPages() {
    return g_kept_header_page_count.load(std::memory_order_relaxed);
}
std::size_t OSMemory::KeptHeaderPageLimit() {
    return kKeptHeaderPageLimit;
}

#if FASTALLOC_EXPERIMENT_R10_ENABLED
std::uint64_t OSMemory::FreePagesCalls() {
    return g_free_pages_calls.load(std::memory_order_relaxed);
}
void OSMemory::ResetFreePagesCalls() {
    g_free_pages_calls.store(0, std::memory_order_relaxed);
}
#endif

std::size_t FastAllocTestKeptPages() {
    return OSMemory::KeptHeaderPages();
}
std::size_t FastAllocTestKeptPageLimit() {
    return OSMemory::KeptHeaderPageLimit();
}

} // namespace FastAlloc
