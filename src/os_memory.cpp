#include <new>
#include "os_memory.h"
#include "fast_alloc_config.h"
#include "fast_lock.h"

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
// Huge-page policy (two chunk kinds): SLAB spans (>= kDenseSpanFloor, 64 KB)
// are carved from THP-enabled chunks - a slab writes a block header into
// every page it hands out (header stride <= block size <= 4 KB), so every
// 2 MB huge page a slab touches is fully used, and dense slab working sets
// ride 2 MB pages (8x fewer faults, 512x less PTE/TLB footprint). LARGE
// spans (< 64 KB) are carved from MADV_NOHUGEPAGE chunks: a large object
// touches its span sparsely (often one page), and a faulted 2 MB huge page
// would make an 8-byte touch resident 2 MB - measured +86 MB RSS on the
// 1M-object overhead workload. 4 KB faults keep sparse spans sparse.
//
// The pool is a one-shot budget, not a cache: a carved span keeps its place
// in its chunk for the life of the process and the address space never
// shrinks. It serves at most kMaxChunks chunks (512 MB) of spans in total;
// once no chunk of the requested kind has room, the caller falls back to
// direct mmap. The OS reclaims everything at process exit. Free is
// provenance-aware: freeing a non-pooled pointer (direct mmap, or a moved
// mremap region) still munmaps, so every call site stays correct.
//
// Realloc interplay: in-place mremap growth/shrink of a POOLED span could
// consume or punch holes in bump space the pool does not track, so
// fast_realloc checks IsPoolBacked() and falls back to the copy path for
// pooled spans (spans > 2 MB keep the full mremap fast path).
//
// Deferred decommit (release path): MADV_DONTNEED per span is a syscall, and
// a bulk free (an empty workload's free phase, a slab teardown storm) issues
// thousands of them back to back. Because the pool carves bump-style, spans
// freed in roughly allocation order are ADJACENT, so their decommits merge
// into one range. Each chunk therefore keeps at most one pending [lo, hi)
// release range: a freed span that touches the range extends it, any other
// span flushes it first (one madvise) and starts a new one. The pending
// bytes are bounded (kMaxPendingReleaseBytes); past the bound every chunk's
// range is flushed. fast_alloc_purge() flushes everything, so a purge still
// returns every deferred page in the same call. The deferral only postpones
// the syscall: the pages keep their contents until the flush, exactly like
// spans parked in the page cache above them.
// ===========================================================================
#if !defined(_WIN32) && defined(__linux__) && !FASTALLOC_WINVA

namespace {

constexpr std::size_t kChunkSize = 4 * 1024 * 1024;     // per-chunk mapping
constexpr std::size_t kMaxPooledSpan = 2 * 1024 * 1024; // <= page-cache span cap
constexpr std::size_t kMaxChunks = 128;                 // 512 MB address-space cap

// Spans at least this large are carved from THP-enabled chunks (slabs: dense
// per-page header writes); smaller spans from MADV_NOHUGEPAGE chunks (large
// objects: sparse touching). See the huge-page policy note above.
constexpr std::size_t kDenseSpanFloor = 64 * 1024;

// Total bytes the chunks' pending decommit ranges may hold before every
// range is flushed. VA cost of the pool is bounded by kMaxChunks*kChunkSize;
// this bounds only how long already-freed pages may stay resident.
constexpr std::size_t kMaxPendingReleaseBytes = 64 * 1024 * 1024;

struct Chunk {
    void* base;
    void* bump;  // next carve position (page-aligned)
    void* limit; // base + kChunkSize
    bool dense;  // true: THP-eligible chunk (slab spans); false: NOHUGEPAGE
    // Pending deferred decommit range [rel_lo, rel_hi); empty when null.
    char* rel_lo;
    char* rel_hi;
};

struct SpanPool {
    FastLock lock;
    Chunk chunks[kMaxChunks]{};
    std::atomic<std::size_t> count{0};
    // Mutated under 'lock'; atomic for the diagnostic test seam below.
    std::atomic<std::size_t> pending_release_bytes{0};

    void* Carve(std::size_t size, bool dense) {
        // size is page-aligned and <= kMaxPooledSpan.
        lock.lock();
        void* result = nullptr;
        std::size_t n = count.load(std::memory_order_relaxed);
        for (std::size_t i = 0; i < n; ++i) {
            Chunk& c = chunks[i];
            // A dense chunk serves dense requests only, a sparse chunk
            // sparse ones: a sparsely-touched large span must never land in
            // a THP chunk (fault-time 2 MB pages would make it dense in
            // RSS), and a slab span loses nothing in a sparse chunk but its
            // huge-page coverage.
            if (c.dense != dense)
                continue;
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
                if (!dense) {
                    // Sparse chunk: keep 4 KB faults (see huge-page policy).
                    madvise(base, kChunkSize, MADV_NOHUGEPAGE);
                }
                Chunk& c = chunks[n];
                c.base = base;
                c.bump = static_cast<char*>(base) + size;
                c.limit = static_cast<char*>(base) + kChunkSize;
                c.dense = dense;
                c.rel_lo = nullptr;
                c.rel_hi = nullptr;
                // Release-publish the chunk record, then make it visible to
                // lock-free Contains() readers via the acquire load below.
                count.fetch_add(1, std::memory_order_release);
                result = base;
            }
        }
        lock.unlock();
        return result; // may be null -> caller falls back to direct mmap
    }

    bool Contains(void* ptr) const {
        // Lock-free read is safe: chunk base/limit/dense are immutable after
        // publication; 'count' is release-incremented in Carve and
        // acquire-loaded here, which orders the record fields.
        std::size_t n = count.load(std::memory_order_acquire);
        for (std::size_t i = 0; i < n; ++i) {
            if (ptr >= chunks[i].base && ptr < chunks[i].limit)
                return true;
        }
        return false;
    }

