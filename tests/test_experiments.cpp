// ============================================================================
// Architecture-experiment tests (section 9 of the audit brief).
//
// One file, compiled only with an experiment enabled (CMake registers the
// fast_alloc_experiment_tests target when any FASTALLOC_EXPERIMENT_* option is
// on). Each experiment's cases live under its own #if, so a build with one
// experiment enabled runs exactly that experiment's tests against the library
// built with it. The regular suite runs under the same configuration as well.
//
// Assertions are never made from worker threads; workers record what they saw
// and the main thread verifies.
// ============================================================================
// R02B's pinning test needs pthread_setaffinity_np (glibc): the feature-test
// macro must be set before the first system include.
#if defined(__linux__) && !defined(_GNU_SOURCE)
#define _GNU_SOURCE
#endif
#include <gtest/gtest.h>

#include "fast_alloc.h"
#include "fast_alloc_config.h"
#include "global_heap.h"
#include "os_memory.h"
#include "test_hooks.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <thread>
#include <vector>

using namespace FastAlloc;

namespace {

// Bytes the class holds per block (header included).
[[maybe_unused]] std::size_t ClassOfRequest(std::size_t request) {
    return RequestToClass(request);
}

// Frees 'n' live blocks of 'request' bytes and then flushes this thread's
// cache: a bin of at most 64 blocks takes the deferred hand-off (thread-exit
// path), so whatever the refill surplus, every block of the class reaches the
// pending path without any lock contention.
#if FASTALLOC_EXPERIMENT_R01_ENABLED
void FreeAndFlush(std::size_t n, std::size_t request) {
    std::vector<void*> blocks;
    blocks.reserve(n);
    for (std::size_t i = 0; i < n; ++i)
        blocks.push_back(fast_malloc(request));
    for (void* p : blocks)
        fast_free(p);
    fast_alloc_purge_thread_cache();
}

std::size_t PendingBytesTotal(std::size_t class_index) {
    std::size_t total = 0;
    for (std::uint32_t a = 0; a < GlobalHeap::NUM_ARENAS; ++a)
        total += FastAllocTestPendingBytes(a, class_index);
    return total;
}
std::size_t PendingBytesAllClasses() {
    std::size_t total = 0;
    for (std::size_t c = 0; c < NUM_SIZE_CLASSES; ++c)
        total += PendingBytesTotal(c);
    return total;
}
#endif

#if FASTALLOC_EXPERIMENT_R02_ENABLED
std::size_t TransferCountTotal(std::size_t class_index) {
    std::size_t total = 0;
    for (std::uint32_t a = 0; a < GlobalHeap::NUM_ARENAS; ++a)
        total += FastAllocTestTransferCount(a, class_index);
    return total;
}
// Drives one class of this thread past its TLS limit: the overflow flush
// parks up to the transfer cache's room (R02) and the rest goes back to the
// slabs. Returns the parked count afterwards.
std::size_t OverflowIntoTransfer(std::size_t request) {
    const std::size_t cls = ClassOfRequest(request);
    const std::size_t limit = CACHE_LIMITS[cls];
    std::vector<void*> blocks;
    blocks.reserve(limit + 64);
    for (std::size_t i = 0; i < limit + 64; ++i)
        blocks.push_back(fast_malloc(request));
    for (void* p : blocks)
        fast_free(p);
    fast_alloc_purge_thread_cache();
    return TransferCountTotal(cls);
}
#endif

#if FASTALLOC_EXPERIMENT_R05_ENABLED
constexpr std::size_t kLargeRequest = 128 * 1024; // 33 pages per span
constexpr std::size_t kLargeSpanBytes = 33 * 4096;

// Parks 'n' large spans in the page cache: allocates and frees n large
// blocks, then flushes this thread's large cache. The cache was purged and
// the small bins were empty, so exactly these spans sit in it.
void ParkLargeSpans(std::size_t n) {
    std::vector<void*> blocks;
    blocks.reserve(n);
    for (std::size_t i = 0; i < n; ++i) {
        void* p = fast_malloc(kLargeRequest);
        ASSERT_NE(p, nullptr);
        std::memset(p, 0x5A, 4096);
        blocks.push_back(p);
    }
    for (void* p : blocks)
        fast_free(p);
    fast_alloc_purge_thread_cache();
}
#endif

#if FASTALLOC_EXPERIMENT_R10_ENABLED
constexpr std::size_t kSlabRequest = 200; // 224-byte class, 64-KiB slabs
constexpr std::size_t kSlabSpanBytes = 16 * 4096;

// Creates 'slabs' worth of 16-page slab spans of one class: the refills of
// the class carve them back to back from the pool chunk. The blocks are
// returned in 'blocks' (the caller frees them when the layout is complete).
// Every span is 16 pages, so the span count is the cached bytes / 64 KiB.
void CarveSlabSpans(std::size_t blocks_wanted, std::vector<void*>& blocks) {
    for (std::size_t i = 0; i < blocks_wanted; ++i) {
        void* p = fast_malloc(kSlabRequest);
        ASSERT_NE(p, nullptr);
        std::memset(p, 0x33, kSlabRequest);
        blocks.push_back(p);
    }
}

// Parked blocks back to their slabs when R02 is on in this build: its transfer
// caches keep flushed blocks out of the slabs, and a slab whose blocks sit in
// a transfer cache does not empty, so fewer spans reach the page cache.
void ReturnParkedBlocksToSlabs() {
#if FASTALLOC_EXPERIMENT_R02_ENABLED
    FastAllocTestDrainTransferCaches();
#endif
}

// Frees every block and flushes this thread's cache: the empty slab spans
// reach the page cache in one bin. Returns the number of cached spans.
std::size_t ParkSlabSpans(std::size_t slabs) {
    std::vector<void*> blocks;
    CarveSlabSpans(slabs * 256, blocks);
    for (void* p : blocks)
        fast_free(p);
    blocks.clear();
    fast_alloc_purge_thread_cache();
    ReturnParkedBlocksToSlabs();
    return FastAllocTestCachedSpanCount();
}
#endif

#if FASTALLOC_QUARANTINE_ACTIVE
constexpr std::size_t kQRequest = 48; // 64-byte class
#endif

} // namespace

// ===========================================================================
// R01: batched cross-thread returns with a byte budget
// ===========================================================================
#if FASTALLOC_EXPERIMENT_R01_ENABLED

