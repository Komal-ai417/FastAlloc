#pragma once
// ============================================================================
// Test-only hooks into FastAlloc internals.
// Definitions live in the library (global_heap.cpp); they are compiled into
// every build and cost nothing unless a test calls them.
// ============================================================================
#include <cstddef>
#include <cstdint>

#include "fast_alloc.h"

// ----------------------------------------------------------------------------
// Compile-time ThreadSanitizer detection (no-op = 0 everywhere else).
// GCC defines __SANITIZE_THREAD__ when -fsanitize=thread is active; clang
// needs __has_feature(thread_sanitizer). MSVC has no TSan (its ASan job
// covers the Windows side), so the macro is 0 there.
//
// The audit suite uses this to keep its synchronization scaffolding friendly
// to TSan's 10-40x instrumentation overhead — NOT to shrink the tests: the
// race-detection value of a 128-thread sweep is highest exactly when TSan
// is watching, so the workload itself stays full-size.
// ----------------------------------------------------------------------------
#if defined(__SANITIZE_THREAD__)
#define FASTALLOC_TEST_TSAN 1
#elif defined(__clang__) && defined(__has_feature)
#if __has_feature(thread_sanitizer)
#define FASTALLOC_TEST_TSAN 1
#endif
#endif
#if !defined(FASTALLOC_TEST_TSAN)
#define FASTALLOC_TEST_TSAN 0
#endif

