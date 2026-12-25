#pragma once
// ============================================================================
// Architecture experiments.
//
// Every experiment is opt-in at configure time and compiled out entirely
// otherwise:
//
//   -DFASTALLOC_EXPERIMENT_R01=ON  batched cross-thread returns with a byte
//                                  budget
//   -DFASTALLOC_EXPERIMENT_R02=ON  bounded transfer cache for hot classes and
//                                  adaptive refill targets
//   -DFASTALLOC_EXPERIMENT_R05=ON  time-based span-cache decay behind an
//                                  injectable clock
//   -DFASTALLOC_EXPERIMENT_R10=ON  coalesced span release and a dry-run decommit
//                                  hook
//   -DFASTALLOC_QUARANTINE=ON      bounded per-thread quarantine, diagnostic
//
// Each experiment reads one or two environment variables with the contract of
// FASTALLOC_PAGE_CACHE_MB: a fully-parsed integer inside the accepted range is
// honoured, anything else keeps the documented default. The values are read
// once per process; the test hooks in tests/test_hooks.h override them in
// process for deterministic tests.
// ============================================================================
#include "fast_alloc_config.h"

#include <atomic>
#include <cerrno>
#include <cstdint>
#include <cstdlib>

namespace FastAlloc::experiments {

// A fully-parsed integer of 'text' in [lo, hi]. Missing, empty, garbage,
// trailing characters, overflow or an out-of-range value yield 'fallback'.
// strtoull (not atol): overflow is reported, and the parse is 64-bit wide on
// Windows LLP64 as well.
template <class T> inline T EnvNumber(const char* text, T lo, T hi, T fallback) {
    static_assert(sizeof(T) <= sizeof(unsigned long long), "narrower than strtoull");
    if (text && *text) {
        char* end = nullptr;
        errno = 0;
        const unsigned long long v = std::strtoull(text, &end, 10);
        if (end && *end == '\0' && errno == 0 && v >= static_cast<unsigned long long>(lo) &&
            v <= static_cast<unsigned long long>(hi)) {
            return static_cast<T>(v);
        }
    }
    return fallback;
}

// ---------------------------------------------------------------------------
// R01: cross-thread return batching.
//
// FASTALLOC_R01_BATCH (1..64, default 32) is the largest number of blocks one
// pending-queue publication carries: a longer list is cut into batches, each
// one CAS ("one message"). FASTALLOC_R01_PENDING_KB (1..65536, default 64) is
// the byte budget of one (arena, class) pending queue: a publication that
// pushes the queue past it drains the queue on the publishing thread (under a
// try-lock; a busy class lock leaves the surplus for the next refill or purge,
// exactly as before).
// ---------------------------------------------------------------------------
constexpr std::uint32_t kR01DefaultBatch = 32;
constexpr std::uint32_t kR01MaxBatch = 64;
constexpr std::uint64_t kR01DefaultPendingKb = 64;

inline std::atomic<std::uint32_t>& R01BatchLimit() {
    static std::atomic<std::uint32_t> limit{EnvNumber(
        fast_getenv("FASTALLOC_R01_BATCH"), std::uint32_t(1), kR01MaxBatch, kR01DefaultBatch)};
    return limit;
}

inline std::atomic<std::uint64_t>& R01PendingByteBudget() {
    static std::atomic<std::uint64_t> budget{EnvNumber(fast_getenv("FASTALLOC_R01_PENDING_KB"),
                                                       std::uint64_t(1), std::uint64_t(64 * 1024),
                                                       kR01DefaultPendingKb) *
                                             1024};
    return budget;
}

// ---------------------------------------------------------------------------
// R01B: batch-by-destination-slab processing of returned-block lists.
//
// The default paths (ProcessBatchLocked / ProcessPendingListLocked) handle a
// popped or flushed list one block at a time: per block they read the slab
// header, test IsFull(), maybe move the slab between the full and partial
// lists, and test IsEmpty(). A TLS overflow-flush list is carved from a
// handful of refills, so most of its blocks belong to a handful of slabs.
// FASTALLOC_R01B_BUCKETS (2..16, default 8) run-buckets collect those groups
// in one validation walk; each group then pays the per-slab work (state
// transitions, list moves, empty-release check) once, and its blocks are
// processed back-to-back for locality.
// ---------------------------------------------------------------------------
constexpr std::uint32_t kR01BDefaultBuckets = 8;
constexpr std::uint32_t kR01BMaxBuckets = 16;

inline std::atomic<std::uint32_t>& R01BBuckets() {
    static std::atomic<std::uint32_t> buckets{EnvNumber(fast_getenv("FASTALLOC_R01B_BUCKETS"),
                                                        std::uint32_t(2), kR01BMaxBuckets,
                                                        kR01BDefaultBuckets)};
    return buckets;
}

// ---------------------------------------------------------------------------
// R03: page-local sharding of the global page bins.
//
// Every span park and every reuse takes one of MAX_CACHED_PAGES+1 bin locks;
// with many threads those locks serialize. FASTALLOC_R03_SHARDS (1..8,
// default 4) shards each bin: the shard of a span is its own first page
// number modulo the shard count, so spans of one region share a shard
// (locality) and unrelated regions spread over shards (contention).
// ---------------------------------------------------------------------------
constexpr std::uint32_t kR03DefaultShards = 4;
constexpr std::uint32_t kR03MaxShards = 8;

inline std::atomic<std::uint32_t>& R03ShardCount() {
    static std::atomic<std::uint32_t> shards{EnvNumber(
        fast_getenv("FASTALLOC_R03_SHARDS"), std::uint32_t(1), kR03MaxShards, kR03DefaultShards)};
    return shards;
}

// ---------------------------------------------------------------------------
// R02B: per-CPU arena selection.
//
// The default assigns every new thread cache the next arena round-robin
// (GetNextArena), so two threads pinned to one CPU can land in different
// arenas and ping-pong the arena's cache lines between cores. R02B selects
// the arena from the calling CPU when the platform exposes it (Linux/glibc
// sched_getcpu): arena = cpu % NUM_ARENAS. Threads of one CPU then share one
// arena. Every other platform keeps the round-robin default - the
// non-portable primitive is confined to one small function.
// ---------------------------------------------------------------------------

// ---------------------------------------------------------------------------
// R05: time-based span-cache decay.
//
// FASTALLOC_R05_DECAY_MS (1..3600000, default 10000) is the decay interval.
// A sweep releases the oldest floor(cached * elapsed / interval) spans of
// every bin (all of them once a full interval has elapsed); explicit purges
// keep releasing everything. An interval of 0 (test hook only) disables decay
// and keeps the bounded-caching behaviour.
// ---------------------------------------------------------------------------
constexpr std::uint64_t kR05DefaultDecayMs = 10000;
constexpr std::uint64_t kR05MaxDecayMs = 3600000;
constexpr std::uint64_t kR05DecaySweepDivisor = 4; // sweep cadence: interval / 4

inline std::atomic<std::uint64_t>& R05DecayIntervalNs() {
    static std::atomic<std::uint64_t> interval{EnvNumber(fast_getenv("FASTALLOC_R05_DECAY_MS"),
                                                         std::uint64_t(1), kR05MaxDecayMs,
                                                         kR05DefaultDecayMs) *
                                               1000000};
    return interval;
}

// ---------------------------------------------------------------------------
// R10: coalesced span release. FASTALLOC_R10_MERGE (0/1, default 1) selects
// whether adjacent pooled spans of one bin are released with one OS call.
// The dry-run hook (tests only) executes the identical merge logic without
// the OS call so syscall counts can be asserted.
// ---------------------------------------------------------------------------
inline std::atomic<bool>& R10MergeEnabled() {
    static std::atomic<bool> enabled{EnvNumber(fast_getenv("FASTALLOC_R10_MERGE"), std::uint64_t(0),
                                               std::uint64_t(1), std::uint64_t(1)) != 0};
    return enabled;
}

inline std::atomic<bool>& R10DryRun() {
    static std::atomic<bool> dry{false};
    return dry;
}

// ---------------------------------------------------------------------------
// R12: bounded per-thread quarantine (diagnostic).
//
// FASTALLOC_QUARANTINE_SLOTS (0..256, default 256) and
// FASTALLOC_QUARANTINE_KB (1..4096, default 64) bound the FIFO per thread by
// entries and by bytes. Both limits apply; the oldest entry makes room.
// ---------------------------------------------------------------------------
constexpr std::size_t kR12Capacity = 256;
constexpr std::uint64_t kR12DefaultSlots = 256;
constexpr std::uint64_t kR12DefaultBytes = 64 * 1024;

inline std::atomic<std::uint64_t>& R12SlotLimit() {
    static std::atomic<std::uint64_t> limit{EnvNumber(fast_getenv("FASTALLOC_QUARANTINE_SLOTS"),
                                                      std::uint64_t(0), std::uint64_t(kR12Capacity),
                                                      kR12DefaultSlots)};
    return limit;
}

inline std::atomic<std::uint64_t>& R12ByteLimit() {
    static std::atomic<std::uint64_t> limit{EnvNumber(fast_getenv("FASTALLOC_QUARANTINE_KB"),
                                                      std::uint64_t(1), std::uint64_t(4096),
                                                      std::uint64_t(64)) *
                                            1024};
    return limit;
}

} // namespace FastAlloc::experiments