TEST(R01Test, PublishesInBatchesOfTheConfiguredLimit) {
    FastAllocTestSetR01PendingBytes(1ull << 40); // never reached here
    const std::size_t requests[4] = {48, 80, 112, 144};
    const std::uint32_t limits[4] = {1, 8, 32, 64};
    for (std::size_t i = 0; i < 4; ++i) {
        SCOPED_TRACE("batch limit " + std::to_string(limits[i]));
        FastAllocTestSetR01Batch(limits[i]);
        fast_alloc_purge(); // every pending queue empty, bytes 0
        const std::size_t cls = ClassOfRequest(requests[i]);
        const std::uint64_t pushes0 = fast_alloc_stats().pending_queue_pushes;
        // The surplus this test cannot avoid: the refills that served the
        // 32 allocations may leave extra blocks parked in the TLS bin, and
        // the final flush defers THE WHOLE BIN. Its exact size is measured
        // after the allocations (the class limit is 8192, so no overflow
        // flush happens mid-free), making the parked total deterministic
        // per build: the 32 freed blocks plus that surplus.
        std::uint32_t tls_counts[NUM_SIZE_CLASSES] = {0};
        std::vector<void*> blocks;
        blocks.reserve(32);
        for (std::size_t b = 0; b < 32; ++b)
            blocks.push_back(fast_malloc(requests[i]));
        // After the allocations, before the frees: the bin's surplus.
        FastAllocTestTlsBinCounts(tls_counts, NUM_SIZE_CLASSES);
        const std::size_t surplus = tls_counts[cls];
        for (void* p : blocks)
            fast_free(p);
        fast_alloc_purge_thread_cache();
        const std::size_t bytes = PendingBytesTotal(cls);
        ASSERT_GT(bytes, 0u);
        const std::size_t block_size = ClassIndexToSize(cls);
        ASSERT_EQ(bytes % block_size, 0u);
        const std::size_t blocks_parked = bytes / block_size;
        // Exactness: the parked queue carries the 32 freed blocks PLUS the
        // measured refill surplus, byte for byte. A skipped batch
        // contribution (one block per publication lost) shows up here.
        ASSERT_EQ(bytes, (surplus + 32u) * block_size);
        ASSERT_EQ(blocks_parked, surplus + 32u);
        const std::uint64_t pushes = fast_alloc_stats().pending_queue_pushes - pushes0;
        // One message (one CAS) per batch of at most 'limit' blocks.
        EXPECT_EQ(pushes, static_cast<std::uint64_t>((blocks_parked + limits[i] - 1) / limits[i]));
        FastAllocTestSetR01Batch(32); // restore the default
        fast_alloc_purge();
    }
}

TEST(R01Test, QueuePastItsByteBudgetIsDrainedByThePublisher) {
    FastAllocTestSetR01Batch(8);
    FastAllocTestSetR01PendingBytes(64); // less than one batch: every batch drains
    fast_alloc_purge();
    FreeAndFlush(32, 48);
    // Every publication pushed the (arena, class) queue past its budget and
    // the publisher returned the blocks to their slabs at once.
    EXPECT_EQ(PendingBytesTotal(ClassOfRequest(48)), 0u);
    // Nothing is stranded: the blocks are reusable and the accounting is
    // exact after a purge.
    void* a = fast_malloc(48);
    ASSERT_NE(a, nullptr);
    fast_free(a);
    fast_alloc_purge();
    EXPECT_EQ(PendingBytesAllClasses(), 0u);
    FastAllocTestSetR01PendingBytes(64 * 1024);
}

TEST(R01Test, PendingByteAccountingIsExactAfterThreadExits) {
    FastAllocTestSetR01Batch(16);
    FastAllocTestSetR01PendingBytes(1ull << 40);
    fast_alloc_purge();

    // Eight workers of different arenas and classes exit with live surplus
    // blocks in their bins: each publishes batches through the deferred
    // hand-off while the others run.
    std::vector<std::thread> workers;
    for (std::size_t t = 0; t < 8; ++t) {
        workers.emplace_back([t] {
            const std::size_t request = 32 + 16 * (t % 4);
            std::vector<void*> blocks;
            blocks.reserve(64);
            for (std::size_t i = 0; i < 40; ++i) {
                void* p = fast_malloc(request);
                if (p)
                    std::memset(p, static_cast<int>(t), request);
                blocks.push_back(p);
            }
            for (void* p : blocks)
                fast_free(p);
        });
    }
    for (std::thread& w : workers)
        w.join();

    // Before any drain, every parked byte is accounted for on exactly one
    // queue per (arena, class): the sum over all queues is an exact figure.
    std::size_t parked = 0;
    for (std::size_t c = 0; c < NUM_SIZE_CLASSES; ++c)
        parked += PendingBytesTotal(c);
    EXPECT_GT(parked, 0u);
    // The high-water mark is a process-wide maximum: it is at least one
    // full batch of the smallest class published so far.
    EXPECT_GE(FastAllocTestPendingBytesHighWater(), 16u * 32u);
    // A purge drains every queue: the accounting must come out exactly zero.
    fast_alloc_purge();
    EXPECT_EQ(PendingBytesAllClasses(), 0u);
}
#endif

// ===========================================================================
// R02: bounded transfer cache for hot classes
// ===========================================================================
#if FASTALLOC_EXPERIMENT_R02_ENABLED

TEST(R02Test, OverflowFlushParksBlocksInTheTransferCache) {
    fast_alloc_purge();
    const std::size_t cls = ClassOfRequest(64); // 80-byte class: hot
    ASSERT_LT(cls, 16u);
    const std::size_t parked = OverflowIntoTransfer(64);
    EXPECT_EQ(parked, 128u); // kTransferSlots

    // The next allocations of the class are served from the parked blocks
    // and the slabs that received the rest of the flush.
    std::vector<void*> blocks;
    blocks.reserve(8256);
    for (std::size_t i = 0; i < 8256; ++i) {
        void* p = fast_malloc(64);
        ASSERT_NE(p, nullptr);
        std::memset(p, 0x61, 64);
        blocks.push_back(p);
    }
    // The refills drew on the transfer cache (a refill takes what its target
    // needs; a remainder stays parked for the next one). Whether a slab was
    // released meanwhile is the page cache's business, not asserted here.
    EXPECT_LT(TransferCountTotal(cls), parked);
    for (void* p : blocks) {
        const unsigned char* c = static_cast<const unsigned char*>(p);
        for (std::size_t b = 0; b < 64; ++b)
            ASSERT_EQ(c[b], 0x61);
    }
    for (void* p : blocks)
        fast_free(p);
    fast_alloc_purge_thread_cache();
}

TEST(R02Test, TransferCacheStaysBounded) {
    fast_alloc_purge();
    for (int round = 0; round < 5; ++round) {
        const std::size_t parked = OverflowIntoTransfer(64);
        EXPECT_LE(parked, 128u);
        EXPECT_EQ(parked, 128u); // full after an overflow flush
    }
    fast_alloc_purge();
    EXPECT_EQ(TransferCountTotal(ClassOfRequest(64)), 0u);
}

TEST(R02Test, PurgeDrainsTheTransferCache) {
    fast_alloc_purge();
    ASSERT_EQ(OverflowIntoTransfer(64), 128u);
    // Blocks of the class sit only in the transfer cache and the slabs now:
    // a purge must empty the former so the latter can empty too.
    fast_alloc_purge();
    EXPECT_EQ(TransferCountTotal(ClassOfRequest(64)), 0u);
    EXPECT_EQ(FastAllocTestPageCacheBytes(), 0u);
}