    // Returns the chunk index whose [base, limit) contains ptr, or SIZE_MAX.
    std::size_t IndexOf(void* ptr) const {
        std::size_t n = count.load(std::memory_order_acquire);
        for (std::size_t i = 0; i < n; ++i) {
            if (ptr >= chunks[i].base && ptr < chunks[i].limit)
                return i;
        }
        return static_cast<std::size_t>(-1);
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

// madvise() outside the caller's lock: the range is already detached, so a
// concurrent free cannot reach it, and the pool never re-carves released
// space (bump-only), so no allocator path maps anything into it either.
inline void DropRange(char* lo, char* hi) {
    if (lo < hi)
        madvise(lo, static_cast<std::size_t>(hi - lo), MADV_DONTNEED);
}

} // namespace

bool OSMemory::IsPoolBacked(void* ptr) {
    return ptr && Pool().Contains(ptr);
}

void OSMemory::DecommitPooledSpan(void* ptr, std::size_t size) {
    // Deferred, range-merged MADV_DONTNEED (see the pool comment above).
    SpanPool& pool = Pool();
    const std::size_t idx = pool.IndexOf(ptr);
    if (idx == static_cast<std::size_t>(-1)) {
        // Not actually pooled (caller raced a pool that was extended after
        // its check, or the span is direct): decommit directly, correctly.
        DropRange(static_cast<char*>(ptr), static_cast<char*>(ptr) + size);
        return;
    }
    char* lo = static_cast<char*>(ptr);
    char* hi = lo + size;
    char* flush_lo = nullptr;
    char* flush_hi = nullptr;
    bool flush_all = false;
    pool.lock.lock();
    Chunk& c = pool.chunks[idx];
    if (c.rel_lo == nullptr) {
        c.rel_lo = lo;
        c.rel_hi = hi;
    } else if (hi == c.rel_lo) {
        c.rel_lo = lo; // extends the pending range downwards
    } else if (lo == c.rel_hi) {
        c.rel_hi = hi; // extends the pending range upwards
    } else {
        // Disjoint: flush the old range, start a new one here.
        flush_lo = c.rel_lo;
        flush_hi = c.rel_hi;
        pool.pending_release_bytes.fetch_sub(static_cast<std::size_t>(flush_hi - flush_lo),
                                             std::memory_order_relaxed);
        c.rel_lo = lo;
        c.rel_hi = hi;
    }
    pool.pending_release_bytes.fetch_add(size, std::memory_order_relaxed);
    if (pool.pending_release_bytes.load(std::memory_order_relaxed) > kMaxPendingReleaseBytes) {
        // Hard bound exceeded: flush EVERY chunk's pending range. The bound
        // is then the cap plus this one span, no matter the free pattern.
        flush_lo = nullptr;
        flush_hi = nullptr;
        flush_all = true;
    }
    pool.lock.unlock();
    if (flush_lo)
        DropRange(flush_lo, flush_hi);
    if (flush_all)
        FlushPendingReleases();
}

void OSMemory::FlushPendingReleases() {
    SpanPool& pool = Pool();
    std::size_t n = pool.count.load(std::memory_order_acquire);
    if (n == 0)
        return;
    pool.lock.lock();
    struct Range {
        char *lo, *hi;
    };
    Range ranges[kMaxChunks];
    std::size_t nr = 0;
    std::size_t dropped = 0;
    for (std::size_t i = 0; i < n && nr < kMaxChunks; ++i) {
        Chunk& c = pool.chunks[i];
        if (c.rel_lo) {
            ranges[nr].lo = c.rel_lo;
            ranges[nr].hi = c.rel_hi;
            dropped += static_cast<std::size_t>(c.rel_hi - c.rel_lo);
            ++nr;
            c.rel_lo = nullptr;
            c.rel_hi = nullptr;
        }
    }
    pool.pending_release_bytes.fetch_sub(dropped, std::memory_order_relaxed);
    pool.lock.unlock();
    for (std::size_t i = 0; i < nr; ++i)
        DropRange(ranges[i].lo, ranges[i].hi);
}

#else // non-Linux / Windows / emulation: no span pool

bool OSMemory::IsPoolBacked(void*) {
    return false;
}

void OSMemory::DecommitPooledSpan(void*, std::size_t) {}
void OSMemory::FlushPendingReleases() {}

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
    // Spans >= kDenseSpanFloor are slabs (per-page header writes: dense) and
    // go to THP chunks; smaller spans are large-object spans (sparsely
    // touched) and go to MADV_NOHUGEPAGE chunks.
    if (IsPooledSpanSize(size)) {
        if (void* p = Pool().Carve(size, size >= kDenseSpanFloor)) {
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
        // The decommit itself is deferred and range-merged per chunk (see
        // DecommitPooledSpan).
        DecommitPooledSpan(ptr, size);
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

std::size_t FastAllocTestKeptPages() {
    return OSMemory::KeptHeaderPages();
}

// Test seam: bytes currently parked in deferred pooled-decommit ranges.
// Diagnostic only; the value moves as spans are freed and ranges flushed.
// fast_alloc_purge() drains it back to zero.
std::size_t FastAllocTestPendingReleaseBytes() {
#if !defined(_WIN32) && defined(__linux__) && !FASTALLOC_WINVA
    return Pool().pending_release_bytes.load(std::memory_order_relaxed);
#else
    return 0;
#endif
}
std::size_t FastAllocTestKeptPageLimit() {
    return OSMemory::KeptHeaderPageLimit();
}

} // namespace FastAlloc
