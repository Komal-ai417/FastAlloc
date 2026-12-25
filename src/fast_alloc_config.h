#pragma once
#include <atomic>
#include <cstdint>
#include <cstddef>
#include <cstdlib>
#include <cstdio>
#include <cstring>
#include <array>

// ============================================================================
// Platform detection & Windows version lockdown
// ============================================================================
// FlsAlloc/FlsGetValue/FlsSetValue/FlsFree require Windows Vista (0x0600)+.
// Ensures _WIN32_WINNT is set before windows.h is included.
#if defined(_WIN32)
#if !defined(_WIN32_WINNT)
#define _WIN32_WINNT 0x0600
#endif
#if !defined(NOMINMAX)
#define NOMINMAX
#endif
#endif

#if defined(_MSC_VER)
#include <intrin.h>
#endif

#if defined(__GNUC__) || defined(__clang__)
#define FAST_LIKELY(x) __builtin_expect(!!(x), 1)
#define FAST_UNLIKELY(x) __builtin_expect(!!(x), 0)
#else
#define FAST_LIKELY(x) (x)
#define FAST_UNLIKELY(x) (x)
#endif

// ---------------------------------------------------------------------------
// Cross-compiler builtins (MSVC has no __builtin_*; these shims keep every
// translation unit portable across GCC/Clang/MSVC. All are release-path.)
// ---------------------------------------------------------------------------
#if defined(_MSC_VER)
#define FAST_RETURN_ADDRESS() _ReturnAddress()
#else
#define FAST_RETURN_ADDRESS() __builtin_return_address(0)
#endif

// Count trailing zeros of a NONZERO 64-bit word.
inline unsigned fast_ctzll(unsigned long long v) {
#if defined(_MSC_VER) && defined(_WIN64)
    unsigned long i = 0;
    _BitScanForward64(&i, v);
    return static_cast<unsigned>(i);
#elif defined(_MSC_VER)
    unsigned long i = 0;
    unsigned long lo = static_cast<unsigned long>(v);
    if (lo) {
        _BitScanForward(&i, lo);
        return static_cast<unsigned>(i);
    }
    _BitScanForward(&i, static_cast<unsigned long>(v >> 32));
    return static_cast<unsigned>(i) + 32u;
#else
    return static_cast<unsigned>(__builtin_ctzll(v));
#endif
}

// Read-only getenv without MSVC C4996 deprecation noise (C4996 is a hard
// error under /W4 /WX). MSVC's _dupenv_s alternative hands back a malloc'd
// copy the caller must free - pointless for a read of a tunable.
inline const char* fast_getenv(const char* name) {
#if defined(_MSC_VER)
#pragma warning(push)
#pragma warning(disable : 4996)
#endif
    return std::getenv(name);
#if defined(_MSC_VER)
#pragma warning(pop)
#endif
}

// ============================================================================
// Debug instrumentation framework
// ============================================================================
// FASTALLOC_DEBUG enables (all zero-cost when not defined):
//   - Front canary (4 bytes inside FreeBlock padding) -> detects underflow
//   - Rear red-zone (rest of block after user size)    -> detects overflow
//   - Free poisoning (0xDD) + fresh pattern (0xCD)     -> detects UAF writes
//   - Slab magic cookie                               -> detects invalid free
//   - Large-header size checked against the registry   -> detects invalid free
//   - Pointer registry (exact double-free / invalid-free / leak detection)
//   - Runtime asserts on invariants
// FASTALLOC_LOGGING enables the event logging subsystem (independent of
// FASTALLOC_DEBUG so release builds can log if desired).
#if defined(FASTALLOC_DEBUG)
#define FASTALLOC_DEBUG_ENABLED 1
#else
#define FASTALLOC_DEBUG_ENABLED 0
#endif

#if defined(FASTALLOC_LOGGING) || FASTALLOC_DEBUG_ENABLED
#define FASTALLOC_LOGGING_ENABLED 1
#else
#define FASTALLOC_LOGGING_ENABLED 0
#endif