// The adaptive refill target: a refill that the transfer cache
// served in full halves the next batch; the doubling ramp is kept otherwise.
// Arena assignment rotates round-robin over 16 arenas, so after 15 cache
// creations a new thread lands on the main thread's arena, with a fresh
// thread cache whose ramp restarts at 16 and with the arena's transfer cache
// (filled below) holding 128 blocks of the class.
TEST(R02Test, RefillTargetHalvesWhenTheTransferCacheServesTheWholeBatch) {
    fast_alloc_purge();
    ASSERT_EQ(OverflowIntoTransfer(48), 128u); // class 3 (64 B), this arena
    std::uint32_t target_after_16 = 0;
    std::uint32_t target_after_32 = 0;
    std::size_t parked_after = 0;
    for (std::size_t i = 0; i < 15; ++i) {
        std::thread burner([] {
            void* p = fast_malloc(8);
            if (p)
                fast_free(p);
        });
        burner.join();
    }
    std::thread probe([&] {
        void* first = fast_malloc(48); // refill 16 from the transfer cache
        target_after_16 = FastAllocTestRefillTarget(3);
        std::vector<void*> more;
        more.reserve(16);
        for (std::size_t i = 0; i < 16; ++i)
            more.push_back(fast_malloc(48)); // the 16th refills 32
        target_after_32 = FastAllocTestRefillTarget(3);
        parked_after = TransferCountTotal(3);
        fast_free(first);
        for (void* p : more)
            fast_free(p);
    });
    probe.join();
    // 16 blocks served a target of 16: the ramp doubles to 32.
    EXPECT_EQ(target_after_16, 32u);
    // 32 blocks served a target of 32 (> 16): the next target halves.
    EXPECT_EQ(target_after_32, 16u);
    EXPECT_EQ(parked_after, 128u - 16 - 32);
    fast_alloc_purge();
}

TEST(R02Test, HotClassChurnFromFourThreadsKeepsEveryPayload) {
    fast_alloc_purge();
    std::atomic<int> failures{0};
    std::vector<std::thread> workers;
    for (std::size_t t = 0; t < 4; ++t) {
        workers.emplace_back([&failures, t] {
            std::vector<void*> live;
            live.reserve(3000);
            for (int round = 0; round < 200; ++round) {
                for (std::size_t i = 0; i < 32; ++i) {
                    void* p = fast_malloc(48);
                    if (!p) {
                        ++failures;
                        return;
                    }
                    std::memset(p, static_cast<int>(t + 1), 48);
                    live.push_back(p);
                }
                for (void* p : live) {
                    const unsigned char* c = static_cast<const unsigned char*>(p);
                    for (std::size_t b = 0; b < 48; ++b) {
                        if (c[b] != static_cast<unsigned char>(t + 1)) {
                            ++failures;
                            return;
                        }
                    }
                }
                for (void* p : live)
                    fast_free(p);
                live.clear();
            }
        });
    }
    for (std::thread& w : workers)
        w.join();
    EXPECT_EQ(failures.load(), 0);
    fast_alloc_purge();
}
#endif

// ===========================================================================
// R05: time-based span-cache decay behind an injectable clock
// ===========================================================================
#if FASTALLOC_EXPERIMENT_R05_ENABLED

class R05Test : public ::testing::Test {
protected:
    void SetUp() override {
        fast_alloc_purge_thread_cache();
        fast_alloc_purge();
#if FASTALLOC_EXPERIMENT_R03_ENABLED
        // Under R03 the fraction math would apply PER SHARD (floor(kept x
        // elapsed/interval) per shard): spans spread thin round to zero
        // even when the bin as a whole owes a release. These tests pin
        // the DECAY math, so the spans are kept in one shard; the sharded
        // composition is exercised by R03's own suite and the all-on row.
        FastAllocTestSetR03Shards(1);
#endif
        FastAllocTestSetDecayIntervalMs(1000);
        FastAllocTestSetDecayClockNs(t0);
    }
    void TearDown() override {
#if FASTALLOC_EXPERIMENT_R03_ENABLED
        FastAllocTestSetR03Shards(4);
#endif
        FastAllocTestClearDecayClock();
        FastAllocTestSetDecayIntervalMs(10000);
        fast_alloc_purge();
    }
    static constexpr std::uint64_t t0 = 1000000000000ull; // 1000 s
    static constexpr std::uint64_t kIntervalNs = 1000000000ull;
    void Advance(std::uint64_t ns) { FastAllocTestSetDecayClockNs(t0 + ns); }
};

TEST_F(R05Test, HalfIntervalReleasesTheOldestHalfThenTheRestGradually) {
    ParkLargeSpans(8);
    ASSERT_EQ(FastAllocTestCachedSpanCount(), 8u);
    ASSERT_EQ(FastAllocTestPageCacheBytes(), 8 * kLargeSpanBytes);
    // Zero elapsed: nothing.
    EXPECT_EQ(FastAllocTestDecaySweep(), 0u);
    EXPECT_EQ(FastAllocTestCachedSpanCount(), 8u);
    // Half an interval: the oldest half of the bin.
    Advance(kIntervalNs / 2);
    EXPECT_EQ(FastAllocTestDecaySweep(), 4 * kLargeSpanBytes);
    EXPECT_EQ(FastAllocTestCachedSpanCount(), 4u);
    // Another half interval from the last sweep: half of what remained.
    Advance(kIntervalNs);
    EXPECT_EQ(FastAllocTestDecaySweep(), 2 * kLargeSpanBytes);
    EXPECT_EQ(FastAllocTestCachedSpanCount(), 2u);
    // A full interval since the last sweep: everything.
    Advance(2 * kIntervalNs);
    EXPECT_EQ(FastAllocTestDecaySweep(), 2 * kLargeSpanBytes);
    EXPECT_EQ(FastAllocTestCachedSpanCount(), 0u);
}

TEST_F(R05Test, FullIntervalReleasesEverythingAndSoDoesALargerJump) {
    ParkLargeSpans(8);
    Advance(kIntervalNs); // exactly one interval
    EXPECT_EQ(FastAllocTestDecaySweep(), 8 * kLargeSpanBytes);
    EXPECT_EQ(FastAllocTestCachedSpanCount(), 0u);

    ParkLargeSpans(8);
    Advance(10 * kIntervalNs); // deadline overshoot, clock jump
    EXPECT_EQ(FastAllocTestDecaySweep(), 8 * kLargeSpanBytes);
    EXPECT_EQ(FastAllocTestCachedSpanCount(), 0u);
}

TEST_F(R05Test, DisabledDecayKeepsTheBoundedCachePolicy) {
    ParkLargeSpans(8);
    FastAllocTestSetDecayIntervalMs(0);
    Advance(100 * kIntervalNs);
    EXPECT_EQ(FastAllocTestDecaySweep(), 0u);
    EXPECT_EQ(FastAllocTestPageCacheBytes(), 8 * kLargeSpanBytes);
    EXPECT_EQ(FastAllocTestCachedSpanCount(), 8u);
    // An explicit purge still releases everything.
    fast_alloc_purge();
    EXPECT_EQ(FastAllocTestPageCacheBytes(), 0u);
}

