#include "fast_alloc.h"
#include "tls_cache.h"
#include "global_heap.h"
#include "fast_alloc_config.h"
#include "os_memory.h"
#include "debug_aid.h"

#include <cstring>
#include <cerrno>
#include <atomic>
#include <new>
#include <limits>
#include <cinttypes>
#include <cstdio>
#include <cstdlib>

#if !defined(_WIN32)
#include <sys/mman.h>
#include <sys/syscall.h>
#include <sys/uio.h>
#include <unistd.h>
#endif

namespace FastAlloc {

static_assert(sizeof(LargeAllocHeader) == 16, "Header size must align to USER_OFFSET");
static_assert(sizeof(FreeBlock) == 24, "FreeBlock layout contract");

// Sentinel stored in the 'slab' slot of over-aligned blocks:
//   [aligned-32 .. aligned) stash layout:
//     aligned-32: alignment
//     aligned-24: raw (original fast_malloc user pointer)
//     aligned-16: ALIGN_MAGIC   <- read by fast_free as block->slab
//     aligned- 8: requested size
namespace {
constexpr std::uintptr_t ALIGN_MAGIC = 0xA1A2A3A4A5A6A701ull; // odd, never a real Slab*

inline std::size_t EffectivePageSize() {
    // Queries the system page size at runtime for page-aligned allocation sizing.
    return OSMemory::GetPageSize();
}

// One-shot report for a release-build free or realloc whose header does not
// describe a live small block: the slab slot holds no slab address, the class
// index is out of range, or the block has already been returned. The pointer
// is left alone and allocator state is untouched.
#if !FASTALLOC_DEBUG_ENABLED
inline void ReportNotALiveSmallBlock(const char* where, void* ptr, const char* reason,
                                     const void* slab_field, std::uint32_t class_index) {
    // Atomic one-shot reporting to avoid duplicate logs across threads.
    static std::atomic<bool> reported{false};
    if (!reported.exchange(true, std::memory_order_relaxed)) {
        std::fprintf(stderr,
                     "[fastalloc-invariant] %s of %p rejected: %s "
                     "(slab=%#" PRIxPTR ", class_index=%u). The pointer is left alone, "
                     "allocator state is untouched.\n",
                     where, ptr, reason, reinterpret_cast<std::uintptr_t>(slab_field), class_index);
        std::fflush(stderr);
    }
}
#endif // !FASTALLOC_DEBUG_ENABLED

// Checks that a large allocation header has a plausible page-aligned span size.
inline bool LargeHeaderSizePlausible(std::size_t alloc_size) {
    const std::size_t page = EffectivePageSize();
    return alloc_size >= page && (alloc_size % page) == 0 && alloc_size < (1ull << 48);
}

// Logs diagnostic information once when a large allocation header has an invalid size.
inline void ReportCorruptLargeHeader(void* ptr, std::size_t alloc_size) {
    static std::atomic<bool> reported{false};
    if (!reported.exchange(true, std::memory_order_relaxed)) {
        std::fprintf(stderr,
                     "[fastalloc-invariant] corrupt large header at %p: "
                     "alloc_size=%#zx (not a page-rounded span). Pointer "
                     "dropped (leaked), large cache NOT poisoned.\n",
                     ptr, alloc_size);
        std::fflush(stderr);
    }
}

// Logs diagnostic information once when the stash in front of an
// over-aligned block fails validation.
inline void ReportCorruptAlignedStash(void* ptr, const char* field, std::size_t value) {
    static std::atomic<bool> reported{false};
    if (!reported.exchange(true, std::memory_order_relaxed)) {
        std::fprintf(stderr,
                     "[fastalloc-invariant] over-aligned block at %p: stash "
                     "field '%s' = %#zx is inconsistent with the block. "
                     "Pointer dropped (leaked), allocator state protected.\n",
                     ptr, field, value);
        std::fflush(stderr);
    }
}

// Logs diagnostic information once when the free or realloc of a pointer
// outside the allocator's memory is dropped.
inline void ReportOutsideAllocatorMemory(void* ptr) {
    static std::atomic<bool> reported{false};
    if (!reported.exchange(true, std::memory_order_relaxed)) {
        std::fprintf(stderr,
                     "[fastalloc-invariant] free of non-plausible pointer %p "
                     "(outside the address range of the allocator's memory, "
                     "or not 16-byte aligned; never a FastAlloc block). "
                     "Pointer dropped, allocator state protected.\n",
                     ptr);
        std::fflush(stderr);
    }
}

// Logs diagnostic information once if an allocation exit check detects an invalid pointer.
inline void ReportWildReturnValue(void* ptr) {
    static std::atomic<bool> reported{false};
    if (!reported.exchange(true, std::memory_order_relaxed)) {
        std::fprintf(stderr,
                     "[fastalloc-invariant] refusing to return non-plausible "
                     "pointer %p from fast_malloc (leaked, nullptr returned "
                     "instead).\n",
                     ptr);
        std::fflush(stderr);
    }
}

// POSIX asks of malloc that a failed allocation reports ENOMEM. A request
// that cannot be represented is refused the same way: no block exists for it
// either. A successful allocation leaves errno alone.
[[nodiscard]] inline void* ReportAllocationFailure() {
    errno = ENOMEM;
    return nullptr;
}

// Overflow-safe page rounding for request sizing. Returns false when
// 'n + header + page slack' cannot be represented; callers must then fail
// the request (nullptr) instead of wrapping to an invalid span.
inline bool PageRoundUpChecked(std::size_t n, std::size_t header, std::size_t& out) {
    const std::size_t page = EffectivePageSize();
    // Page sizes are powers of two, so 'page - 1' never overflows.
    if (n > (std::numeric_limits<std::size_t>::max)() - header - (page - 1)) {
        return false;
    }
    out = (n + header + page - 1) & ~(page - 1);
    return true;
}

// Defined when a large span can be moved to a new address without copying it
// in a way ThreadSanitizer can follow (see MoveSpanForThreadSanitizer).
#if FASTALLOC_THREAD_SANITIZER && defined(__linux__) && !defined(FASTALLOC_WINVA_EMULATION) &&     \
    defined(MREMAP_DONTUNMAP) && defined(SYS_process_vm_readv) && defined(SYS_process_vm_writev)
#define FASTALLOC_TSAN_PAGE_MOVE 1
#else
#define FASTALLOC_TSAN_PAGE_MOVE 0
#endif

#if FASTALLOC_TSAN_PAGE_MOVE
// Copies one word between 'word' and the address 'address' of this process
// through the kernel. An unmapped address is reported as false instead of a
// crash, and the sanitizer does not learn of the access, so no record of it
// stays behind in its bookkeeping.
[[nodiscard]] inline bool CopyWordThroughKernel(unsigned long long& word, void* address,
                                                bool write) {
    ::iovec local{&word, sizeof(word)};
    ::iovec remote{address, sizeof(word)};
    const long copied = syscall(write ? SYS_process_vm_writev : SYS_process_vm_readv, getpid(),
                                &local, 1UL, &remote, 1UL, 0UL);
    return copied == static_cast<long>(sizeof(word));
}

// Value that tells one mapping of the allocator apart from anything another
// thread may map at the same addresses.
[[nodiscard]] inline unsigned long long NextSpanMarker(const void* address) {
    static std::atomic<unsigned long long> counter{0};
    const unsigned long long value =
        reinterpret_cast<std::uintptr_t>(address) ^
        (counter.fetch_add(0x9E3779B97F4A7C15ull, std::memory_order_relaxed) +
         0x2545F4914F6CDD1Dull);
    return value ? value : 1;
}

// Moves a large span to a new address without copying its bytes, in a way
// ThreadSanitizer can follow. It observes mmap and munmap, but not mremap: a
// range that the kernel maps or releases inside mremap keeps the records of
// whoever used these addresses before, and the sanitizer later reports them
// as data races. Every range the span passes through here is therefore one
// this function mapped itself, whose bookkeeping starts clean.
//
//  1. The destination is mapped at the full new size. The part beyond the old
//     size is released again at once.
//  2. mremap(MREMAP_DONTUNMAP | MREMAP_FIXED) moves the old pages onto the
//     start of the destination. The kernel refuses to change the size in this
//     mode, so exactly the old size is moved. The old range stays mapped, so
//     the kernel cannot hand its addresses to another thread yet. It is
//     released with munmap, which also clears its bookkeeping.
//  3. The mapping is extended in place over the part released in step 1. That
//     part was never used by anyone else unless another thread's mapping
//     landed there in the meantime, in which case the move starts over from
//     the new address.
//
// On entry 'base' is the address of the span and 'span' its size; on return
// 'base' is the address the span has then. Returns true when the span covers
// 'new_span' bytes at that address. Returns false when the caller has to copy
// the block; the span then still has 'span' bytes, possibly at a new address.
[[nodiscard]] bool MoveSpanForThreadSanitizer(void*& base, std::size_t span, std::size_t new_span) {
    unsigned char* current = static_cast<unsigned char*>(base);
    for (int attempt = 0; attempt < 3; ++attempt) {
        void* mapped =
            mmap(nullptr, new_span, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (mapped == MAP_FAILED) {
            break;
        }
        unsigned char* target = static_cast<unsigned char*>(mapped);
        // Recorded before anything is read or written through it.
        NoteHeapMapping(target, new_span);
        // A marker at the start of the destination tells after a refusal
        // whether that start is still this thread's mapping (see below).
        unsigned long long marker = NextSpanMarker(target);
        const bool marked = CopyWordThroughKernel(marker, target, true);
        munmap(target + span, new_span - span);
        void* moved =
            mremap(current, span, span, MREMAP_MAYMOVE | MREMAP_DONTUNMAP | MREMAP_FIXED, target);
        if (moved != target) {
            // The kernel releases the start of the destination before it
            // checks whether the old range can be moved. Once released,
            // another thread may receive these addresses, so they are never
            // released again here unless the marker shows that the start is
            // still this thread's mapping: a refusal that changed nothing,
            // such as one for a process that is close to the kernel's limit
            // on the number of mappings.
            unsigned long long seen = 0;
            if (marked && CopyWordThroughKernel(seen, target, false) && seen == marker) {
                munmap(target, span);
            }
            break;
        }
        // The old range is still mapped, with empty pages.
        munmap(current, span);
        void* grown = mremap(target, span, new_span, 0);
        if (grown != MAP_FAILED) {
            base = target;
            return true;
        }
        current = target;
    }
    base = current;
    return false;
}
#endif

#if FASTALLOC_DEBUG_ENABLED
// --------------------------------------------------------------------------
// Debug validation shared by the allocation entry points
// --------------------------------------------------------------------------
[[noreturn]] void FatalDebug(Violation kind, void* ptr, std::size_t size, const char* where) {
    ViolationInfo info{};
    info.kind = kind;
    info.ptr = ptr;
    info.size = size;
    info.where = where;
    info.caller = FAST_RETURN_ADDRESS();
    info.has_record = 0;
    ReportViolation(info);
}

// Verify the "freed poison / fresh fill" head+tail windows of a reused block.
void CheckReusePattern(const unsigned char* user, std::size_t usable) {
    constexpr std::size_t kSample = 256;
    const unsigned char* p = user;
    std::size_t head = usable < kSample ? usable : kSample;
    // Blocks straight out of the slab free list had their first 8 bytes
    // clobbered by list links, so start at +8.
    for (std::size_t i = 8; i < head; ++i) {
        if (p[i] != debug::POISON_FREE && p[i] != debug::FRESH) {
            FatalDebug(Violation::PoisonDisturbed, const_cast<unsigned char*>(p) + i, usable,
                       "use-after-free write detected on allocation");
        }
    }
    if (usable > 2 * kSample) {
        for (std::size_t i = usable - kSample; i < usable; ++i) {
            if (p[i] != debug::POISON_FREE && p[i] != debug::FRESH) {
                FatalDebug(Violation::PoisonDisturbed, const_cast<unsigned char*>(p) + i, usable,
                           "use-after-free write detected on allocation");
            }
        }
    }
}

void RegistryInsertOrFail(void* user, std::size_t size, std::size_t usable, bool large,
                          uint32_t klass, const char* where) {
    AllocRecord rec{};
    rec.ptr = user;
    rec.size = size;
    rec.usable = usable;
    rec.thread_id = CurrentThreadId();
    rec.class_or_large = large ? 0xFFFFFFFFu : klass;
    AllocRecord existing{};
    if (!AllocRegistry::GetInstance().Insert(rec, &existing)) {
        ViolationInfo info{};
        info.kind = Violation::DoubleFree; // pointer already live -> double alloc
        info.ptr = user;
        info.size = size;
        info.where = where;
        info.caller = FAST_RETURN_ADDRESS();
        info.record = existing;
        info.has_record = 1;
        ReportViolation(info);
    }
}

// Common debug bookkeeping for a block handed to the user.
void DebugOnAllocSmall(void* user, std::size_t size, std::size_t class_index) {
    FreeBlock* block = reinterpret_cast<FreeBlock*>(static_cast<char*>(user) - USER_OFFSET);
    std::size_t block_size = ClassIndexToSize(class_index);
    std::size_t usable = UsableSize(class_index);
    CheckReusePattern(static_cast<unsigned char*>(user), usable);
    debug_check::WriteFrontCanary(&block->canary);
    // Red zone spans from end-of-request to end-of-BLOCK (includes the
    // RED_ZONE_RESERVE tail), so it is never empty.
    debug_check::FillRearRedZone(static_cast<char*>(user) + size, block_size - USER_OFFSET - size);
    RegistryInsertOrFail(user, size, usable, false, static_cast<uint32_t>(class_index),
                         "fast_malloc: allocation of an already-live pointer");
}

void DebugOnAllocLarge(void* user, std::size_t size, std::size_t alloc_size) {
    std::size_t usable = alloc_size - sizeof(LargeAllocHeader);
    // UAF check: the sample windows must be all-zero (fresh mmap), all
    // POISON_FREE (cached after a free) or all FRESH (prior debug fill).
    {
        constexpr std::size_t kSample = 256;
        const unsigned char* p = static_cast<const unsigned char*>(user);
        std::size_t head = usable < kSample ? usable : kSample;
        auto ok_byte = [](unsigned char b) {
            return b == debug::POISON_FREE || b == debug::FRESH || b == 0x00;
        };
        for (std::size_t i = 0; i < head; ++i) {
            if (!ok_byte(p[i])) {
                FatalDebug(Violation::PoisonDisturbed, const_cast<unsigned char*>(p) + i, usable,
                           "use-after-free write detected on large allocation");
            }
        }
        if (usable > 2 * kSample) {
            for (std::size_t i = usable - kSample; i < usable; ++i) {
                if (!ok_byte(p[i])) {
                    FatalDebug(Violation::PoisonDisturbed, const_cast<unsigned char*>(p) + i,
                               usable, "use-after-free write detected on large allocation");
                }
            }
        }
    }
    debug_check::FillRearRedZone(static_cast<char*>(user) + size, usable - size);
    RegistryInsertOrFail(user, size, usable, true, 0,
                         "fast_malloc(large): allocation of an already-live pointer");
}

// Common debug validation when the user returns a block.
AllocRecord DebugOnFreeSmall(void* user, FreeBlock* block) {
    AllocRecord rec{};
    if (!AllocRegistry::GetInstance().Erase(user, &rec)) {
        FatalDebug(Violation::DoubleFree, user, 0,
                   "fast_free: pointer is not live (double free or invalid free)");
    }
    // The slab the header names has to own the block; the header sits right
    // before the user area and can be overwritten by the program.
    if (const char* problem = BlockSlabProblem(block, GlobalHeap::NUM_ARENAS)) {
        FatalDebug(NamesNoSlab(block) ? Violation::BadSlabMagic : Violation::BadBlockHeader, user,
                   0, problem);
    }
    if (!debug_check::FrontCanaryOk(&block->canary)) {
        FatalDebug(Violation::FrontCanaryBroken, user, rec.size,
                   "fast_free: front canary destroyed (buffer underflow)");
    }
    std::size_t block_size = ClassIndexToSize(block->class_index);
    if (!debug_check::RearRedZoneOk(static_cast<char*>(user) + rec.size,
                                    block_size - USER_OFFSET - rec.size)) {
        FatalDebug(Violation::RearCanaryBroken, user, rec.size,
                   "fast_free: rear red zone destroyed (buffer overflow)");
    }
    debug_check::PoisonFreed(user, UsableSize(block->class_index));
    return rec;
}

AllocRecord DebugOnFreeLarge(void* user, LargeAllocHeader* header) {
    AllocRecord rec{};
    if (!AllocRegistry::GetInstance().Erase(user, &rec)) {
        FatalDebug(Violation::DoubleFree, user, 0,
                   "fast_free: pointer is not live (double free or invalid free)");
    }
    if (reinterpret_cast<std::uintptr_t>(header->slab) != debug::LARGE_MAGIC) {
        FatalDebug(Violation::BadLargeMagic, user, 0,
                   "fast_free: large header magic destroyed (buffer underflow)");
    }
    // alloc_size must be page-aligned and match the recorded span exactly;
    // any other value means the header (ptr-8..ptr-1) was overwritten.
    {
        std::size_t page = OSMemory::GetPageSize();
        if (rec.usable != 0 && header->alloc_size != rec.usable + sizeof(LargeAllocHeader)) {
            FatalDebug(Violation::BadLargeMagic, user, rec.size,
                       "fast_free: large header size field corrupted (buffer underflow)");
        }
        if (header->alloc_size < sizeof(LargeAllocHeader) + 1 || (header->alloc_size % page) != 0) {
            FatalDebug(Violation::BadLargeMagic, user, header->alloc_size,
                       "fast_free: large header size field corrupted (buffer underflow)");
        }
    }
    std::size_t usable = rec.usable;
    if (usable == 0)
        usable = header->alloc_size - sizeof(LargeAllocHeader);
    if (!debug_check::RearRedZoneOk(static_cast<char*>(user) + rec.size, usable - rec.size)) {
        FatalDebug(Violation::RearCanaryBroken, user, rec.size,
                   "fast_free: rear red zone destroyed (buffer overflow)");
    }
    debug_check::PoisonFreed(user, usable);
    return rec;
}
#endif // FASTALLOC_DEBUG_ENABLED

// Entry guard of the free and realloc paths for a pointer that cannot be a
// user pointer (IsPlausibleUserPtr). Such a pointer was never a block, so
// nothing is read through it. Debug builds do not let every one of them
// pass unnoticed: an aligned address in the range where the program's own
// objects live is a stack or static object, an address at the edge of the
// allocator's memory, or garbage among them, and is reported like any other
// foreign pointer. The null page, misaligned values and addresses beyond
// that range are dropped in every build.
inline bool RejectOutsideAllocatorMemory(const char* where, void* ptr) {
    if (FAST_LIKELY(IsPlausibleUserPtr(ptr))) {
        return false;
    }
#if FASTALLOC_DEBUG_ENABLED
    const std::uintptr_t v = reinterpret_cast<std::uintptr_t>(ptr);
    if (v >= kLowestMappedAddress && v < kHighestUserObjectAddress &&
        (v & (std::uintptr_t)0xF) == 0) {
        // Readable while the violation handler runs; the handler does not return.
        char site[256];
        std::snprintf(site, sizeof(site),
                      "%s: %p is outside the memory this allocator handed "
                      "out (a stack or static object of the program, an "
                      "address at the edge of its memory, or garbage); "
                      "it was never a FastAlloc block",
                      where, ptr);
        FatalDebug(Violation::InvalidFree, ptr, 0, site);
    }
#else
    (void)where;
#endif
    ReportOutsideAllocatorMemory(ptr);
    return true;
}

} // namespace

// ===========================================================================
// Core allocation entry points
// ===========================================================================
void* fast_malloc(std::size_t size) {
    // Zero-size policy: unique non-null pointer.
    if (size == 0)
        size = 1;

    if (FAST_UNLIKELY(size > MaxSmallRequest())) {
        std::size_t alloc_size = size + sizeof(LargeAllocHeader);
        if (FAST_UNLIKELY(alloc_size < size))
            return ReportAllocationFailure();

        std::size_t page_size = EffectivePageSize();
        if (FAST_UNLIKELY(alloc_size > (std::numeric_limits<std::size_t>::max)() - page_size + 1)) {
            return ReportAllocationFailure();
        }
        alloc_size = (alloc_size + page_size - 1) & ~(page_size - 1);

        // AllocateLargeCached handles both TLS bins and GlobalHeap Arena fallbacks
        TLSCache& tls = TLSCache::GetFast();
        void* cached_mem = tls.AllocateLargeCached(alloc_size);
        if (cached_mem) {
            // Exit gate: the memory comes from OSMemory::AllocatePages or a
            // moving mremap, both of which record its address range.
            if (FAST_UNLIKELY(!IsPlausibleUserPtr(cached_mem))) {
#if FASTALLOC_DEBUG_ENABLED
                FatalDebug(Violation::InternalInvariant, cached_mem, 0,
                           "fast_malloc: a large block lies outside the recorded "
                           "range of the allocator's memory");
#endif
                ReportWildReturnValue(cached_mem);
                return ReportAllocationFailure();
            }
            // Count the span's usable bytes so alloc and free statistics balance.
            LargeAllocHeader* h = reinterpret_cast<LargeAllocHeader*>(
                static_cast<char*>(cached_mem) - sizeof(LargeAllocHeader));
#if FASTALLOC_DEBUG_ENABLED
            // The cache may serve a LARGER span than requested (class fit);
            // poison/red-zone math must use the span's real size, read from
            // the header AllocateLargeCached just wrote.
            DebugOnAllocLarge(cached_mem, size, h->alloc_size);
#endif
            tls.CountLargeAlloc(h->alloc_size - sizeof(LargeAllocHeader));
#if FASTALLOC_LOGGING_ENABLED
            LogEvent(LogLevel::Trace, "alloc-large", "ptr=%p size=%zu span=%zu", cached_mem, size,
                     alloc_size);
#endif
            return cached_mem;
        }
        return ReportAllocationFailure();
    }

    std::size_t class_index = RequestToClass(size);
    TLSCache& tls = TLSCache::GetFast();
    FreeBlock* block = static_cast<FreeBlock*>(tls.AllocateBlock(class_index));
    if (FAST_UNLIKELY(!block))
        return ReportAllocationFailure();

    void* user = reinterpret_cast<char*>(block) + USER_OFFSET;
    // Exit gate: every slab lies in memory obtained through
    // OSMemory::AllocatePages, which records its address range.
    if (FAST_UNLIKELY(!IsPlausibleUserPtr(user))) {
#if FASTALLOC_DEBUG_ENABLED
        FatalDebug(Violation::InternalInvariant, user, 0,
                   "fast_malloc: a small block lies outside the recorded range "
                   "of the allocator's memory");
#endif
        ReportWildReturnValue(user);
        return ReportAllocationFailure();
    }
#if FASTALLOC_DEBUG_ENABLED
    DebugOnAllocSmall(user, size, class_index);
    // Exact requested bytes: the debug registry's free path counts rec.size.
    tls.CountSmallAlloc(size);
#else
    // Usable bytes: tracked so alloc and free statistics balance.
    tls.CountSmallAlloc(UsableSize(class_index));
#endif
#if FASTALLOC_LOGGING_ENABLED
    LogEvent(LogLevel::Trace, "alloc-small", "ptr=%p size=%zu class=%zu", user, size, class_index);
#endif
    return user;
}

void fast_free(void* ptr) {
    if (!ptr)
        return;

    // A pointer outside the allocator's memory was never a block: dropped
    // before its header is read.
    if (FAST_UNLIKELY(RejectOutsideAllocatorMemory("fast_free", ptr))) {
        return;
    }

    FreeBlock* block = reinterpret_cast<FreeBlock*>(static_cast<char*>(ptr) - USER_OFFSET);
    void* slab_field = block->slab;

    // A large block is live only while its header carries the liveness marker.
    // Once the span has been returned that slot holds the link of whichever
    // list the span is parked on (null, or a 16-aligned entry address), so a
    // returned span never reads as live from here on.
    if (FAST_UNLIKELY(reinterpret_cast<std::uintptr_t>(slab_field) == kLargeLiveMagic)) {
        LargeAllocHeader* header =
            reinterpret_cast<LargeAllocHeader*>(static_cast<char*>(ptr) - sizeof(LargeAllocHeader));
        std::size_t alloc_size = header->alloc_size;
#if FASTALLOC_DEBUG_ENABLED
        DebugOnFreeLarge(ptr, header);
        alloc_size = header->alloc_size; // header validated; size trustworthy
#else
        // Validate large header span size before caching or returning.
        if (FAST_UNLIKELY(!LargeHeaderSizePlausible(alloc_size))) {
            ReportCorruptLargeHeader(ptr, alloc_size);
            return;
        }
#endif
        TLSCache::GetFast().CountLargeFree(alloc_size - sizeof(LargeAllocHeader));
#if FASTALLOC_LOGGING_ENABLED
        LogEvent(LogLevel::Trace, "free-large", "ptr=%p span=%zu", ptr, alloc_size);
#endif
        // Return to large allocation cache (TLS -> GlobalHeap)
        TLSCache::GetFast().DeallocateLargeCached(header, alloc_size);
        return;
    }

    if (FAST_UNLIKELY(reinterpret_cast<std::uintptr_t>(slab_field) == ALIGN_MAGIC)) {
        // Over-aligned block: recover the raw pointer from the stash and
        // recurse. The stash also lets realloc recover the original size.
        // The stash is user-writable, so revalidate before recursing:
        // alignment must be a supported power of two and
        // raw must round-trip (round_up(raw + 32, alignment) == ptr).
        // Without the round-trip, a forged raw converts an adjacent-buffer
        // overflow into a constrained invalid-free primitive.
        std::size_t alignment = *reinterpret_cast<std::size_t*>(static_cast<char*>(ptr) - 32);
        void* raw = *reinterpret_cast<void**>(static_cast<char*>(ptr) - 24);
        const char* bad_field = "alignment";
        bool stash_ok = alignment >= ALIGNMENT && alignment <= MAX_ALIGNMENT &&
                        (alignment & (alignment - 1)) == 0;
        if (FAST_LIKELY(stash_ok)) {
            bad_field = "raw";
            char* expect = reinterpret_cast<char*>(
                (reinterpret_cast<std::uintptr_t>(raw) + 32 + alignment - 1) & ~(alignment - 1));
            stash_ok = expect == static_cast<char*>(ptr);
        }
        if (FAST_UNLIKELY(!stash_ok)) {
            ReportCorruptAlignedStash(ptr, bad_field,
                                      bad_field[0] == 'a' ? alignment
                                                          : reinterpret_cast<std::uintptr_t>(raw));
            return; // drop (leak) rather than free a forged raw
        }
#if FASTALLOC_DEBUG_ENABLED
        {
            // The registry tracks the ALIGNED pointer; rebuild the raw
            // pointer's record so fast_free(raw) validates normally.
            AllocRecord rec{};
            if (AllocRegistry::GetInstance().Erase(ptr, &rec)) {
                rec.ptr = raw;
                rec.size = rec.size + alignment + 32;
                AllocRegistry::GetInstance().Insert(rec, nullptr);
            }
        }
#endif
        fast_free(raw);
        return;
    }

    // Small block. Its header names a slab and a size class; a header that
    // names neither belongs to a span that was already returned, or to
    // memory the allocator never issued.
#if FASTALLOC_DEBUG_ENABLED
    AllocRecord rec = DebugOnFreeSmall(ptr, block);
    if (TLSCache::GetFast().DeallocateBlock(rec.class_or_large, block)) {
        TLSCache::GetFast().CountSmallFree(rec.size);
    }
#else
    if (FAST_UNLIKELY(!IsPlausibleHeapPtr(slab_field) || block->class_index >= NUM_SIZE_CLASSES)) {
        ReportNotALiveSmallBlock("fast_free", ptr,
                                 IsPlausibleHeapPtr(slab_field) ? "class_index is out of range"
                                                                : "the header names no slab",
                                 slab_field, block->class_index);
        return;
    }
    // The free is accounted for only if the cache takes the block.
    const std::size_t freed_bytes = UsableSize(block->class_index);
    TLSCache& tls = TLSCache::GetFast();
    if (tls.DeallocateBlock(block->class_index, block)) {
        tls.CountSmallFree(freed_bytes);
    }
#endif
#if FASTALLOC_LOGGING_ENABLED
    LogEvent(LogLevel::Trace, "free-small", "ptr=%p", ptr);
#endif
}

void fast_free_sized(void* ptr, std::size_t size) {
    if (!ptr)
        return;

    // A pointer outside the allocator's memory was never a block: dropped
    // before its header is read.
    if (FAST_UNLIKELY(RejectOutsideAllocatorMemory("fast_free_sized", ptr))) {
        return;
    }

    if (FAST_UNLIKELY(size > MaxSmallRequest())) {
        fast_free(ptr); // large or aligned: full path
        return;
    }

    FreeBlock* block = reinterpret_cast<FreeBlock*>(static_cast<char*>(ptr) - USER_OFFSET);

    // If the header shows this is not a plain small block (a large span, an
    // over-aligned block, a span that was already returned, memory the
    // allocator never issued, or a mismatched size hint), fall back to the
    // fully general path, which decides what to do with it.
    void* slab_field = block->slab;
    if (FAST_UNLIKELY(reinterpret_cast<std::uintptr_t>(slab_field) == kLargeLiveMagic ||
                      reinterpret_cast<std::uintptr_t>(slab_field) == ALIGN_MAGIC ||
                      !IsPlausibleHeapPtr(slab_field))) {
        fast_free(ptr);
        return;
    }
#if FASTALLOC_DEBUG_ENABLED
    // Registry is the source of truth for the class; also cross-checks the hint.
    fast_free(ptr);
    return;
#endif

    // Release fast path. The hint selects the size class of the bin to use;
    // the header's class_index is still read and must agree with it, or the
    // block goes through the general path.
    std::size_t class_index = RequestToClass(size);
    // Verify the caller's size hint against the block header; if mismatched, fallback to standard
    // free.
    if (FAST_UNLIKELY(static_cast<std::size_t>(block->class_index) != class_index)) {
        fast_free(ptr);
        return;
    }
    // Maintain deallocation statistics, and only for a free the cache takes.
    const std::size_t freed_bytes = UsableSize(class_index);
    TLSCache& tls = TLSCache::GetFast();
    if (tls.DeallocateBlock(class_index, block)) {
        tls.CountSmallFree(freed_bytes);
    }
}

void* fast_calloc(std::size_t num, std::size_t size) {
    if (num != 0 && size > (static_cast<std::size_t>(-1) / num)) {
        return ReportAllocationFailure();
    }
    std::size_t total = num * size;
    void* ptr = fast_malloc(total);
    if (ptr && total > 0) {
        std::memset(ptr, 0, total);
    }
    return ptr;
}

// Updates debug registry and red-zone tracking when a large span is shrunk in place.
#if FASTALLOC_DEBUG_ENABLED
namespace {
void DebugUpdateKeptLargeSpan(void* ptr, std::size_t new_size, std::size_t span_usable) {
    if (span_usable < new_size)
        return; // defensive; caller guarantees
    AllocRecord rec{};
    if (AllocRegistry::GetInstance().Erase(ptr, &rec)) {
        rec.size = new_size; // logical size changed; span (rec.usable) did not
        AllocRegistry::GetInstance().Insert(rec, nullptr);
    }
    debug_check::FillRearRedZone(static_cast<char*>(ptr) + new_size, span_usable - new_size);
}
} // namespace
#endif

void* fast_realloc(void* ptr, std::size_t new_size) {
    TLSCache::GetFast().CountRealloc();

    // C11 semantics: realloc(p, 0) == free(p), returns nullptr.
    if (new_size == 0) {
        fast_free(ptr);
        return nullptr;
    }
    if (!ptr) {
        return fast_malloc(new_size);
    }

    // A pointer outside the allocator's memory was never a block: rejected
    // before its header is read.
    if (FAST_UNLIKELY(RejectOutsideAllocatorMemory("fast_realloc", ptr))) {
        errno = EINVAL;
        return nullptr;
    }

#if FASTALLOC_DEBUG_ENABLED
    // realloc resizes only a block its caller still owns. A pointer that is
    // not in the registry was already returned, or was never issued, and is
    // rejected exactly like a second free. The record is put straight back:
    // the paths below update it and the final free erases it.
    {
        AllocRecord live{};
        if (!AllocRegistry::GetInstance().Erase(ptr, &live)) {
            FatalDebug(Violation::DoubleFree, ptr, 0,
                       "fast_realloc: pointer is not live (double free or use "
                       "after free)");
        }
        AllocRegistry::GetInstance().Insert(live, nullptr);
    }
#endif

    FreeBlock* block = reinterpret_cast<FreeBlock*>(static_cast<char*>(ptr) - USER_OFFSET);
    void* slab_field = block->slab;

    // ---- Over-aligned blocks ------------------------------------------------
    if (FAST_UNLIKELY(reinterpret_cast<std::uintptr_t>(slab_field) == ALIGN_MAGIC)) {
        // Stash (written by fast_aligned_alloc): [alignment][raw][MAGIC][size]
        // at ptr-32/-24/-16/-8. The stash lives in user-writable memory, so
        // every field is revalidated before use:
        //   1. alignment: power of two within the supported range.
        //   2. old_size: at most what fast_aligned_alloc could have stashed
        //      (raw_size = size + alignment + 32 must not have overflowed)
        //      AND at most what the raw block can hold BELOW the aligned
        //      pointer (old_size + (ptr - raw) <= usable(raw)) so a forged
        //      size cannot make the grow-copy read past the span. The bound
        //      is measured from the ALIGNED pointer, not the raw base: the
        //      copy reads [ptr, ptr + old_size), and up to
        //      32 + alignment - 1 bytes of the raw region lie BELOW ptr, so
        //      a raw-relative bound (old_size + 32 <= usable) would admit
        //      forged sizes that overread the raw block by up to
        //      alignment-1 bytes - into the next block, or past the slab's
        //      mapping for the last block.
        //   3. raw: round-trips - round_up(raw + 32, alignment) == ptr - so
        //      a forged raw cannot aim the recursive fast_free at an
        //      unrelated block.
        std::size_t alignment = *reinterpret_cast<std::size_t*>(static_cast<char*>(ptr) - 32);
        void* raw = *reinterpret_cast<void**>(static_cast<char*>(ptr) - 24);
        std::size_t old_size = *reinterpret_cast<std::size_t*>(static_cast<char*>(ptr) - 8);
        // Names the field under validation, so a failure is reported
        // against the field that caused it.
        const char* bad_field = "alignment";
        bool stash_ok = alignment >= ALIGNMENT && alignment <= MAX_ALIGNMENT &&
                        (alignment & (alignment - 1)) == 0;
        if (FAST_LIKELY(stash_ok)) {
            bad_field = "raw";
            // A round-trip-passing raw always lies inside this allocation's
            // own span, so reading the raw block's header below is safe.
            char* expect = reinterpret_cast<char*>(
                (reinterpret_cast<std::uintptr_t>(raw) + 32 + alignment - 1) & ~(alignment - 1));
            stash_ok = expect == static_cast<char*>(ptr);
        }
        if (FAST_LIKELY(stash_ok)) {
            bad_field = "size";
            stash_ok = old_size <= (std::numeric_limits<std::size_t>::max)() - alignment - 32;
        }
        if (FAST_LIKELY(stash_ok)) {
            // Capacity cross-check against the raw block's true size. The
            // bytes the grow-copy may read start at ptr, so the bound is
            // (ptr - raw) + old_size <= usable: 'align_offset' is the
            // alignment slack + stash below the aligned pointer (>= 32).
            const std::size_t align_offset = static_cast<std::size_t>(
                static_cast<const char*>(ptr) - static_cast<const char*>(raw));
            FreeBlock* raw_block =
                reinterpret_cast<FreeBlock*>(static_cast<char*>(raw) - USER_OFFSET);
            void* raw_slab = raw_block->slab;
            const bool raw_is_large = reinterpret_cast<std::uintptr_t>(raw_slab) == kLargeLiveMagic;
            if (raw_is_large) {
                LargeAllocHeader* raw_header = reinterpret_cast<LargeAllocHeader*>(
                    static_cast<char*>(raw) - sizeof(LargeAllocHeader));
                if (FAST_UNLIKELY(!LargeHeaderSizePlausible(raw_header->alloc_size))) {
                    bad_field = "raw"; // not a real block start
                    stash_ok = false;
                } else {
                    stash_ok = old_size + align_offset <=
                               raw_header->alloc_size - sizeof(LargeAllocHeader);
                }
            } else if (FAST_UNLIKELY(!IsPlausibleHeapPtr(raw_slab) ||
                                     static_cast<std::size_t>(raw_block->class_index) >=
                                         NUM_SIZE_CLASSES)) {
                bad_field = "raw"; // not a real block start
                stash_ok = false;
            } else {
#if !FASTALLOC_DEBUG_ENABLED
                // The raw block goes back on a free list together with the
                // aligned pointer, and the record in front of the aligned
                // pointer outlives that free: liveness is decided by the raw
                // block's stamp, never by the record.
                if (FAST_UNLIKELY(raw_block->canary != BlockLiveStamp())) {
                    ReportNotALiveSmallBlock("fast_realloc", raw, "the block was already freed",
                                             raw_slab, raw_block->class_index);
                    errno = EINVAL;
                    return nullptr;
                }
#endif
                stash_ok = old_size + align_offset <= UsableSize(raw_block->class_index);
            }
        }
        if (FAST_UNLIKELY(!stash_ok)) {
            const std::size_t bad_value =
                bad_field[0] == 'a'
                    ? alignment
                    : (bad_field[0] == 'r' ? reinterpret_cast<std::uintptr_t>(raw) : old_size);
            ReportCorruptAlignedStash(ptr, bad_field, bad_value);
            errno = EINVAL;
            return nullptr;
        }
        if (new_size <= old_size) {
            // Keep alignment; record the new logical size in the stash so a
            // later grow-copy moves exactly the live bytes.
            *reinterpret_cast<std::size_t*>(static_cast<char*>(ptr) - 8) = new_size;
#if FASTALLOC_DEBUG_ENABLED
            // The registry record must track the new logical size exactly
            // like the small/large in-place paths do; skipping it would
            // over-report current_live_bytes by (old_size - new_size) until
            // the block was freed. The rear
            // red zone must be repainted for the same reason: the aligned
            // free path reconstructs the RAW record at
            // rec.size + alignment + 32 and validates the zone from there
            // to the raw span end - originally painted for the OLD size,
            // that region now contains live shrunken-payload bytes.
            {
                AllocRecord rec{};
                if (AllocRegistry::GetInstance().Erase(ptr, &rec)) {
                    rec.size = new_size;
                    AllocRegistry::GetInstance().Insert(rec, nullptr);
                    // NOTE: distinct name from the validation block's 'raw'
                    // above - MSVC /W4 flags the shadowing as C4456 and the
                    // project compiles with warnings-as-errors.
                    void* raw_base = *reinterpret_cast<void**>(static_cast<char*>(ptr) - 24);
                    std::size_t zone_begin_offset = new_size + alignment + 32;
                    if (rec.usable > zone_begin_offset) {
                        debug_check::FillRearRedZone(static_cast<char*>(raw_base) +
                                                         zone_begin_offset,
                                                     rec.usable - zone_begin_offset);
                    }
                }
            }
#endif
            return ptr;
        }
        void* new_ptr = fast_aligned_alloc(alignment, new_size);
        // The alignment was validated above, so this is a failure to get
        // memory; realloc reports it itself, not through the inner call.
        if (FAST_UNLIKELY(!new_ptr))
            return ReportAllocationFailure();
        std::memcpy(new_ptr, ptr, old_size < new_size ? old_size : new_size);
        fast_free(ptr);
        return new_ptr;
    }

    // A large block is live only while its header carries the liveness
    // marker; a returned span carries a list link in the same slot.
    const bool is_large = reinterpret_cast<std::uintptr_t>(slab_field) == kLargeLiveMagic;

    std::size_t old_size = 0;
    if (is_large) {
        LargeAllocHeader* header =
            reinterpret_cast<LargeAllocHeader*>(static_cast<char*>(ptr) - sizeof(LargeAllocHeader));
        // Validate header alloc_size before sizing shrink or grow operations.
        if (FAST_UNLIKELY(!LargeHeaderSizePlausible(header->alloc_size))) {
            ReportCorruptLargeHeader(ptr, header->alloc_size);
            errno = EINVAL;
            return nullptr;
        }
        old_size = header->alloc_size - sizeof(LargeAllocHeader);
    } else {
        // fast_free validates class_index before indexing the size tables;
        // this path must too, or a corrupted header makes UsableSize read
        // past the table and use garbage as the shrink/copy bound. Same
        // guard, same contract: reject, never read.
        // DEBUG keeps its fatal-by-design contract (registry machinery).
        if (FAST_UNLIKELY(static_cast<std::size_t>(block->class_index) >= NUM_SIZE_CLASSES)) {
#if FASTALLOC_DEBUG_ENABLED
            ViolationInfo info{};
            info.kind = Violation::InternalInvariant;
            info.ptr = ptr;
            info.where = "fast_realloc: block header class_index out of "
                         "range (corrupt header)";
            info.caller = FAST_RETURN_ADDRESS();
            ReportViolation(info);
#else
            ReportNotALiveSmallBlock("fast_realloc", ptr, "class_index is out of range", slab_field,
                                     block->class_index);
            errno = EINVAL;
            return nullptr;
#endif
        }
#if !FASTALLOC_DEBUG_ENABLED
        // The header must also name a slab: a small block always does, while
        // a returned span or foreign memory does not.
        if (FAST_UNLIKELY(!IsPlausibleHeapPtr(slab_field))) {
            ReportNotALiveSmallBlock("fast_realloc", ptr, "the header names no slab", slab_field,
                                     block->class_index);
            errno = EINVAL;
            return nullptr;
        }
        // A block on a free list is not live: returning it stamps the block,
        // handing it out stamps it back. Resizing a returned block would hand
        // a dangling pointer back (shrink) or copy out of memory the
        // allocator holds (grow), so it is rejected like any other non-live
        // pointer.
        if (FAST_UNLIKELY(block->canary != BlockLiveStamp())) {
            ReportNotALiveSmallBlock("fast_realloc", ptr, "the block was already freed", slab_field,
                                     block->class_index);
            errno = EINVAL;
            return nullptr;
        }
#endif
        old_size = UsableSize(block->class_index);
    }

    if (new_size <= old_size) {
        bool should_shrink = false;
        if (FAST_LIKELY(!is_large)) {
            // Shrink-copy only when the memory actually warrants it: the
            // new class would hold the request in less than HALF the
            // current block. A resize that stays within half keeps its
            // block in place - in particular a block that carries growth
            // slack (allocated at 2x its request, see the copy path below)
            // is not shrunk right back for a resize that still fits within
            // that slack; a "shrink" of one or two size classes saved at
            // most a few hundred bytes and paid a full copy plus a bin
            // round-trip. Below half, the copy reclaims at least the
            // block's own size.
            std::size_t new_class_index = RequestToClass(new_size);
            if (ClassIndexToSize(new_class_index) * 2 <= ClassIndexToSize(block->class_index))
                should_shrink = true;
        } else {
            std::size_t page_size = EffectivePageSize();
            if (old_size - new_size >= page_size)
                should_shrink = true;
        }
        if (!should_shrink) {
#if FASTALLOC_DEBUG_ENABLED
            // In-place reuse (no move): the logical size changed, so the
            // registry record and the red zone must track the new size.
            // Without this, a legal write into the newly exposed region
            // would trip the OLD red zone (false positive).
            {
                AllocRecord rec{};
                if (AllocRegistry::GetInstance().Erase(ptr, &rec)) {
                    rec.size = new_size;
                    AllocRegistry::GetInstance().Insert(rec, nullptr);
                }
                if (!is_large) {
                    FreeBlock* blk =
                        reinterpret_cast<FreeBlock*>(static_cast<char*>(ptr) - USER_OFFSET);
                    std::size_t block_size = ClassIndexToSize(blk->class_index);
                    debug_check::FillRearRedZone(static_cast<char*>(ptr) + new_size,
                                                 block_size - USER_OFFSET - new_size);
                } else {
                    LargeAllocHeader* h = reinterpret_cast<LargeAllocHeader*>(
                        static_cast<char*>(ptr) - sizeof(LargeAllocHeader));
                    std::size_t usable = h->alloc_size - sizeof(LargeAllocHeader);
                    debug_check::FillRearRedZone(static_cast<char*>(ptr) + new_size,
                                                 usable - new_size);
                }
            }
#endif
            return ptr;
        }

        // In-place large shrink: keep the front pages, release
        // the tail back to the OS instead of copy+remap. Pooled spans skip
        // mremap entirely: a shrink would unmap a sub-range of a pool chunk
        // (VMA split) and the pool cannot track that; keeping the span is
        // correct and retention stays bounded by the page-cache caps.
        if (is_large) {
            LargeAllocHeader* header = reinterpret_cast<LargeAllocHeader*>(
                static_cast<char*>(ptr) - sizeof(LargeAllocHeader));
            std::size_t needed = 0;
            if (FAST_UNLIKELY(!PageRoundUpChecked(new_size, sizeof(LargeAllocHeader), needed))) {
                // new_size + header + page slack does not fit in
                // size_t. The old block stays valid; realloc must fail.
                errno = ENOMEM;
                return nullptr;
            }
            [[maybe_unused]] std::size_t span_usable =
                header->alloc_size - sizeof(LargeAllocHeader);
#if FASTALLOC_DEBUG_ENABLED
            // Update debug registry for retained span.
            auto debug_keep = [&]() { DebugUpdateKeptLargeSpan(ptr, new_size, span_usable); };
#else
            auto debug_keep = []() {};
#endif
            if (needed >= header->alloc_size) {
                debug_keep();
                return ptr;
            } // rounding ate the gain
            char* base = reinterpret_cast<char*>(header);
#if defined(__linux__) && !defined(FASTALLOC_WINVA_EMULATION)
            if (OSMemory::IsPoolBacked(base)) {
                debug_keep();
                return ptr;
            } // pooled: keep span
            // Shrink in place: releases the tail pages, never moves the base.
            std::size_t released = header->alloc_size - needed;
#if FASTALLOC_THREAD_SANITIZER
            // ThreadSanitizer does not observe mremap (see the growth path
            // below), so the tail is not released with an mremap shrink.
            // Unmapping it releases the same pages through a call it does
            // observe.
            if (munmap(base + needed, released) != 0) {
                debug_keep();
                return ptr;
            } // keep the old span
#else
            void* shrunk = mremap(base, header->alloc_size, needed, 0);
            if (shrunk == MAP_FAILED) {
                debug_keep();
                return ptr;
            } // keep the old span
              // shrunk == base for non-MAYMOVE calls.
#endif
            header->alloc_size = needed;
            stats::CountOsFree(released);
            // Keep live-bytes in step with the span (fast_free will
            // count the SHRUNK span; the original malloc counted the
            // ORIGINAL span). Byte-only adjustment: n=0 leaves the block
            // counters untouched.
            stats::CountLargeFree(0, released);
#elif defined(_WIN32) || defined(FASTALLOC_WINVA_EMULATION)
            std::size_t released = header->alloc_size - needed;
            OSMemory::DecommitPages(base + needed, released);
            stats::CountOsFree(released);
            header->alloc_size = needed;
            // Mirror the Linux mremap-shrink accounting above.
            stats::CountLargeFree(0, released);
#else
            // No in-place shrink primitive on this platform: keep the span.
            (void)base;
            (void)needed;
            debug_keep();
            return ptr;
#endif
#if FASTALLOC_DEBUG_ENABLED
            {
                AllocRecord rec{};
                if (AllocRegistry::GetInstance().Erase(ptr, &rec)) {
                    rec.size = new_size; // logical size changed!
                    rec.usable = needed - sizeof(LargeAllocHeader);
                    AllocRegistry::GetInstance().Insert(rec, nullptr);
                }
                std::size_t usable = needed - sizeof(LargeAllocHeader);
                debug_check::FillRearRedZone(static_cast<char*>(ptr) + new_size, usable - new_size);
            }
#endif
            return ptr;
        }
        // Small shrink falls through to the generic copy path.
    } else if (is_large) {
        // ---- Large growth: try to grow in place first -------
        LargeAllocHeader* header =
            reinterpret_cast<LargeAllocHeader*>(static_cast<char*>(ptr) - sizeof(LargeAllocHeader));
        std::size_t needed = 0;
        if (FAST_UNLIKELY(!PageRoundUpChecked(new_size, sizeof(LargeAllocHeader), needed))) {
            // Impossible request size; fail with the original
            // allocation left valid (documented realloc failure contract).
            errno = ENOMEM;
            return nullptr;
        }
        if (needed > header->alloc_size) {
            // ThreadSanitizer watches mmap and munmap, but not mremap. A
            // moving mremap releases the old range and maps the new one
            // behind its back: the old range keeps the records of its user,
            // and when another thread's mapping later lands on those pages
            // the sanitizer reports them as a data race. Its builds therefore
            // first let the kernel extend the mapping in place, which moves no
            // pages. Where that is not possible the span is moved to a fresh
            // mapping and the old range is released with munmap (see
            // MoveSpanForThreadSanitizer), which the sanitizer does observe.
            // Only if the kernel cannot move the span is the block copied
            // below. Copying is the last choice in these builds: the
            // sanitizer writes two bytes of bookkeeping for every byte the
            // program writes, so a copied block costs about three times its
            // size in memory.
#if defined(__linux__) && !defined(FASTALLOC_WINVA_EMULATION)
            // Capture BEFORE mremap: on success 'header' may be unmapped
            // (MREMAP_MAYMOVE) or alias the new header. The capture lives
            // INSIDE the linux guard: hoisting it out leaves the variable
            // unused on Windows/WINVA builds, which -Werror turns into a
            // build break.
            const std::size_t old_span = header->alloc_size;
            // Pooled spans skip mremap growth: the kernel could grow the
            // mapping in place into bump space the pool will hand out again
            // later (overlap hazard), or move it (leaving a hole in the
            // chunk). The copy path is safe for both; spans > 2 MB are never
            // pooled and keep the zero-copy fast path.
            if (!OSMemory::IsPoolBacked(reinterpret_cast<char*>(header))) {
                // The old-size argument is the pre-captured 'old_span', NOT
                // a re-read of header->alloc_size: a successful MAYMOVE
                // unmaps the old range, so the old header is gone once the
                // call returns and must not be read again.
                // ThreadSanitizer builds pass no MREMAP_MAYMOVE (see above).
                constexpr int grow_flags = FASTALLOC_THREAD_SANITIZER ? 0 : MREMAP_MAYMOVE;
                void* grown = mremap(reinterpret_cast<char*>(header), old_span, needed, grow_flags);
#if FASTALLOC_TSAN_PAGE_MOVE
                // The mapping could not be extended: move the pages instead
                // of copying them.
                if (grown == MAP_FAILED) {
                    void* span_base = header;
                    if (MoveSpanForThreadSanitizer(span_base, old_span, needed)) {
                        grown = span_base;
                    } else if (span_base != header) {
                        // The span was moved but could not be extended. The
                        // generic path below copies the block from the
                        // address it has now.
#if FASTALLOC_DEBUG_ENABLED
                        AllocRecord rec{};
                        if (AllocRegistry::GetInstance().Erase(ptr, &rec)) {
                            rec.ptr = static_cast<char*>(span_base) + sizeof(LargeAllocHeader);
                            AllocRegistry::GetInstance().Insert(rec, nullptr);
                        }
#endif
                        header = static_cast<LargeAllocHeader*>(span_base);
                        ptr = static_cast<char*>(span_base) + sizeof(LargeAllocHeader);
                    }
                }
#endif
                if (grown != MAP_FAILED) {
                    // The span is at a new address: recorded before anything
                    // is read or written through it.
                    NoteHeapMapping(grown, needed);
                    LargeAllocHeader* new_header = static_cast<LargeAllocHeader*>(grown);
                    void* new_ptr = reinterpret_cast<char*>(new_header) + sizeof(LargeAllocHeader);
                    new_header->slab = reinterpret_cast<void*>(kLargeLiveMagic);
                    new_header->alloc_size = needed;
                    // Keep live-bytes in step with the span (fast_free
                    // counts the GROWN span; the original malloc counted the
                    // ORIGINAL span). 'old_span' is read from the pre-mremap
                    // header: after a MAYMOVE the old header is unmapped and
                    // must not be touched. Byte-only: n=0 leaves block
                    // counters untouched.
                    stats::CountLargeAlloc(0, needed - old_span);
#if FASTALLOC_DEBUG_ENABLED
                    {
                        // Move the registry record to the new address.
                        AllocRecord rec{};
                        if (AllocRegistry::GetInstance().Erase(ptr, &rec)) {
                            rec.ptr = new_ptr;
                            rec.size = new_size; // logical size changed!
                            rec.usable = needed - sizeof(LargeAllocHeader);
                            AllocRegistry::GetInstance().Insert(rec, nullptr);
                        }
                        std::size_t usable = needed - sizeof(LargeAllocHeader);
                        debug_check::FillRearRedZone(static_cast<char*>(new_ptr) + new_size,
                                                     usable - new_size);
                    }
#endif
                    return new_ptr;
                }
                // mremap failed: fall through to the copy path.
            }
#endif
        } else {
            // Same page count: the span already has room (old behaviour).
#if FASTALLOC_DEBUG_ENABLED
            {
                AllocRecord rec{};
                if (AllocRegistry::GetInstance().Erase(ptr, &rec)) {
                    rec.size = new_size;
                    AllocRegistry::GetInstance().Insert(rec, nullptr);
                }
                LargeAllocHeader* h = reinterpret_cast<LargeAllocHeader*>(static_cast<char*>(ptr) -
                                                                          sizeof(LargeAllocHeader));
                std::size_t usable = h->alloc_size - sizeof(LargeAllocHeader);
                debug_check::FillRearRedZone(static_cast<char*>(ptr) + new_size, usable - new_size);
            }
#endif
            return ptr;
        }
    }

    // ---- Generic path: allocate, copy, free --------------------------------
#if !FASTALLOC_DEBUG_ENABLED
    // Fast sub-path (release builds) for small->small resizes (the
    // vector/string-like pattern): the old block was validated above, so
    // the new block is taken from its class's TLS bin and the old one
    // returned to its bin directly, skipping the second full entry
    // validation a fast_malloc + fast_free pair would run. Debug builds
    // keep the generic path: its full canary/red-zone/registry validation
    // of the old block is worth more there than the saved nanoseconds.
    if (FAST_LIKELY(!is_large) && FAST_LIKELY(new_size <= MaxSmallRequest())) {
        // Amortized-growth slack: a GROWTH copy allocates for 2x the new
        // request (capped at the small-block maximum), so the next growth
        // of a geometrically growing buffer (1.5x-2x per step, the pattern
        // of std::vector/std::string and of repeated realloc up-sizing)
        // finds room in place instead of copying again. The slack costs at
        // most one extra size class of internal fragmentation on blocks
        // that GREW through realloc, is bounded by the 8 KB small-block
        // ceiling, and never applies to plain fast_malloc. Shrinks and
        // same-class resizes take no slack.
        std::size_t slack_size = new_size;
        if (FAST_LIKELY(new_size > old_size)) {
            if (new_size <= (MaxSmallRequest() >> 1))
                slack_size = new_size << 1;
            else
                slack_size = MaxSmallRequest(); // 2x would overflow the slab path
        }
        const std::size_t new_class = RequestToClass(slack_size);
        TLSCache& tls = TLSCache::GetFast();
        FreeBlock* new_block = static_cast<FreeBlock*>(tls.AllocateBlock(new_class));
        if (FAST_LIKELY(new_block != nullptr)) {
            void* new_ptr = reinterpret_cast<char*>(new_block) + USER_OFFSET;
            if (FAST_UNLIKELY(!IsPlausibleUserPtr(new_ptr))) {
                ReportWildReturnValue(new_ptr);
                return ReportAllocationFailure();
            }
            // Copy the smaller of the two sizes: the old usable size for a
            // growth (the requested size is not stored; the bytes run to
            // the class limit), the new size for a shrink (the new block is
            // the smaller one).
            std::memcpy(new_ptr, ptr, (old_size < new_size) ? old_size : new_size);
            const std::size_t old_class = block->class_index;
            if (tls.DeallocateBlock(old_class, block)) {
                tls.CountSmallFree(UsableSize(old_class));
            }
            tls.CountSmallAlloc(UsableSize(new_class));
            return new_ptr;
        }
        // The bin refill failed (allocation failure): report ENOMEM; the
        // old block stays live and untouched.
        return ReportAllocationFailure();
    }
#endif // !FASTALLOC_DEBUG_ENABLED

    void* new_ptr = fast_malloc(new_size);
    // The old block stays live and unchanged; ENOMEM is what a failed
    // resize reports.
    if (FAST_UNLIKELY(!new_ptr))
        return ReportAllocationFailure();
#if FASTALLOC_DEBUG_ENABLED
    // Copy only the user's active bytes.
    std::size_t copy_bytes = old_size;
    AllocRecord rec{};
    if (AllocRegistry::GetInstance().Erase(ptr, &rec)) {
        copy_bytes = rec.size;
        // Re-insert: fast_free below expects the record to be live.
        AllocRegistry::GetInstance().Insert(rec, nullptr);
    }
    std::memcpy(new_ptr, ptr, (copy_bytes < new_size) ? copy_bytes : new_size);
#else
    std::memcpy(new_ptr, ptr, (old_size < new_size) ? old_size : new_size);
#endif
    fast_free(ptr);
    return new_ptr;
}

// ===========================================================================
// Aligned allocation
// ===========================================================================
void* fast_aligned_alloc(std::size_t alignment, std::size_t size) {
    if (size == 0)
        size = 1; // zero-size policy: unique pointer

    // Validate: power of two, sane range. An alignment the allocator does
    // not support reports EINVAL, like the C11 aligned allocation functions.
    if (alignment == 0 || (alignment & (alignment - 1)) != 0) {
        errno = EINVAL;
        return nullptr;
    }
    if (alignment < ALIGNMENT)
        alignment = ALIGNMENT; // natural minimum
    if (alignment > MAX_ALIGNMENT) {
        errno = EINVAL;
        return nullptr;
    }

    if (alignment <= ALIGNMENT) {
        return fast_malloc(size); // already 16-byte aligned
    }

    // Over-allocate so the stash (32 bytes) plus alignment slack fits inside
    // the raw block's user region.
    std::size_t raw_size = size + alignment + 32;
    if (FAST_UNLIKELY(raw_size < size))
        return ReportAllocationFailure();

    void* raw = fast_malloc(raw_size);
    if (FAST_UNLIKELY(!raw))
        return ReportAllocationFailure();

    char* aligned = reinterpret_cast<char*>(
        (reinterpret_cast<std::uintptr_t>(raw) + 32 + alignment - 1) & ~(alignment - 1));

    // Stash: [alignment][raw][ALIGN_MAGIC][size]
    *reinterpret_cast<std::size_t*>(aligned - 32) = alignment;
    *reinterpret_cast<void**>(aligned - 24) = raw;
    *reinterpret_cast<std::uintptr_t*>(aligned - 16) = ALIGN_MAGIC;
    *reinterpret_cast<std::size_t*>(aligned - 8) = size;

#if FASTALLOC_DEBUG_ENABLED
    {
        // Track the ALIGNED pointer (replacing the raw record fast_malloc made).
        AllocRecord rec{};
        if (AllocRegistry::GetInstance().Erase(raw, &rec)) {
            rec.ptr = aligned;
            rec.size = size;
            // 'usable' stays the raw block's: the aligned free and realloc
            // paths locate the rear red zone from the raw base.
            AllocRegistry::GetInstance().Insert(rec, nullptr);
        }
    }
#endif
    return aligned;
}

// ===========================================================================
// Diagnostics entry points
// ===========================================================================
FastAllocStats fast_alloc_stats() {
    TLSCache::GetFast().FlushStats(); // make the calling thread's counts visible
    FastAllocStats out{};
    stats::Snapshot(out);
    return out;
}

void fast_alloc_dump_leaks() {
    FastDumpLeaksImpl();
}

void fast_alloc_purge() {
    GlobalHeap::GetInstance().PurgePageCache();
}

void fast_alloc_purge_thread_cache() {
    TLSCache::GetFast().FlushToGlobalHeap();
}

void fast_alloc_audit_pointers(const void* lo, const void* hi) {
    if (!lo || !hi || lo >= hi)
        return;
    std::fprintf(stderr,
                 "[fastalloc-audit] scanning allocator head arrays for pointers "
                 "into [%p, %p)\n",
                 const_cast<void*>(lo), const_cast<void*>(hi));
    std::fflush(stderr);
    // Forensic reads only (fixed head arrays, no foreign dereferences):
    // safe while the allocator is in any state. See fast_alloc.h.
    std::size_t hits = AuditCurrentThreadCache(lo, hi);
    hits += GlobalHeap::GetInstance().AuditPointers(lo, hi);
    if (hits == 0) {
        std::fprintf(stderr, "[fastalloc-audit] no allocator head pointer targets the "
                             "region (writer held its pointer only transiently, e.g. "
                             "register/stack, or the corrupted link is mid-list)\n");
    } else {
        std::fprintf(stderr,
                     "[fastalloc-audit] %zu pointer(s) target the region - "
                     "the listed structure(s) are the corruption carriers\n",
                     hits);
    }
    std::fflush(stderr);
}

void fast_alloc_log_set_level(int level) {
    if (level < 0)
        level = 0;
    if (level > 5)
        level = 5;
    LogSetLevel(static_cast<LogLevel>(level));
}

} // namespace FastAlloc

// ===========================================================================
// Optional global operator overrides
// ===========================================================================
// The family is replaced as a COMPLETE SET. Partial replacement is a silent
// cross-allocator corruption bug: with only the plain forms, `new (std::
// nothrow) T` allocates from libc while the plain `delete p` on the same
// pointer routes the foreign pointer into fast_free, and C++17
// over-aligned types select the align_val_t family.
#ifdef FAST_ALLOC_OVERRIDE_NEW
namespace {

// Standard-conformant OOM protocol for the throwing forms ([basic.stc.
// dynamic]): attempt, then loop { run the installed new_handler, retry }
// until success or no handler remains. A handler that throws propagates out
// of operator new as required. The nothrow forms make a single attempt and
// return nullptr instead (documented choice: running a throwing handler
// from a noexcept deallocation context is the caller's job, not ours).
void* NewRetryMalloc(std::size_t size) {
    if (void* p = FastAlloc::fast_malloc(size))
        return p;
    for (;;) {
        std::new_handler h = std::get_new_handler();
        if (!h)
            return nullptr;
        h();
        if (void* p = FastAlloc::fast_malloc(size))
            return p;
    }
}

void* NewRetryAlignedMalloc(std::size_t alignment, std::size_t size) {
    // An alignment the allocator does not provide is not a shortage of
    // memory: no handler can make it available, so it is refused at once.
    if (alignment == 0 || (alignment & (alignment - 1)) != 0 ||
        alignment > FastAlloc::MAX_ALIGNMENT) {
        return nullptr;
    }
    if (void* p = FastAlloc::fast_aligned_alloc(alignment, size))
        return p;
    for (;;) {
        std::new_handler h = std::get_new_handler();
        if (!h)
            return nullptr;
        h();
        if (void* p = FastAlloc::fast_aligned_alloc(alignment, size))
            return p;
    }
}

} // namespace

void* operator new(std::size_t size) {
    if (void* p = NewRetryMalloc(size))
        return p;
    throw std::bad_alloc();
}
void* operator new[](std::size_t size) {
    if (void* p = NewRetryMalloc(size))
        return p;
    throw std::bad_alloc();
}
void* operator new(std::size_t size, const std::nothrow_t&) noexcept {
    return FastAlloc::fast_malloc(size);
}
void* operator new[](std::size_t size, const std::nothrow_t&) noexcept {
    return FastAlloc::fast_malloc(size);
}
void operator delete(void* ptr) noexcept {
    FastAlloc::fast_free(ptr);
}
void operator delete[](void* ptr) noexcept {
    FastAlloc::fast_free(ptr);
}
void operator delete(void* ptr, std::size_t size) noexcept {
    // Forward the size hint to sized deallocation.
    FastAlloc::fast_free_sized(ptr, size);
}
void operator delete[](void* ptr, std::size_t size) noexcept {
    FastAlloc::fast_free_sized(ptr, size);
}
void operator delete(void* ptr, const std::nothrow_t&) noexcept {
    FastAlloc::fast_free(ptr);
}
void operator delete[](void* ptr, const std::nothrow_t&) noexcept {
    FastAlloc::fast_free(ptr);
}
#if defined(__cpp_aligned_new)
void* operator new(std::size_t size, std::align_val_t alignment) {
    if (void* p = NewRetryAlignedMalloc(static_cast<std::size_t>(alignment), size)) {
        return p;
    }
    throw std::bad_alloc();
}
void* operator new[](std::size_t size, std::align_val_t alignment) {
    if (void* p = NewRetryAlignedMalloc(static_cast<std::size_t>(alignment), size)) {
        return p;
    }
    throw std::bad_alloc();
}
void* operator new(std::size_t size, std::align_val_t alignment, const std::nothrow_t&) noexcept {
    return FastAlloc::fast_aligned_alloc(static_cast<std::size_t>(alignment), size);
}
void* operator new[](std::size_t size, std::align_val_t alignment, const std::nothrow_t&) noexcept {
    return FastAlloc::fast_aligned_alloc(static_cast<std::size_t>(alignment), size);
}
// Aligned deallocation: fast_free discriminates aligned blocks via the
// ALIGN_MAGIC stash, so no alignment dispatch is needed on this side; the
// sized forms forward the hint exactly like the plain sized deletes.
void operator delete(void* ptr, std::align_val_t) noexcept {
    FastAlloc::fast_free(ptr);
}
void operator delete[](void* ptr, std::align_val_t) noexcept {
    FastAlloc::fast_free(ptr);
}
void operator delete(void* ptr, std::size_t size, std::align_val_t) noexcept {
    FastAlloc::fast_free_sized(ptr, size);
}
void operator delete[](void* ptr, std::size_t size, std::align_val_t) noexcept {
    FastAlloc::fast_free_sized(ptr, size);
}
// The forms the compiler calls to release the memory when the constructor of
// a nothrow aligned new throws.
void operator delete(void* ptr, std::align_val_t, const std::nothrow_t&) noexcept {
    FastAlloc::fast_free(ptr);
}
void operator delete[](void* ptr, std::align_val_t, const std::nothrow_t&) noexcept {
    FastAlloc::fast_free(ptr);
}
#endif
#endif