namespace FastAlloc {
// OOM injection: the next 'n' OS page allocations fail (simulates mmap /
// VirtualAlloc exhaustion on the slow path only - the fast path is unaffected).
void FastAllocTestSetOOMCountdown(int n);
int FastAllocTestGetOOMCountdown();

// Global page-span cache introspection & control.
std::size_t FastAllocTestPageCacheBytes(); // bytes currently cached
std::size_t FastAllocTestPageBinCounts(std::uint64_t* counts, std::size_t max); // spans per bin
std::size_t FastAllocTestTlsBinCounts(std::uint32_t* counts,
                                      std::size_t max); // this thread's blocks per class
std::size_t FastAllocTestPurgePageCache();              // drop everything, return bytes freed

// Pages kept readable in front of spans already returned to the OS.
std::size_t FastAllocTestKeptPages();     // kept right now
std::size_t FastAllocTestKeptPageLimit(); // never more than this many

// Thread-exit recycling pool (R04; every build).
std::size_t FastAllocTestCachePoolCount();       // retired caches parked right now
std::uintptr_t FastAllocTestCacheAddress();      // the calling thread's cache object
void FastAllocTestCountCachePoolEvents(bool on); // arm the two counters below
std::uint64_t FastAllocTestCachePoolPushes();    // caches parked while armed
std::uint64_t FastAllocTestCachePoolFrees();     // caches returned to the OS while armed

// ---------------------------------------------------------------------------
// Architecture experiments (src/experiments.h, docs/adr/). Each block exists
// only in a build that enables its experiment.
// ---------------------------------------------------------------------------
#if FASTALLOC_EXPERIMENT_R01_ENABLED
std::size_t FastAllocTestPendingBytes(std::size_t arena_index, std::size_t class_index);
std::uint64_t FastAllocTestPendingBytesHighWater();
void FastAllocTestSetR01Batch(std::uint32_t blocks);
void FastAllocTestSetR01PendingBytes(std::uint64_t bytes);
#endif
#if FASTALLOC_EXPERIMENT_R02_ENABLED
std::size_t FastAllocTestTransferCount(std::size_t arena_index, std::size_t class_index);
void FastAllocTestDrainTransferCaches(); // parked blocks back to their slabs (page cache untouched)
std::uint32_t FastAllocTestRefillTarget(std::size_t class_index);
#endif
#if FASTALLOC_EXPERIMENT_R05_ENABLED
void FastAllocTestSetDecayClockNs(std::uint64_t ns); // manual clock reading
void FastAllocTestClearDecayClock();                 // back to the steady clock
std::uint64_t FastAllocTestDecayClockNs();
void FastAllocTestSetDecayIntervalMs(std::uint64_t ms); // 0: decay disabled
std::size_t FastAllocTestDecaySweep();                  // one sweep, bytes released
std::uint64_t FastAllocTestDecaySweeps();
#endif
#if FASTALLOC_EXPERIMENT_R05_ENABLED || FASTALLOC_EXPERIMENT_R10_ENABLED
std::size_t FastAllocTestCachedSpanCount(); // spans parked in every bin
#endif
#if FASTALLOC_EXPERIMENT_R10_ENABLED
void FastAllocTestSetDecommitDryRun(bool on); // walk and count, no OS call
void FastAllocTestSetDecommitMerge(bool on);  // FASTALLOC_R10_MERGE at runtime
void FastAllocTestResetDecommitCounters();
std::uint64_t FastAllocTestDecommitCalls(); // release calls for cached spans
std::uint64_t FastAllocTestDecommitSpans(); // spans they covered
std::uint64_t FastAllocTestDryRunCalls();   // calls the dry run counted
std::uint64_t FastAllocTestOsFreeCalls();   // OSMemory::FreePages calls
#endif
#if FASTALLOC_QUARANTINE_ACTIVE
std::size_t FastAllocTestQuarantineSlots();                // this thread's waiting entries
std::size_t FastAllocTestQuarantineBytes();                // their bytes
void FastAllocTestSetQuarantineSlots(std::uint64_t slots); // 0: no quarantine
void FastAllocTestSetQuarantineBytes(std::uint64_t bytes);
std::uint64_t FastAllocTestQuarantineUafReports(); // writes found at eviction
#endif
#if FASTALLOC_EXPERIMENT_R01B_ENABLED
// R01B grouping instrumentation: blocks that left via a group, groups
// applied, and blocks that took the classic walk (full run table).
std::uint64_t FastAllocTestR01BGroupedBlocks();
std::uint64_t FastAllocTestR01BGroups();
std::uint64_t FastAllocTestR01BFallbackBlocks();
void FastAllocTestSetR01BBuckets(std::uint32_t buckets);
#endif
#if FASTALLOC_EXPERIMENT_R03_ENABLED
// R03: runtime shard count (FASTALLOC_R03_SHARDS, default 4) and the spans
// parked per shard of one page-size bin (walks that bin's shards).
std::size_t FastAllocTestPageBinShards();
std::size_t FastAllocTestShardSpanCount(std::size_t pages, std::size_t shard);
void FastAllocTestSetR03Shards(std::uint32_t shards);
#endif
#if FASTALLOC_EXPERIMENT_R02B_ENABLED
// R02B: the arena of the calling thread's cache (cpu % NUM_ARENAS on the
// platforms that name the CPU; round-robin otherwise).
std::uint32_t FastAllocTestThreadArena();
// Whether this platform compiled the per-CPU selection (Linux/glibc) or
// fell back to the portable round-robin.
bool FastAllocTestR02BUsesCpu();
#endif

// ----------------------------------------------------------------------------
// FASTALLOC_QUARANTINE builds: a freed small block waits in this thread's
// quarantine ring before it rejoins a free list, so "the very next allocation
// returns the freed block" is not a property of that build. Tests that pin
// recycling ROUTING call this first: it pushes enough unrelated frees
// (300-byte requests, a class none of those tests examines) through the ring
// that the block under test has left it and sits at the head of its own bin.
// ----------------------------------------------------------------------------
inline void DrainQuarantineForTest() {
#if FASTALLOC_QUARANTINE_ACTIVE
    for (int i = 0; i < 300; ++i) {
        void* q = fast_malloc(300);
        if (q)
            fast_free(q);
    }
#endif
}
} // namespace FastAlloc

using namespace FastAlloc;

// ----------------------------------------------------------------------------
// OomCountdownGuard: restores the OOM injection hook to "off" on every exit
// path of the test that armed it. Without it, a failing ASSERT between arming
// and the manual reset leaves the countdown armed and every later test in the
// same process fails its page allocations for reasons that have nothing to do
// with its own code.
// ----------------------------------------------------------------------------
class OomCountdownGuard {
public:
    ~OomCountdownGuard() { FastAllocTestSetOOMCountdown(0); }
    OomCountdownGuard() = default;
    OomCountdownGuard(const OomCountdownGuard&) = delete;
    OomCountdownGuard& operator=(const OomCountdownGuard&) = delete;
};