TEST_F(R05Test, ClockRegressionRollsBackAndReleasesNothing) {
    ParkLargeSpans(8);
    Advance(kIntervalNs / 2);
    EXPECT_EQ(FastAllocTestDecaySweep(), 4 * kLargeSpanBytes);
    // The clock goes backwards to the reading before the first sweep: no
    // release, and the last-sweep reading rolls back with it.
    FastAllocTestSetDecayClockNs(t0 - kIntervalNs / 2);
    EXPECT_EQ(FastAllocTestDecaySweep(), 0u);
    EXPECT_EQ(FastAllocTestCachedSpanCount(), 4u);
    // From the rolled-back reading a full interval has elapsed: all of the
    // remainder goes.
    Advance(kIntervalNs);
    EXPECT_EQ(FastAllocTestDecaySweep(), 4 * kLargeSpanBytes);
    EXPECT_EQ(FastAllocTestCachedSpanCount(), 0u);
}

TEST_F(R05Test, EmptyPeriodsAndRepeatedSweepsAreHarmless) {
    ParkLargeSpans(8);
    Advance(kIntervalNs);
    EXPECT_EQ(FastAllocTestDecaySweep(), 8 * kLargeSpanBytes);
    const std::uint64_t sweeps0 = FastAllocTestDecaySweeps();
    EXPECT_EQ(FastAllocTestDecaySweep(), 0u);
    EXPECT_EQ(FastAllocTestDecaySweep(), 0u);
    EXPECT_EQ(FastAllocTestDecaySweeps(), sweeps0 + 2);
    EXPECT_EQ(FastAllocTestPageCacheBytes(), 0u);
}

TEST_F(R05Test, SteadyClockDecaysAfterRealTime) {
    ParkLargeSpans(8);
    FastAllocTestClearDecayClock();
    FastAllocTestSetDecayIntervalMs(1);
    EXPECT_EQ(FastAllocTestDecaySweep(), 0u); // re-arms on the real clock
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    EXPECT_EQ(FastAllocTestDecaySweep(), 8 * kLargeSpanBytes);
    EXPECT_EQ(FastAllocTestCachedSpanCount(), 0u);
}

TEST_F(R05Test, MemoryIsReusableAfterDecayAndNextBurstPaysTheFaults) {
    ParkLargeSpans(8);
    Advance(kIntervalNs);
    ASSERT_EQ(FastAllocTestDecaySweep(), 8 * kLargeSpanBytes);
    // The next burst obtains fresh pages and every byte is writable again.
    std::vector<void*> blocks;
    blocks.reserve(8);
    for (std::size_t i = 0; i < 8; ++i) {
        void* p = fast_malloc(kLargeRequest);
        ASSERT_NE(p, nullptr);
        std::memset(p, 0x77, kLargeRequest);
        blocks.push_back(p);
    }
    for (void* p : blocks) {
        const unsigned char* c = static_cast<const unsigned char*>(p);
        for (std::size_t b = 0; b < kLargeRequest; b += 4096)
            ASSERT_EQ(c[b], 0x77);
    }
    for (void* p : blocks)
        fast_free(p);
    fast_alloc_purge_thread_cache();
    EXPECT_GE(FastAllocTestCachedSpanCount(), 8u);
}

// The decay sweep runs on page-cache traffic, so a span parked long ago is
// released by the next insert or miss once a quarter interval has passed.
TEST_F(R05Test, AmortizedSweepRunsOnPageCacheTraffic) {
    ParkLargeSpans(8);
    Advance(kIntervalNs); // a full interval, but no traffic yet
    EXPECT_EQ(FastAllocTestCachedSpanCount(), 8u);
    const std::uint64_t sweeps0 = FastAllocTestDecaySweeps();
    void* p = fast_malloc(kLargeRequest); // a page-cache miss runs the sweep
    ASSERT_NE(p, nullptr);
    EXPECT_EQ(FastAllocTestDecaySweeps(), sweeps0 + 1);
    EXPECT_LE(FastAllocTestCachedSpanCount(), 1u);
    fast_free(p);
    fast_alloc_purge_thread_cache();
}
#endif

// ===========================================================================
// R10: coalesced span release and the dry-run decommit hook
//
// Slab spans of one class are carved from the pool bump by bump, so they lie
// back to back inside one 4-MiB chunk: exactly the runs the merge joins. The
// merge rule is Linux-pool-only (SamePoolChunk); where no pool exists every
// span is released on its own, which the first test pins as well.
// ===========================================================================
#if FASTALLOC_EXPERIMENT_R10_ENABLED

class R10Test : public ::testing::Test {
protected:
    void SetUp() override {
        FastAllocTestSetDecommitMerge(true);
        FastAllocTestSetDecommitDryRun(false);
#if FASTALLOC_EXPERIMENT_R05_ENABLED
        // R05 in the same build: a decay sweep between parking and counting
        // would release spans; the R10 measurements need the cache as parked.
        FastAllocTestSetDecayIntervalMs(0);
#endif
        fast_alloc_purge();
    }
    void TearDown() override {
#if FASTALLOC_EXPERIMENT_R05_ENABLED
        FastAllocTestSetDecayIntervalMs(10000);
#endif
        FastAllocTestSetDecommitDryRun(false);
        FastAllocTestSetDecommitMerge(true);
        fast_alloc_purge();
    }
    // Parks one 256-KiB block (65 pages) through the large path.
    void ParkOneLargeSpan() {
        void* p = fast_malloc(256 * 1024);
        ASSERT_NE(p, nullptr);
        std::memset(p, 0x44, 4096);
        fast_free(p);
        fast_alloc_purge_thread_cache();
        ReturnParkedBlocksToSlabs();
    }
};

TEST_F(R10Test, SlabSpansArePoolBacked) {
    void* p = fast_malloc(kSlabRequest);
    ASSERT_NE(p, nullptr);
#if defined(__linux__) && !defined(FASTALLOC_WINVA_EMULATION)
    EXPECT_TRUE(OSMemory::IsPoolBacked(p));
#else
    EXPECT_FALSE(OSMemory::IsPoolBacked(p));
#endif
    fast_free(p);
    fast_alloc_purge_thread_cache();
}