// ThreadSanitizer detection. GCC defines __SANITIZE_THREAD__ when
// -fsanitize=thread is active; clang needs __has_feature(thread_sanitizer).
// MSVC has no ThreadSanitizer, so the macro stays 0 there.
#if defined(__SANITIZE_THREAD__)
#define FASTALLOC_THREAD_SANITIZER 1
#elif defined(__clang__) && defined(__has_feature)
#if __has_feature(thread_sanitizer)
#define FASTALLOC_THREAD_SANITIZER 1
#endif
#endif
#if !defined(FASTALLOC_THREAD_SANITIZER)
#define FASTALLOC_THREAD_SANITIZER 0
#endif

// ============================================================================
// Architecture experiments (see src/experiments.h and docs/adr/).
//
// Each macro is defined by its CMake option (-DFASTALLOC_EXPERIMENT_R01=ON ...)
// and 0 otherwise. Everything the experiments add to the library is inside
// #if blocks on these macros, so a default build is the reviewed design
// byte for byte.
// ============================================================================
#if defined(FASTALLOC_EXPERIMENT_R01)
#define FASTALLOC_EXPERIMENT_R01_ENABLED 1
#else
#define FASTALLOC_EXPERIMENT_R01_ENABLED 0
#endif
#if defined(FASTALLOC_EXPERIMENT_R02)
#define FASTALLOC_EXPERIMENT_R02_ENABLED 1
#else
#define FASTALLOC_EXPERIMENT_R02_ENABLED 0
#endif
#if defined(FASTALLOC_EXPERIMENT_R05)
#define FASTALLOC_EXPERIMENT_R05_ENABLED 1
#else
#define FASTALLOC_EXPERIMENT_R05_ENABLED 0
#endif
#if defined(FASTALLOC_EXPERIMENT_R10)
#define FASTALLOC_EXPERIMENT_R10_ENABLED 1
#else
#define FASTALLOC_EXPERIMENT_R10_ENABLED 0
#endif
#if defined(FASTALLOC_QUARANTINE)
#define FASTALLOC_QUARANTINE_ENABLED 1
#else
#define FASTALLOC_QUARANTINE_ENABLED 0
#endif
// The quarantine is a Release(stamp)-build feature: the debug registry
// already detects double frees exactly, so it is compiled out there.
#if FASTALLOC_QUARANTINE_ENABLED && !FASTALLOC_DEBUG_ENABLED
#define FASTALLOC_QUARANTINE_ACTIVE 1
#else
#define FASTALLOC_QUARANTINE_ACTIVE 0
#endif
#if defined(FASTALLOC_EXPERIMENT_R01B)
#define FASTALLOC_EXPERIMENT_R01B_ENABLED 1
#else
#define FASTALLOC_EXPERIMENT_R01B_ENABLED 0
#endif
#if defined(FASTALLOC_EXPERIMENT_R03)
#define FASTALLOC_EXPERIMENT_R03_ENABLED 1
#else
#define FASTALLOC_EXPERIMENT_R03_ENABLED 0
#endif
#if defined(FASTALLOC_EXPERIMENT_R02B)
#define FASTALLOC_EXPERIMENT_R02B_ENABLED 1
#else
#define FASTALLOC_EXPERIMENT_R02B_ENABLED 0
#endif