// Dry run: the purge walks, sorts and counts exactly as for real, but no OS
// call is made; the spans leave the cache either way (libpas' dry-run
// semantics: the log is consumed, the pages are not released).
TEST_F(R10Test, AdjacentSlabSpansAreReleasedInOneCall) {
    const std::size_t spans = ParkSlabSpans(8);
    ASSERT_GE(spans, 8u);
    ASSERT_EQ(FastAllocTestPageCacheBytes(), spans * kSlabSpanBytes); // all 16 pages

    FastAllocTestResetDecommitCounters();
    FastAllocTestSetDecommitDryRun(true);
    EXPECT_EQ(FastAllocTestPurgePageCache(), spans * kSlabSpanBytes);
    FastAllocTestSetDecommitDryRun(false);
    const std::uint64_t dry_calls = FastAllocTestDecommitCalls();
    EXPECT_EQ(FastAllocTestDecommitSpans(), spans);
    EXPECT_EQ(FastAllocTestDryRunCalls(), dry_calls);
    EXPECT_EQ(FastAllocTestOsFreeCalls(), 0u);    // nothing reached the OS
    EXPECT_EQ(FastAllocTestPageCacheBytes(), 0u); // but the cache was consumed
#if defined(__linux__) && !defined(FASTALLOC_WINVA_EMULATION)
    EXPECT_GE(dry_calls, 1u);
    EXPECT_LT(dry_calls, spans); // at least one run of several spans
#else
    EXPECT_EQ(dry_calls, spans); // no pool: one call per span
#endif

    // The real purge: exactly one OS call per release call, so the merged run
    // is one madvise and not one per span.
    const std::size_t spans2 = ParkSlabSpans(8);
    ASSERT_EQ(spans2, spans);
    FastAllocTestResetDecommitCounters();
    EXPECT_EQ(FastAllocTestPurgePageCache(), spans2 * kSlabSpanBytes);
    EXPECT_EQ(FastAllocTestDecommitSpans(), spans2);
    EXPECT_EQ(FastAllocTestOsFreeCalls(), FastAllocTestDecommitCalls());
#if defined(__linux__) && !defined(FASTALLOC_WINVA_EMULATION)
    EXPECT_LT(FastAllocTestDecommitCalls(), spans2);
#else
    EXPECT_EQ(FastAllocTestDecommitCalls(), spans2);
#endif
}

TEST_F(R10Test, MergeOffReleasesOneCallPerSpan) {
    const std::size_t spans = ParkSlabSpans(8);
    ASSERT_GE(spans, 8u);
    FastAllocTestSetDecommitMerge(false);
    FastAllocTestResetDecommitCounters();
    EXPECT_EQ(FastAllocTestPurgePageCache(), spans * kSlabSpanBytes);
    EXPECT_EQ(FastAllocTestDecommitCalls(), spans);
    EXPECT_EQ(FastAllocTestDecommitSpans(), spans);
    EXPECT_EQ(FastAllocTestOsFreeCalls(), spans);
}

TEST_F(R10Test, SpansOfDifferentBinsAreNeverMerged) {
    ParkSlabSpans(2);   // 16-page spans in one bin
    ParkOneLargeSpan(); // one 65-page span in another bin
    const std::size_t spans = FastAllocTestCachedSpanCount();
    ASSERT_GE(spans, 3u);
    FastAllocTestResetDecommitCounters();
    fast_alloc_purge();
    // One call per slab span (they may join each other) plus one for the
    // large span, which never joins a slab run.
    EXPECT_EQ(FastAllocTestDecommitSpans(), spans);
    EXPECT_EQ(FastAllocTestOsFreeCalls(), FastAllocTestDecommitCalls());
    EXPECT_LE(FastAllocTestDecommitCalls(), spans);
}

// Slab group A, then a pooled 256-KiB block, then slab group B: all carved
// from the bump in that order. A's spans and B's spans each form runs; the
// large span lies between them in another bin and joins neither.
TEST_F(R10Test, OnlyAdjacentSpansOfOneChunkAreJoined) {
    std::vector<void*> held;
    CarveSlabSpans(8 * 256, held); // group A
    void* big = fast_malloc(256 * 1024);
    ASSERT_NE(big, nullptr);
    std::memset(big, 0x44, 4096);
    CarveSlabSpans(8 * 256, held); // group B, carved after 'big'
    for (void* p : held)
        fast_free(p);
    fast_free(big);
    fast_alloc_purge_thread_cache();
    ReturnParkedBlocksToSlabs();
    const std::size_t spans = FastAllocTestCachedSpanCount();
    ASSERT_GE(spans, 16u); // 15 slab spans of 4096 blocks + the large span
    FastAllocTestResetDecommitCounters();
    fast_alloc_purge();
    EXPECT_EQ(FastAllocTestDecommitSpans(), spans);
    EXPECT_EQ(FastAllocTestOsFreeCalls(), FastAllocTestDecommitCalls());
    const std::uint64_t calls = FastAllocTestDecommitCalls();
#if defined(__linux__) && !defined(FASTALLOC_WINVA_EMULATION)
    EXPECT_GE(calls, 2u);    // the large span alone + at least one slab run
    EXPECT_LT(calls, spans); // some slab spans joined
#else
    EXPECT_EQ(calls, spans);
#endif
}
#endif

// ===========================================================================
// R12: bounded per-thread quarantine, diagnostic build
// ===========================================================================
#if FASTALLOC_QUARANTINE_ACTIVE

class QuarantineTest : public ::testing::Test {
protected:
    void SetUp() override {
        FastAllocTestSetQuarantineSlots(256);
        FastAllocTestSetQuarantineBytes(64 * 1024);
        fast_alloc_purge_thread_cache();
    }
    void TearDown() override {
        FastAllocTestSetQuarantineSlots(256);
        FastAllocTestSetQuarantineBytes(64 * 1024);
        fast_alloc_purge_thread_cache();
        fast_alloc_purge();
    }
    // Allocates and frees one block of the class: one quarantine entry.
    void* FreeOne() {
        void* p = fast_malloc(kQRequest);
        std::memset(p, 0x11, kQRequest);
        fast_free(p);
        return p;
    }
};

TEST_F(QuarantineTest, FreedBlockIsNotReusedWhileItWaits) {
    void* p = fast_malloc(kQRequest);
    ASSERT_NE(p, nullptr);
    memset(p, 0x22, kQRequest);
    fast_free(p);
    EXPECT_EQ(FastAllocTestQuarantineSlots(), 1u);
    EXPECT_EQ(FastAllocTestQuarantineBytes(), 48u); // the class's usable bytes

    // The freed block waits: the next allocations never return it...
    std::vector<void*> live;
    live.reserve(8);
    for (std::size_t i = 0; i < 8; ++i) {
        void* q = fast_malloc(kQRequest);
        ASSERT_NE(q, nullptr);
        EXPECT_NE(q, p);
        live.push_back(q);
    }
    EXPECT_EQ(FastAllocTestQuarantineSlots(), 1u);
    for (void* q : live)
        fast_free(q);
    EXPECT_EQ(FastAllocTestQuarantineSlots(), 9u);
    fast_alloc_purge_thread_cache();
    live.clear();
}

// The oldest entry leaves when the ring is full; it is linked into the bin
// head and is the very next block handed out - still carrying its poison,
// which proves it came out of the quarantine and not from a fresh slab.
TEST_F(QuarantineTest, OldestEntryRejoinsItsBinWhenTheRingIsFull) {
    void* p = fast_malloc(kQRequest);
    ASSERT_NE(p, nullptr);
    memset(p, 0x99, kQRequest);
    fast_free(p);
    void* seen = nullptr;
    for (std::size_t i = 0; i < 300 && !seen; ++i) {
        void* q = fast_malloc(kQRequest);
        ASSERT_NE(q, nullptr);
        if (q == p)
            seen = q;
        fast_free(q); // each cycle adds one entry; the oldest leaves
    }
    ASSERT_EQ(seen, p);
    const unsigned char* c = static_cast<const unsigned char*>(p);
    for (std::size_t b = 0; b < 40; ++b)
        EXPECT_EQ(c[b], 0xDD);
    EXPECT_LE(FastAllocTestQuarantineSlots(), 256u);
    fast_alloc_purge_thread_cache();
}

TEST_F(QuarantineTest, SecondFreeOfAWaitingBlockIsRejected) {
    void* p = fast_malloc(kQRequest);
    ASSERT_NE(p, nullptr);
    fast_alloc_stats(); // flush this thread's counters first
    const std::size_t frees0 = fast_alloc_stats().small_frees;
    fast_free(p);
    EXPECT_EQ(fast_alloc_stats().small_frees, frees0 + 1);
    fast_free(p); // the block already carries the FREE stamp
    EXPECT_EQ(fast_alloc_stats().small_frees, frees0 + 1); // not accounted
    EXPECT_EQ(FastAllocTestQuarantineSlots(), 1u);
    fast_alloc_purge_thread_cache();
}

TEST_F(QuarantineTest, WriteDuringTheWaitIsReportedWhenTheBlockLeaves) {
    const std::uint64_t reports0 = FastAllocTestQuarantineUafReports();
    void* p = fast_malloc(kQRequest);
    ASSERT_NE(p, nullptr);
    fast_free(p);
    static_cast<unsigned char*>(p)[3] = 0x42; // use-after-free write
    for (std::size_t i = 0; i < 300; ++i) {
        void* q = fast_malloc(kQRequest);
        ASSERT_NE(q, nullptr);
        fast_free(q);
    }
    EXPECT_EQ(FastAllocTestQuarantineUafReports(), reports0 + 1);
    fast_alloc_purge_thread_cache();
}

TEST_F(QuarantineTest, SlotLimitBoundsTheWaitingEntries) {
    FastAllocTestSetQuarantineSlots(7);
    for (std::size_t i = 0; i < 100; ++i)
        FreeOne();
    EXPECT_EQ(FastAllocTestQuarantineSlots(), 7u);
    EXPECT_LE(FastAllocTestQuarantineBytes(), 7u * 48u);
    fast_alloc_purge_thread_cache();
    EXPECT_EQ(FastAllocTestQuarantineSlots(), 0u);
}

TEST_F(QuarantineTest, ByteLimitBoundsTheWaitingBytes) {
    FastAllocTestSetQuarantineBytes(2048); // 2048 / 48 = 42 entries of this class
    for (std::size_t i = 0; i < 100; ++i)
        FreeOne();
    EXPECT_LE(FastAllocTestQuarantineSlots(), 42u);
    EXPECT_LE(FastAllocTestQuarantineBytes(), 2048u);
    EXPECT_GT(FastAllocTestQuarantineSlots(), 0u);
    fast_alloc_purge_thread_cache();
}

TEST_F(QuarantineTest, DisabledQuarantineLinksTheBlockAtOnce) {
    FastAllocTestSetQuarantineSlots(0);
    void* p = fast_malloc(kQRequest);
    ASSERT_NE(p, nullptr);
    fast_free(p);
    EXPECT_EQ(FastAllocTestQuarantineSlots(), 0u);
    EXPECT_EQ(fast_malloc(kQRequest), p); // the bin head, handed straight back
    fast_alloc_purge_thread_cache();
}

TEST_F(QuarantineTest, PurgeOfThisThreadDrainsTheQuarantine) {
    for (std::size_t i = 0; i < 50; ++i)
        FreeOne();
    EXPECT_EQ(FastAllocTestQuarantineSlots(), 50u);
    fast_alloc_purge_thread_cache();
    EXPECT_EQ(FastAllocTestQuarantineSlots(), 0u);
    EXPECT_EQ(FastAllocTestQuarantineBytes(), 0u);
}

TEST_F(QuarantineTest, ThreadExitAccountsEveryQuarantinedFree) {
    fast_alloc_stats();
    fast_alloc_purge();
    const std::size_t live0 = fast_alloc_stats().current_live_bytes;
    std::atomic<std::size_t> waiting{0};
    std::thread worker([&waiting] {
        std::vector<void*> blocks;
        blocks.reserve(100);
        for (std::size_t i = 0; i < 100; ++i) {
            void* p = fast_malloc(kQRequest);
            if (p)
                std::memset(p, 0x31, kQRequest);
            blocks.push_back(p);
        }
        for (void* p : blocks)
            fast_free(p); // every block waits in the worker's quarantine
        waiting.store(FastAllocTestQuarantineSlots());
    });
    worker.join(); // the destructor drains the ring, then flushes the bins
    EXPECT_EQ(waiting.load(), 100u);
    EXPECT_EQ(fast_alloc_stats().current_live_bytes, live0);
    // The blocks are back in circulation: distinct, writable, accounted.
    std::vector<void*> blocks;
    blocks.reserve(100);
    for (std::size_t i = 0; i < 100; ++i) {
        void* p = fast_malloc(kQRequest);
        ASSERT_NE(p, nullptr);
        std::memset(p, 0x52, kQRequest);
        blocks.push_back(p);
    }
    for (std::size_t i = 0; i < blocks.size(); ++i)
        for (std::size_t j = i + 1; j < blocks.size(); ++j)
            ASSERT_NE(blocks[i], blocks[j]);
    for (void* p : blocks)
        fast_free(p);
    fast_alloc_purge_thread_cache();
}
#endif

// ===========================================================================
// R01B: batch-by-destination-slab list processing
// ===========================================================================
#if FASTALLOC_EXPERIMENT_R01B_ENABLED
namespace {
// A large class packs few blocks per 64-KiB slab, so a fixed number of
// blocks reliably covers several distinct slabs (bucket-table pressure).
constexpr std::size_t kR01BRequest = 8048; // ~8 blocks per slab
} // namespace