namespace FastAlloc {

// Configuration constants for the allocator
constexpr std::size_t PAGE_SIZE =
    4096; // Minimum/typical OS page size (fallback).
          // Runtime page size is queried from OSMemory::GetPageSize().
constexpr std::size_t MAX_SLAB_SIZE = 8192; // Allocations above this size bypass TLS/Slabs
constexpr std::size_t ALIGNMENT = 16;       // 16-byte alignment
constexpr std::size_t USER_OFFSET = 16;     // Block header in front of the user data
constexpr std::size_t MAX_ALIGNMENT = 4096; // Largest alignment fast_aligned_alloc provides

// Effective maximum request size served by the slab path
constexpr std::size_t MAX_SMALL_REQUEST = MAX_SLAB_SIZE - USER_OFFSET; // 8176

// Lowest address at which the operating system maps memory for a process.
constexpr std::uintptr_t kLowestMappedAddress = 0x10000;

// Highest address at which a program's own objects are found on the supported
// platforms: each gives a process at most the low 128 TB of the address
// space. Beyond it there is only garbage. Debug builds draw on it to tell a
// foreign object from garbage (fast_alloc.cpp).
constexpr std::uintptr_t kHighestUserObjectAddress = 1ull << 47;

// Address range of the memory this allocator holds. [floor, ceiling) covers
// every mapping the allocator has ever obtained from the operating system,
// and nothing it hands out lies outside it. The range starts out empty and
// only grows: OSMemory::AllocatePages and the moving mremap of a large
// realloc extend it (NoteHeapMapping) before the new memory is used.
//
// The range follows what the operating system returned, not what the CPU
// could address. Where the OS keeps its mappings below 2^47 they stay below
// it on a host with 5-level paging as well, so the allocator needs no
// knowledge of the host's address-space layout. Reading the range is two
// relaxed loads, which suffices: a thread that holds a pointer into new
// memory acquired it after the range was extended.
struct HeapAddressRange {
    std::atomic<std::uintptr_t> floor{~std::uintptr_t(0)};
    std::atomic<std::uintptr_t> ceiling{0};
};
inline HeapAddressRange g_heap_address_range;

// Records that [base, base + size) came from the operating system. Has to
// run before any pointer into the range is handed out or validated.
inline void NoteHeapMapping(const void* base, std::size_t size) {
    const std::uintptr_t begin = reinterpret_cast<std::uintptr_t>(base);
    const std::uintptr_t end = begin + size;
    std::uintptr_t seen = g_heap_address_range.floor.load(std::memory_order_relaxed);
    while (begin < seen && !g_heap_address_range.floor.compare_exchange_weak(
                               seen, begin, std::memory_order_relaxed)) {
    }
    seen = g_heap_address_range.ceiling.load(std::memory_order_relaxed);
    while (end > seen && !g_heap_address_range.ceiling.compare_exchange_weak(
                             seen, end, std::memory_order_relaxed)) {
    }
}

inline std::uintptr_t HeapAddressFloor() {
    return g_heap_address_range.floor.load(std::memory_order_relaxed);
}

inline std::uintptr_t HeapAddressCeiling() {
    return g_heap_address_range.ceiling.load(std::memory_order_relaxed);
}

// Validates whether an address lies in the memory this allocator holds:
//   - inside the address range recorded above, which excludes the null page
//     and small integers along with every other object of the program
//   - 16-byte aligned (all FastAlloc blocks, slabs and spans maintain
//     16-byte alignment)
// Used for the addresses the allocator's own bookkeeping names (slabs,
// blocks, free spans) and for user pointers on their way out. An address
// that fails is not the allocator's, and nothing is read through it.
inline bool IsPlausibleHeapPtr(const void* p) {
    const std::uintptr_t v = reinterpret_cast<std::uintptr_t>(p);
    return v >= HeapAddressFloor() && v < HeapAddressCeiling() && (v & (std::uintptr_t)0xF) == 0;
}

// Validates whether a pointer can be a FastAlloc user pointer: it passes
// IsPlausibleHeapPtr, and so does the address USER_OFFSET bytes in front of
// it, where its block header lies. A mapping always begins with a header,
// never with user data, so the first bytes of the allocator's lowest mapping
// do not pass. Free and realloc decide by this before they read a header.
inline bool IsPlausibleUserPtr(const void* p) {
    const std::uintptr_t v = reinterpret_cast<std::uintptr_t>(p);
    return v >= HeapAddressFloor() + USER_OFFSET && v < HeapAddressCeiling() &&
           (v & (std::uintptr_t)0xF) == 0;
}

// Number of size classes: 16, 32, ..., 8192 = 512 classes
constexpr std::size_t NUM_SIZE_CLASSES = MAX_SLAB_SIZE / ALIGNMENT;

// Map requested size to size class index (0-based)
inline std::size_t SizeToClassIndex(std::size_t size) {
    if (size == 0)
        return 0;
    return (size - 1) >> 4;
}

// Map class index back to actual block size
inline std::size_t ClassIndexToSize(std::size_t index) {
    return (index + 1) * ALIGNMENT;
}

// ---------------------------------------------------------------------------
// Debug sizing helpers.
//
// In DEBUG builds every block reserves RED_ZONE_RESERVE tail bytes so the
// rear red zone is NEVER empty - a request that exactly fills its class
// would otherwise have zero overflow-detection slack (a request of 16 in a
// 32-byte block leaves usable == requested).
// ---------------------------------------------------------------------------
#if FASTALLOC_DEBUG_ENABLED
constexpr std::size_t RED_ZONE_RESERVE = 8;
inline std::size_t RequestToClass(std::size_t size) {
    return SizeToClassIndex(size + USER_OFFSET + RED_ZONE_RESERVE);
}
inline std::size_t UsableSize(std::size_t class_index) {
    return ClassIndexToSize(class_index) - USER_OFFSET - RED_ZONE_RESERVE;
}
inline std::size_t MaxSmallRequest() {
    return MAX_SLAB_SIZE - USER_OFFSET - RED_ZONE_RESERVE;
}
#else
inline std::size_t RequestToClass(std::size_t size) {
    return SizeToClassIndex(size + USER_OFFSET);
}
inline std::size_t UsableSize(std::size_t class_index) {
    return ClassIndexToSize(class_index) - USER_OFFSET;
}
inline std::size_t MaxSmallRequest() {
    return MAX_SLAB_SIZE - USER_OFFSET;
}
#endif

constexpr std::array<uint32_t, NUM_SIZE_CLASSES> ComputeCacheLimits() {
    std::array<uint32_t, NUM_SIZE_CLASSES> limits{};
    for (std::size_t i = 0; i < NUM_SIZE_CLASSES; ++i) {
        std::size_t size = (i + 1) * ALIGNMENT;
        if (size <= 64)
            limits[i] = 16384;
        else if (size <= 256)
            limits[i] = 8192;
        else if (size <= 1024)
            limits[i] = 4096;
        else if (size <= 4096)
            limits[i] = 1024;
        else if (size <= 8192)
            limits[i] = 512;
        else
            limits[i] = 128;
    }
    return limits;
}
constexpr std::array<uint32_t, NUM_SIZE_CLASSES> CACHE_LIMITS = ComputeCacheLimits();

// Marker carried by LargeAllocHeader::slab while a large block is live. It is
// neither null nor 16-aligned, while every other value that slot can hold
// (a cached span's link to the next entry, or null at the end of a list) is
// one of the two. That is what lets free and realloc tell a live large block
// from a span that has already been returned.
constexpr std::uintptr_t kLargeLiveMagic = 0xFA578AFA578A0002ull;

struct alignas(16) LargeAllocHeader {
    // 'slab' holds kLargeLiveMagic for as long as the block is owned by the
    // user. Once the span is returned the slot is reused for the link of the
    // list the span is parked on (LargeFreeEntry::next / PageNode::next).
    void* slab;
    std::size_t alloc_size;
};

static constexpr std::size_t NUM_LARGE_CLASSES = 64;
static constexpr std::size_t LARGE_CLASS_BASE = 12; // 4096 bytes (page size)

inline std::size_t LargeSizeToClass(std::size_t size) {
    if (size <= (1ULL << LARGE_CLASS_BASE))
        return 0;
    unsigned long clz = 0;
#if defined(_MSC_VER)
#if defined(_WIN64)
    _BitScanReverse64(&clz, size - 1);
#else
    _BitScanReverse(&clz, (unsigned long)(size - 1));
#endif
#else
    clz = 63 - __builtin_clzll((unsigned long long)(size - 1));
#endif
    std::size_t cls = clz - LARGE_CLASS_BASE + 1;
    return cls < NUM_LARGE_CLASSES ? cls : NUM_LARGE_CLASSES - 1;
}

// ============================================================================
// Debug patterns & magic values
// ============================================================================
namespace debug {
constexpr uint32_t FRONT_CANARY = 0xC8C8C8C8u; // written at alloc, checked at free (underflow)
constexpr uint64_t SLAB_MAGIC = 0x5A8B0D5A8B0D0001ull; // validates slab provenance
constexpr uint64_t LARGE_MAGIC = kLargeLiveMagic;      // validates large header
constexpr unsigned char RED_ZONE = 0xBB;               // rear red-zone fill (overflow)
constexpr unsigned char POISON_FREE = 0xDD;            // freed-block fill (UAF write detection)
constexpr unsigned char FRESH = 0xCD;                  // never-touched block fill
} // namespace debug

} // namespace FastAlloc