TEST(R01BTest, OverflowFlushBucketsByDestinationSlab) {
    FastAllocTestSetR01BBuckets(8);
    fast_alloc_purge();
    const std::uint64_t blocks0 = FastAllocTestR01BGroupedBlocks();
    const std::uint64_t groups0 = FastAllocTestR01BGroups();
    // 128 blocks of the largest class: the thread-cache flush runs through
    // the locked batch path (128 > kDeferMaxBin), i.e. the GROUPED
    // processor; they span ~16 slabs, so the emptied slabs park in the
    // page cache under its per-bin retention cap (32 spans of 16 pages).
    // The second round therefore reuses the same spans and must return
    // exactly the same addresses, with no OS page allocation.
    const std::size_t count = 128;
    std::vector<void*> blocks;
    blocks.reserve(count);
    for (std::size_t i = 0; i < count; ++i) {
        void* p = fast_malloc(kR01BRequest);
        ASSERT_NE(p, nullptr);
        std::memset(p, 0x41, 16);
        blocks.push_back(p);
    }
    for (void* p : blocks)
        fast_free(p);
    // All-on hygiene: R12's quarantine legally holds up to its byte limit
    // of this class; evict the waiters into the bin before the flush.
    DrainQuarantineForTest();
    fast_alloc_purge_thread_cache();
    const std::uint64_t grouped = FastAllocTestR01BGroupedBlocks() - blocks0;
    const std::uint64_t groups = FastAllocTestR01BGroups() - groups0;

    // Blocks left through groups, and fewer groups than blocks means real
    // grouping happened (the run table covered several blocks).
    ASSERT_GT(grouped, 0u);
    EXPECT_LT(groups, grouped);
    // Reuse: every freed block must come back. The second round allocates
    // the flush plus a surplus headroom (the refill ramp, the transfer
    // caches and the quarantine of an all-on build may delay individual
    // blocks, but nothing may lose them), and the freed set must be a
    // SUBSET of what the allocator hands out. A group whose run link was
    // corrupted parks blocks onto no list at all: they can never be
    // handed out again, and the subset check fails.
    std::vector<void*> want(blocks);
    std::sort(want.begin(), want.end());
    std::vector<void*> again;
    again.reserve(count + 640);
    for (std::size_t i = 0; i < count + 640; ++i) {
        void* p = fast_malloc(kR01BRequest);
        ASSERT_NE(p, nullptr);
        again.push_back(p);
    }
    std::sort(again.begin(), again.end());
    const std::vector<void*>::iterator unique_end = std::unique(again.begin(), again.end());
    ASSERT_EQ(unique_end, again.end()); // no duplicate handout, ever
    for (void* p : want) {
        if (!std::binary_search(again.begin(), again.end(), p)) {
            ADD_FAILURE() << "a freed block (" << p << ") was never handed out again";
            break;
        }
    }
    for (void* p : again)
        fast_free(p);
    fast_alloc_purge_thread_cache();
    fast_alloc_purge();
    FastAllocTestSetR01BBuckets(8);
}

TEST(R01BTest, FullTableFallsBackToTheClassicWalk) {
    // Two buckets against ~9 distinct slabs: the table fills and the tail of
    // the list must take the classic per-block walk (same invariants).
    FastAllocTestSetR01BBuckets(2);
    fast_alloc_purge();
    const std::uint64_t fallback0 = FastAllocTestR01BFallbackBlocks();
    const std::size_t cls = ClassOfRequest(kR01BRequest);
    const std::size_t limit = CACHE_LIMITS[cls];
    std::vector<void*> blocks;
    blocks.reserve(limit + 64);
    for (std::size_t i = 0; i < limit + 64; ++i) {
        void* p = fast_malloc(kR01BRequest);
        ASSERT_NE(p, nullptr);
        blocks.push_back(p);
    }
    for (void* p : blocks)
        fast_free(p);
    fast_alloc_purge_thread_cache();
    const std::uint64_t fallback = FastAllocTestR01BFallbackBlocks() - fallback0;
    EXPECT_GT(fallback, 0u);
    // The fallback path must leave everything reusable as well.
    for (std::size_t i = 0; i < blocks.size(); ++i)
        ASSERT_NE(fast_malloc(kR01BRequest), nullptr);
    fast_alloc_purge_thread_cache();
    fast_alloc_purge();
    FastAllocTestSetR01BBuckets(8);
}

TEST(R01BTest, ConcurrentCrossThreadFreesStayExact) {
    // Two threads exchange blocks of one class (each frees what the other
    // allocated): the pending path runs through the grouped processor, and
    // the live accounting must balance exactly.
    fast_alloc_purge();
    const std::uint64_t live0 = fast_alloc_stats().current_live_bytes;
    constexpr std::size_t kRequest = 208;
    std::atomic<std::size_t> failures{0};
    constexpr std::size_t kIters = 400;
    auto worker = [&](bool odd) {
        for (std::size_t t = 0; t < kIters; ++t) {
            std::vector<void*> live;
            for (std::size_t i = 0; i < 24; ++i) {
                void* p = fast_malloc(kRequest + (odd ? 16 : 0));
                if (!p) {
                    ++failures;
                    return;
                }
                std::memset(p, static_cast<int>(t & 0xFF), 48);
                live.push_back(p);
            }
            for (void* p : live)
                fast_free(p); // cross-thread frees once the other thread joins
            live.clear();
        }
    };
    std::thread a(worker, false);
    std::thread b(worker, true);
    a.join();
    b.join();
    fast_alloc_purge();
    EXPECT_EQ(failures.load(), 0u);
    EXPECT_EQ(fast_alloc_stats().current_live_bytes, live0);
    EXPECT_GT(FastAllocTestR01BGroupedBlocks(), 0u);
}
#endif

// ===========================================================================
// R03: page-local sharding of the global page bins
// ===========================================================================
#if FASTALLOC_EXPERIMENT_R03_ENABLED
TEST(R03Test, ShardsSpreadTheSpansOfOneBin) {
    FastAllocTestSetR03Shards(4);
    fast_alloc_purge();
    // Eight 33-page spans carved back-to-back: their first page numbers step
    // by 33, so page-number mod 4 spreads them over all four shards.
    constexpr std::size_t kRequest = 128 * 1024;
    constexpr std::size_t kPages = 33; // 32 payload pages + 1 header page
    std::vector<void*> spans;
    spans.reserve(8);
    for (std::size_t i = 0; i < 8; ++i) {
        void* p = fast_malloc(kRequest);
        ASSERT_NE(p, nullptr);
        std::memset(p, 0x5A, 4096);
        spans.push_back(p);
    }
    for (void* p : spans)
        fast_free(p);
    fast_alloc_purge_thread_cache();
    // The expected shard of every span follows its own first page (the
    // run base sits USER_OFFSET bytes before the returned pointer).
    const std::size_t page_size = OSMemory::GetPageSize();
    std::size_t expected[4] = {0, 0, 0, 0};
    for (void* p : spans) {
        const std::uintptr_t base = reinterpret_cast<std::uintptr_t>(p) - USER_OFFSET;
        ++expected[(base / page_size) % 4];
    }
    std::size_t per_shard[4] = {0, 0, 0, 0};
    std::size_t total = 0;
    for (std::size_t s = 0; s < 4; ++s) {
        per_shard[s] = FastAllocTestShardSpanCount(kPages, s);
        total += per_shard[s];
        // The shard-by-address mapping must match hook for hook: this is
        // what pins the selection (a skewed hash lands spans elsewhere).
        EXPECT_EQ(per_shard[s], expected[s]);
    }
    ASSERT_EQ(total, 8u);
    std::size_t nonempty = 0;
    for (std::size_t s = 0; s < 4; ++s)
        if (per_shard[s] > 0)
            ++nonempty;
    EXPECT_GE(nonempty, 2u);
    fast_alloc_purge();
    for (std::size_t s = 0; s < 4; ++s)
        EXPECT_EQ(FastAllocTestShardSpanCount(kPages, s), 0u);
    FastAllocTestSetR03Shards(4);
}

TEST(R03Test, ShardCountIsClampedToTheConfiguredRange) {
    EXPECT_EQ(FastAllocTestPageBinShards(), 4u); // default of the option
    FastAllocTestSetR03Shards(2);
    EXPECT_EQ(FastAllocTestPageBinShards(), 2u);
    FastAllocTestSetR03Shards(999); // clamped to the compile-time maximum
    EXPECT_EQ(FastAllocTestPageBinShards(), 8u);
    FastAllocTestSetR03Shards(4); // restore
    EXPECT_EQ(FastAllocTestPageBinShards(), 4u);
}

TEST(R03Test, PopsServeEveryShardUntilTheBinIsEmpty) {
    FastAllocTestSetR03Shards(4);
    fast_alloc_purge();
    constexpr std::size_t kRequest = 128 * 1024;
    constexpr std::size_t kPages = 33;
    std::vector<void*> spans;
    spans.reserve(8);
    for (std::size_t i = 0; i < 8; ++i)
        spans.push_back(fast_malloc(kRequest));
    for (void* p : spans)
        fast_free(p);
    fast_alloc_purge_thread_cache();
    const std::size_t cached0 = FastAllocTestPageCacheBytes();
    ASSERT_EQ(cached0, 8u * kPages * OSMemory::GetPageSize());
    // Popping every span again must find all four shards (not just shard 0),
    // and each pop returns a writable span with its bytes intact.
    for (std::size_t i = 0; i < 8; ++i) {
        void* p = fast_malloc(kRequest);
        ASSERT_NE(p, nullptr);
        std::memset(p, 0x33, 4096);
    }
    EXPECT_EQ(FastAllocTestPageCacheBytes(), 0u);
    // And the per-shard counts must be exactly zero: the pop bookkeeping
    // and the byte accounting move together (a count drift shows here even
    // when the byte total looks right).
    for (std::size_t s = 0; s < 4; ++s)
        EXPECT_EQ(FastAllocTestShardSpanCount(kPages, s), 0u);
    fast_alloc_purge_thread_cache();
    fast_alloc_purge();
}

TEST(R03Test, ConcurrentLargeTrafficKeepsEveryPayload) {
    FastAllocTestSetR03Shards(4);
    fast_alloc_purge();
    std::atomic<std::size_t> failures{0};
    auto worker = [&]() {
        for (std::size_t t = 0; t < 150; ++t) {
            std::vector<void*> live;
            for (std::size_t i = 0; i < 12; ++i) {
                void* p = fast_malloc(64 * 1024 + 64 * i);
                if (!p) {
                    ++failures;
                    return;
                }
                std::memset(p, static_cast<int>(t + 1), 4096);
                const unsigned char* c = static_cast<const unsigned char*>(p);
                for (std::size_t b = 0; b < 4096; ++b)
                    if (c[b] != static_cast<unsigned char>(t + 1)) {
                        ++failures;
                        return;
                    }
                live.push_back(p);
            }
            for (void* p : live)
                fast_free(p);
        }
    };
    std::thread w[4];
    for (auto& t : w)
        t = std::thread(worker);
    for (auto& t : w)
        t.join();
    fast_alloc_purge();
    EXPECT_EQ(failures.load(), 0u);
}
#endif

// ===========================================================================
// R02B: per-CPU arena selection, platform-gated
// ===========================================================================
#if FASTALLOC_EXPERIMENT_R02B_ENABLED
namespace {
// Pins this thread to one CPU when the platform allows it; false when the
// pin is impossible (single-CPU sandbox, restricted affinity).
bool PinThisThreadToCpu(int cpu) {
#if defined(__linux__) && defined(__GLIBC__) && defined(_GNU_SOURCE)
    cpu_set_t set;
    CPU_ZERO(&set);
    CPU_SET(cpu, &set);
    return pthread_setaffinity_np(pthread_self(), sizeof(set), &set) == 0;
#else
    (void)cpu;
    return false;
#endif
}
} // namespace

TEST(R02BTest, ThreadArenaIsValidEitherWay) {
    // Whatever the platform, every cache serves from a real arena index.
    const std::uint32_t arena = FastAllocTestThreadArena();
    EXPECT_LT(arena, GlobalHeap::NUM_ARENAS);
}

TEST(R02BTest, PinnedThreadsFollowTheirCpuOnLinuxGlibc) {
    if (!FastAllocTestR02BUsesCpu())
        GTEST_SKIP() << "per-CPU selection not compiled on this platform";
    if (std::thread::hardware_concurrency() < 2)
        GTEST_SKIP() << "single-CPU runner: the pin cannot spread threads";
    std::atomic<std::uint32_t> arena_cpu0{0xFF};
    std::atomic<std::uint32_t> arena_cpu1{0xFF};
    std::atomic<bool> pinned{false};
    std::thread t0([&] {
        if (!PinThisThreadToCpu(0))
            return;
        pinned = true;
        arena_cpu0 = FastAllocTestThreadArena();
    });
    std::thread t1([&] {
        if (!PinThisThreadToCpu(1))
            return;
        pinned = true;
        arena_cpu1 = FastAllocTestThreadArena();
    });
    t0.join();
    t1.join();
    if (!pinned)
        GTEST_SKIP() << "affinity restricted by the runner";
    EXPECT_EQ(arena_cpu0.load(), 0u % GlobalHeap::NUM_ARENAS);
    EXPECT_EQ(arena_cpu1.load(), 1u % GlobalHeap::NUM_ARENAS);
}

TEST(R02BTest, CrossCpuFreesRouteByTheirOwnSlabArena) {
    // Blocks exchanged between two pinned threads keep the slab-routed
    // pending protocol: every payload survives and the balance returns.
    if (std::thread::hardware_concurrency() < 2 || !FastAllocTestR02BUsesCpu())
        GTEST_SKIP() << "needs two CPUs with the per-CPU selection";
    fast_alloc_purge();
    const std::uint64_t live0 = fast_alloc_stats().current_live_bytes;
    constexpr std::size_t kRequest = 240;
    std::atomic<std::size_t> failures{0};
    // Producer on one CPU allocates; consumer on the other frees: every free
    // is cross-thread, so every block rides a pending queue.
    auto producer = [&](std::vector<void*>& out) {
        if (!PinThisThreadToCpu(0)) {
            failures = 1;
            return;
        }
        for (std::size_t i = 0; i < 256; ++i) {
            void* p = fast_malloc(kRequest);
            if (!p) {
                failures = 1;
                return;
            }
            std::memset(p, 0x66, 64);
            out.push_back(p);
        }
    };
    std::vector<void*> handoff;
    std::thread p0(producer, std::ref(handoff));
    p0.join();
    ASSERT_EQ(failures.load(), 0u);
    std::thread consumer([&] {
        if (!PinThisThreadToCpu(1)) {
            failures = 1;
            return;
        }
        for (void* p : handoff) {
            const unsigned char* c = static_cast<const unsigned char*>(p);
            for (std::size_t b = 0; b < 64; ++b)
                if (c[b] != 0x66) {
                    failures = 1;
                    return;
                }
            fast_free(p);
        }
    });
    consumer.join();
    ASSERT_EQ(failures.load(), 0u);
    fast_alloc_purge();
    EXPECT_EQ(fast_alloc_stats().current_live_bytes, live0);
}
#endif
