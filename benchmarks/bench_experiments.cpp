// ============================================================================
// bench_experiments: the architecture-experiment benchmark.
//
// Self-contained (no Google Benchmark dependency): one process, deterministic
// operation counts, JSON-line output, and an integrity check on every payload
// it hands out. It is built in EVERY configuration:
//
//   * default build             - measures the default paths (the baseline)
//   * each experiment build     - measures the same paths under the experiment
//
// benchmarks/experiments/run_experiments.py builds the configurations and
// compares the JSON. The scenarios map to the experiments of section 9 of the
// audit brief:
//
//   cross_thread      R01  cross-thread returns: P producers, one consumer
//   thread_churn      R01/R04  short-lived threads, deferred hand-off at exit
//   hot_class         R02  TLS overflow flush of a hot class
//   decay_retention   R05  cached bytes over a decay interval, next-burst cost
//   purge_syscalls    R10  release calls and spans of one purge
//   quarantine_cost   R12  per-free cost of the diagnostic quarantine
//   boundary_sweep    R09  sizes around class / page / span / chunk boundaries
//   flush_locality    R01B TLS overflow flush grouped by destination slab
//   page_bin_contention R03 large-span storm on the page bins
//   cpu_arena_locality R02B pinned-CPU workers sharing one arena
//
// Usage:
//   bench_experiments [--smoke | --quick | --full] [--json FILE] [--only NAME]
//
// --smoke runs every scenario at a tiny size, verifies every payload and
// prints EXPERIMENTS-OK (exit 0) - the CI gate through RequireCleanExit.
// Any payload mismatch exits 2 before the marker.
// ============================================================================
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <string>
#include <thread>
#include <vector>

#if defined(__linux__) && !defined(__SANITIZE_ADDRESS__)
#include <sys/resource.h>
#include <unistd.h>
#endif

#include "fast_alloc.h"
#include "fast_alloc_config.h"
#include "global_heap.h"
#include "os_memory.h"
#include "test_hooks.h"

namespace {

std::FILE* g_json = nullptr;
bool g_failed = false;

[[noreturn]] void Fail(const char* what) {
    std::fprintf(stderr, "bench_experiments: %s\n", what);
    if (g_json)
        std::fclose(g_json);
    std::exit(2);
}

std::int64_t NowNs() {
    const std::chrono::steady_clock::duration d =
        std::chrono::steady_clock::now().time_since_epoch();
    return std::chrono::duration_cast<std::chrono::nanoseconds>(d).count();
}

void Emit(const char* scenario, const char* metric, double value, const char* unit) {
    std::printf("%-17s %-30s %15.3f %s\n", scenario, metric, value, unit);
    if (g_json)
        std::fprintf(g_json,
                     "{\"scenario\":\"%s\",\"metric\":\"%s\",\"value\":%.6f,\"unit\":\"%s\"}\n",
                     scenario, metric, value, unit);
}

void EmitPerOp(const char* scenario, const char* metric, std::int64_t elapsed_ns, double ops) {
    Emit(scenario, metric, static_cast<double>(elapsed_ns) / ops, "ns/op");
}

// Resident set size in bytes (Linux; 0 elsewhere). A coarse figure, used for
// the boundary sweep's "how much did this size class cost me" column.
std::size_t RssBytes() {
#if defined(__linux__)
    FILE* f = std::fopen("/proc/self/statm", "r");
    if (!f)
        return 0;
    unsigned long pages = 0;
    unsigned long total = 0;
    const int n = std::fscanf(f, "%lu %lu", &total, &pages);
    std::fclose(f);
    if (n != 2)
        return 0;
    return pages * 4096;
#else
    return 0;
#endif
}

long MinorFaults() {
#if defined(__linux__) && !defined(__SANITIZE_ADDRESS__)
    rusage usage{};
    if (getrusage(RUSAGE_SELF, &usage) != 0)
        return 0;
    return usage.ru_minflt;
#else
    return 0;
#endif
}

void Verify(const unsigned char* p, std::size_t bytes, unsigned char tag, const char* where) {
    for (std::size_t i = 0; i < bytes; ++i) {
        if (p[i] != tag) {
            std::fprintf(stderr, "bench_experiments: payload mismatch at %s byte %zu\n", where, i);
            g_failed = true;
            return;
        }
    }
}

// A bounded SPSC ring of pointers (power-of-two capacity).
struct SpscRing {
    static constexpr std::size_t kCap = 4096;
    std::vector<void*> slots{std::vector<void*>(kCap, nullptr)};
    std::atomic<std::size_t> head{0}; // consumer index
    std::atomic<std::size_t> tail{0}; // producer index

    bool Push(void* p) {
        const std::size_t t = tail.load(std::memory_order_relaxed);
        if (t - head.load(std::memory_order_acquire) >= kCap)
            return false;
        slots[t & (kCap - 1)] = p;
        tail.store(t + 1, std::memory_order_release);
        return true;
    }
    void* Pop() {
        const std::size_t h = head.load(std::memory_order_relaxed);
        if (h == tail.load(std::memory_order_acquire))
            return nullptr;
        void* p = slots[h & (kCap - 1)];
        head.store(h + 1, std::memory_order_release);
        return p;
    }
};

// --------------------------------------------------------------------------
// cross_thread (R01): 'producers' threads allocate 64-byte blocks, tag them
// with their index and hand them to one consumer thread through their own
// rings; the consumer verifies and frees. Every free is cross-thread.
// --------------------------------------------------------------------------
void CrossThread(std::size_t producers, std::size_t blocks_each) {
    constexpr std::size_t kSize = 64;
    std::vector<SpscRing> rings(producers);
    std::atomic<std::size_t> consumed{0};
    std::atomic<bool> done{false};
    std::int64_t bad = 0;

    const std::uint64_t pushes0 = fast_alloc_stats().pending_queue_pushes;
    const std::int64_t t0 = NowNs();
    std::thread consumer([&] {
        while (true) {
            bool progressed = false;
            for (std::size_t r = 0; r < producers; ++r) {
                void* p = rings[r].Pop();
                if (!p)
                    continue;
                progressed = true;
                if (*static_cast<unsigned char*>(p) != static_cast<unsigned char>(r) ||
                    *(static_cast<unsigned char*>(p) + kSize - 1) != static_cast<unsigned char>(r))
                    ++bad;
                fast_free(p);
                consumed.fetch_add(1, std::memory_order_relaxed);
            }
            if (!progressed && done.load(std::memory_order_acquire))
                return;
            if (!progressed)
                std::this_thread::yield();
        }
    });
    std::vector<std::thread> workers;
    for (std::size_t r = 0; r < producers; ++r) {
        workers.emplace_back([&, r] {
            std::deque<void*> waiting; // blocks the ring could not take yet
            for (std::size_t i = 0; i < blocks_each; ++i) {
                void* p = fast_malloc(kSize);
                if (!p)
                    Fail("cross_thread: allocation failed");
                std::memset(p, static_cast<int>(r), kSize);
                waiting.push_back(p);
                while (!waiting.empty() && rings[r].Push(waiting.front()))
                    waiting.pop_front();
            }
            while (!waiting.empty()) {
                if (rings[r].Push(waiting.front()))
                    waiting.pop_front();
                else
                    std::this_thread::yield();
            }
        });
    }
    for (std::thread& w : workers)
        w.join();
    while (consumed.load() < producers * blocks_each)
        std::this_thread::yield();
    done.store(true, std::memory_order_release);
    consumer.join();
    const std::int64_t ns = NowNs() - t0;

    if (bad != 0)
        Fail("cross_thread: a payload crossed threads corrupted");
    const double ops = static_cast<double>(producers * blocks_each);
    EmitPerOp("cross_thread", "handoff", ns, ops);
    Emit("cross_thread", "producers", static_cast<double>(producers), "threads");
    Emit("cross_thread", "pending_pushes",
         static_cast<double>(fast_alloc_stats().pending_queue_pushes - pushes0), "count");
#if FASTALLOC_EXPERIMENT_R01_ENABLED
    Emit("cross_thread", "pending_bytes_high_water",
         static_cast<double>(FastAllocTestPendingBytesHighWater()), "bytes");
#endif
    fast_alloc_purge();
}

// --------------------------------------------------------------------------
// thread_churn (R01 / R04): 'threads' short-lived threads in sequence, each
// allocating and freeing 'blocks' 48-byte blocks and exiting; the deferred
// hand-off carries the bin surplus. The lifecycle cost is measured per thread.
// --------------------------------------------------------------------------
void ThreadChurn(std::size_t threads, std::size_t blocks) {
    const std::uint64_t pushes0 = fast_alloc_stats().pending_queue_pushes;
    const std::int64_t t0 = NowNs();
    for (std::size_t i = 0; i < threads; ++i) {
        std::thread t([blocks] {
            std::vector<void*> held;
            held.reserve(blocks);
            for (std::size_t b = 0; b < blocks; ++b) {
                void* p = fast_malloc(48);
                if (!p)
                    Fail("thread_churn: allocation failed");
                std::memset(p, 0x5C, 48);
                held.push_back(p);
            }
            for (void* p : held) {
                Verify(static_cast<const unsigned char*>(p), 48, 0x5C, "thread_churn");
                fast_free(p);
            }
        });
        t.join();
    }
    const std::int64_t ns = NowNs() - t0;
    EmitPerOp("thread_churn", "lifecycle", ns, static_cast<double>(threads));
    Emit("thread_churn", "pending_pushes",
         static_cast<double>(fast_alloc_stats().pending_queue_pushes - pushes0), "count");
    fast_alloc_purge();
}

// --------------------------------------------------------------------------
// hot_class (R02): one thread drives a hot class past its TLS limit again and
// again: the overflow flush returns half the bin, the refill brings it back.
// --------------------------------------------------------------------------
void HotClassOverflow(std::size_t rounds) {
    constexpr std::size_t kRequest = 64;
    const std::size_t cls = RequestToClass(kRequest);
    const std::size_t limit = CACHE_LIMITS[cls];
    std::vector<void*> blocks;
    blocks.reserve(limit + 64);
    const std::int64_t t0 = NowNs();
    std::size_t ops = 0;
    for (std::size_t r = 0; r < rounds; ++r) {
        for (std::size_t i = 0; i < limit + 64; ++i) {
            void* p = fast_malloc(kRequest);
            if (!p)
                Fail("hot_class: allocation failed");
            std::memset(p, 0x21, kRequest);
            blocks.push_back(p);
        }
        for (void* p : blocks) {
            Verify(static_cast<const unsigned char*>(p), kRequest, 0x21, "hot_class");
            fast_free(p);
        }
        blocks.clear();
        ops += (limit + 64) * 2;
    }
    const std::int64_t ns = NowNs() - t0;
    EmitPerOp("hot_class", "overflow_cycle", ns, static_cast<double>(ops));
#if FASTALLOC_EXPERIMENT_R02_ENABLED
    std::size_t parked = 0;
    for (std::uint32_t a = 0; a < GlobalHeap::NUM_ARENAS; ++a)
        parked += FastAllocTestTransferCount(a, cls);
    Emit("hot_class", "transfer_parked", static_cast<double>(parked), "blocks");
#endif
    fast_alloc_purge();
}

// --------------------------------------------------------------------------
// decay_retention (R05): a burst parks 8 MiB of large spans in the page
// cache; the cached bytes are sampled at fractions of the decay interval
// (manual clock under R05), then the next burst pays for what was released.
// --------------------------------------------------------------------------
void DecayRetention(std::size_t blocks) {
    constexpr std::size_t kRequest = 128 * 1024;
    auto burst = [&](unsigned char tag) {
        std::vector<void*> held;
        held.reserve(blocks);
        for (std::size_t i = 0; i < blocks; ++i) {
            void* p = fast_malloc(kRequest);
            if (!p)
                Fail("decay_retention: allocation failed");
            std::memset(p, tag, 4096);
            std::memset(static_cast<char*>(p) + kRequest - 4096, tag, 4096);
            held.push_back(p);
        }
        return held;
    };
    auto release = [&](std::vector<void*>& held, unsigned char tag) {
        for (void* p : held) {
            Verify(static_cast<const unsigned char*>(p), 4096, tag, "decay_retention/head");
            Verify(static_cast<const unsigned char*>(p) + kRequest - 4096, 4096, tag,
                   "decay_retention/tail");
            fast_free(p);
        }
    };

    fast_alloc_purge();
#if FASTALLOC_EXPERIMENT_R05_ENABLED
    FastAllocTestSetDecayIntervalMs(1000);
    const std::uint64_t interval = 1000000000ull;
    const std::uint64_t t0 = 1000000000000ull;
    FastAllocTestSetDecayClockNs(t0);
#endif
    std::vector<void*> first = burst(0x77);
    release(first, 0x77);
    fast_alloc_purge_thread_cache();
    Emit("decay_retention", "cached_after_burst",
         static_cast<double>(FastAllocTestPageCacheBytes()), "bytes");
#if FASTALLOC_EXPERIMENT_R05_ENABLED
    const double fractions[4] = {0.0, 0.25, 0.5, 1.0};
    const char* names[4] = {"cached_at_0", "cached_at_quarter", "cached_at_half", "cached_at_full"};
    std::size_t released_total = 0;
    for (int i = 0; i < 4; ++i) {
        FastAllocTestSetDecayClockNs(t0 + static_cast<std::uint64_t>(fractions[i] * interval));
        const std::size_t released = FastAllocTestDecaySweep();
        released_total += released;
        Emit("decay_retention", names[i], static_cast<double>(FastAllocTestPageCacheBytes()),
             "bytes");
    }
    Emit("decay_retention", "released_by_decay", static_cast<double>(released_total), "bytes");
    FastAllocTestClearDecayClock();
#else
    Emit("decay_retention", "cached_at_full", static_cast<double>(FastAllocTestPageCacheBytes()),
         "bytes");
    fast_alloc_purge();
#endif
    // The next burst: time to obtain the memory again and touch it.
    const long faults0 = MinorFaults();
    const std::int64_t t1 = NowNs();
    std::vector<void*> second = burst(0x31);
    const std::int64_t ns = NowNs() - t1;
    EmitPerOp("decay_retention", "next_burst", ns, static_cast<double>(blocks));
    Emit("decay_retention", "next_burst_minor_faults", static_cast<double>(MinorFaults() - faults0),
         "faults");
    release(second, 0x31);
    fast_alloc_purge_thread_cache();
    fast_alloc_purge();
#if FASTALLOC_EXPERIMENT_R05_ENABLED
    FastAllocTestSetDecayIntervalMs(10000);
#endif
}

// --------------------------------------------------------------------------
// purge_syscalls (R10): 16 x 256 blocks of one class carve 16-page slab spans
// back to back; the purge releases them. Reports the span count and, under
// R10, the release calls the merge produced.
// --------------------------------------------------------------------------
void PurgeSyscalls(std::size_t slabs) {
    constexpr std::size_t kRequest = 200;
    fast_alloc_purge();
    std::vector<void*> blocks;
    blocks.reserve(slabs * 256);
    for (std::size_t i = 0; i < slabs * 256; ++i) {
        void* p = fast_malloc(kRequest);
        if (!p)
            Fail("purge_syscalls: allocation failed");
        std::memset(p, 0x44, kRequest);
        blocks.push_back(p);
    }
    for (void* p : blocks) {
        Verify(static_cast<const unsigned char*>(p), kRequest, 0x44, "purge_syscalls");
        fast_free(p);
    }
    fast_alloc_purge_thread_cache();
#if FASTALLOC_EXPERIMENT_R02_ENABLED
    // The hot class parks its flushed blocks in the transfer caches: their
    // slabs do not empty until those return, so count every span.
    FastAllocTestDrainTransferCaches();
#endif
    const std::size_t cached = FastAllocTestPageCacheBytes();
    Emit("purge_syscalls", "cached_spans", static_cast<double>(cached / (16 * 4096)), "spans");
#if FASTALLOC_EXPERIMENT_R10_ENABLED
    FastAllocTestResetDecommitCounters();
    fast_alloc_purge();
    const std::uint64_t calls = FastAllocTestDecommitCalls();
    const std::uint64_t spans = FastAllocTestDecommitSpans();
    Emit("purge_syscalls", "release_calls", static_cast<double>(calls), "calls");
    Emit("purge_syscalls", "spans_released", static_cast<double>(spans), "spans");
    Emit("purge_syscalls", "spans_per_call",
         calls ? static_cast<double>(spans) / static_cast<double>(calls) : 0.0, "spans/call");
#else
    fast_alloc_purge();
    Emit("purge_syscalls", "released_bytes", static_cast<double>(cached), "bytes");
#endif
}

// --------------------------------------------------------------------------
// quarantine_cost (R12): one thread allocates and frees 64-byte blocks; the
// quarantine adds a poison fill per free and delays reuse.
// --------------------------------------------------------------------------
void QuarantineCost(std::size_t ops) {
    constexpr std::size_t kRequest = 64;
    const std::int64_t t0 = NowNs();
    for (std::size_t i = 0; i < ops; ++i) {
        void* p = fast_malloc(kRequest);
        if (!p)
            Fail("quarantine_cost: allocation failed");
        std::memset(p, 0x19, kRequest);
        Verify(static_cast<const unsigned char*>(p), kRequest, 0x19, "quarantine_cost");
        fast_free(p);
    }
    const std::int64_t ns = NowNs() - t0;
    EmitPerOp("quarantine_cost", "alloc_free", ns, static_cast<double>(ops) * 2.0);
#if FASTALLOC_QUARANTINE_ACTIVE
    Emit("quarantine_cost", "quarantine_slots", static_cast<double>(FastAllocTestQuarantineSlots()),
         "entries");
#endif
    fast_alloc_purge_thread_cache();
}

// --------------------------------------------------------------------------
// boundary_sweep (R09): requests around size-class, page, 2-MiB span and
// 4-MiB chunk boundaries. Reports cost, the class the request rounds to (the
// internal waste), whether the span is pool-backed and the page traffic.
// --------------------------------------------------------------------------
void BoundarySweep(std::size_t small_iters, std::size_t large_iters) {
    struct Size {
        std::size_t bytes;
        const char* label;
    };
    const std::size_t kMiB = 1024 * 1024;
    const Size sizes[] = {
        {15, "16-class-minus-1"},        {16, "16-class"},    {17, "16-class-plus-1"},
        {8175, "max-small-minus-1"},     {8176, "max-small"}, {8177, "max-small-plus-1"},
        {4095, "page-minus-1"},          {4096, "page"},      {4097, "page-plus-1"},
        {8191, "8k-class-minus-1"},      {8192, "8k-class"},  {8193, "8k-class-plus-1"},
        {2 * kMiB - 1, "span-minus-1"},  {2 * kMiB, "span"},  {2 * kMiB + 1, "span-plus-1"},
        {4 * kMiB - 1, "chunk-minus-1"}, {4 * kMiB, "chunk"}, {4 * kMiB + 1, "chunk-plus-1"},
    };
    fast_alloc_purge();
    for (const Size& s : sizes) {
        const bool small = s.bytes <= MaxSmallRequest();
        const std::size_t iters = small ? small_iters : large_iters;
        void* probe = fast_malloc(s.bytes);
        if (!probe)
            Fail("boundary_sweep: allocation failed");
        const bool pooled = OSMemory::IsPoolBacked(probe);
        fast_free(probe);
        fast_alloc_purge_thread_cache();
        const std::size_t os0 = fast_alloc_stats().os_alloc_calls;
        const std::size_t rss0 = RssBytes();
        const std::int64_t t0 = NowNs();
        std::vector<void*> held;
        for (std::size_t i = 0; i < iters; ++i) {
            void* p = fast_malloc(s.bytes);
            if (!p)
                Fail("boundary_sweep: allocation failed");
            static_cast<unsigned char*>(p)[0] = 0x7E;
            static_cast<unsigned char*>(p)[s.bytes - 1] = 0x7D;
            held.push_back(p);
            if (held.size() >= 256) {
                for (void* q : held) {
                    if (static_cast<unsigned char*>(q)[0] != 0x7E ||
                        static_cast<unsigned char*>(q)[s.bytes - 1] != 0x7D)
                        Fail("boundary_sweep: payload mismatch");
                    fast_free(q);
                }
                held.clear();
            }
        }
        for (void* q : held)
            fast_free(q);
        const std::int64_t ns = NowNs() - t0;
        EmitPerOp("boundary_sweep", s.label, ns, static_cast<double>(iters));
        // Rounding waste beyond the request: the class slack (small requests)
        // or the page rounding (large ones, header included in both).
        const double waste =
            small ? static_cast<double>(ClassIndexToSize(RequestToClass(s.bytes)) - USER_OFFSET) -
                        static_cast<double>(s.bytes)
                  : static_cast<double>(((s.bytes + USER_OFFSET + 4095) & ~std::size_t(4095)) -
                                        (s.bytes + USER_OFFSET));
        Emit("boundary_sweep", (std::string("waste_") + s.label).c_str(), waste, "bytes");
        Emit("boundary_sweep", (std::string("pooled_") + s.label).c_str(), pooled ? 1.0 : 0.0,
             "bool");
        Emit("boundary_sweep", (std::string("spans_") + s.label).c_str(),
             static_cast<double>(fast_alloc_stats().os_alloc_calls - os0), "spans");
        Emit("boundary_sweep", (std::string("rss_") + s.label).c_str(),
             static_cast<double>(static_cast<std::ptrdiff_t>(RssBytes()) -
                                 static_cast<std::ptrdiff_t>(rss0)),
             "bytes");
        fast_alloc_purge_thread_cache();
    }
    fast_alloc_purge();
}

// --------------------------------------------------------------------------
// flush_locality (R01B): one thread drives a hot class through its TLS
// overflow flush repeatedly (alloc a bin's worth plus a surplus, free all).
// The measured cycle is the flush path that R01B groups by destination
// slab; the grouping ratio (blocks per group) tells how effective the
// bucketing was. Default build: the same cycle as the baseline.
// --------------------------------------------------------------------------
void FlushLocality(std::size_t rounds) {
    constexpr std::size_t kRequest = 96;
    const std::size_t cls = RequestToClass(kRequest);
    const std::size_t limit = CACHE_LIMITS[cls];
    std::vector<void*> blocks;
    blocks.reserve(limit + 64);
#if FASTALLOC_EXPERIMENT_R01B_ENABLED
    const std::uint64_t blocks0 = FastAllocTestR01BGroupedBlocks();
    const std::uint64_t groups0 = FastAllocTestR01BGroups();
#endif
    const std::int64_t t0 = NowNs();
    std::size_t ops = 0;
    for (std::size_t r = 0; r < rounds; ++r) {
        for (std::size_t i = 0; i < limit + 64; ++i) {
            void* p = fast_malloc(kRequest);
            if (!p)
                Fail("flush_locality: allocation failed");
            std::memset(p, 0x71, kRequest);
            blocks.push_back(p);
        }
        for (void* p : blocks) {
            Verify(static_cast<const unsigned char*>(p), kRequest, 0x71, "flush_locality");
            fast_free(p);
        }
        blocks.clear();
        ops += (limit + 64) * 2;
    }
    const std::int64_t ns = NowNs() - t0;
    EmitPerOp("flush_locality", "flush_cycle", ns, static_cast<double>(ops));
#if FASTALLOC_EXPERIMENT_R01B_ENABLED
    const std::uint64_t grouped = FastAllocTestR01BGroupedBlocks() - blocks0;
    const std::uint64_t groups = FastAllocTestR01BGroups() - groups0;
    if (groups > 0)
        Emit("flush_locality", "blocks_per_group",
             static_cast<double>(grouped) / static_cast<double>(groups), "blocks");
    Emit("flush_locality", "grouped_blocks", static_cast<double>(grouped), "blocks");
#endif
    fast_alloc_purge();
}

// --------------------------------------------------------------------------
// page_bin_contention (R03): 'threads' workers allocate and free large spans
// in a tight loop; every park and every reuse takes one page-bin lock. R03
// spreads that traffic over FASTALLOC_R03_SHARDS shards of one bin. The
// payload of every span is verified on each reuse.
// --------------------------------------------------------------------------
void PageBinContention(std::size_t iters) {
    const std::size_t threads = iters >= 24 ? 4 : 2; // smoke stays small
    const std::size_t per_thread = iters * 4;
    std::atomic<std::size_t> failures{0};
    auto worker = [&](int id) {
        const unsigned char fill = static_cast<unsigned char>(0x90 + id);
        for (std::size_t i = 0; i < per_thread; ++i) {
            void* p = fast_malloc(96 * 1024); // 25-page spans: pool-backed
            if (!p) {
                ++failures;
                return;
            }
            std::memset(p, fill, 4096);
            Verify(static_cast<const unsigned char*>(p), 4096, fill, "page_bin_contention");
            fast_free(p);
        }
    };
    std::vector<std::thread> workers;
    const std::int64_t t0 = NowNs();
    for (int id = 0; id < static_cast<int>(threads); ++id)
        workers.emplace_back(worker, id);
    for (auto& w : workers)
        w.join();
    const std::int64_t ns = NowNs() - t0;
    if (failures.load() != 0)
        Fail("page_bin_contention: a worker lost a payload");
    EmitPerOp("page_bin_contention", "span_cycle", ns, static_cast<double>(threads * per_thread));
#if FASTALLOC_EXPERIMENT_R03_ENABLED
    // Spread of one bin over the shards, measured while the workers just
    // parked their spans: how many shards carry the load.
    std::size_t shards_used = 0;
    for (std::size_t sh = 0; sh < FastAllocTestPageBinShards(); ++sh)
        if (FastAllocTestShardSpanCount(25, sh) > 0)
            ++shards_used;
    Emit("page_bin_contention", "shards_used", static_cast<double>(shards_used), "shards");
#endif
    fast_alloc_purge();
}

// --------------------------------------------------------------------------
// cpu_arena_locality (R02B): workers pinned to distinct CPUs churn one hot
// class; with the per-CPU selection every worker of one CPU shares an arena.
// On platforms without the pinning primitive the workers run unpinned (the
// throughput is still comparable; the arena report is what differs).
// --------------------------------------------------------------------------
#if defined(__linux__) && defined(__GLIBC__) && !defined(FASTALLOC_BENCH_NO_PIN)
#define FASTALLOC_BENCH_CAN_PIN 1
#endif
void CpuArenaLocality(std::size_t rounds) {
    const std::size_t threads = std::min<std::size_t>(4, std::thread::hardware_concurrency());
    const std::size_t per_thread = rounds * 200;
    std::atomic<std::size_t> failures{0};
    std::atomic<std::size_t> pinned{0};
    auto worker = [&](int id) {
#ifdef FASTALLOC_BENCH_CAN_PIN
        {
            cpu_set_t set;
            CPU_ZERO(&set);
            CPU_SET(id, &set);
            if (pthread_setaffinity_np(pthread_self(), sizeof(set), &set) == 0)
                ++pinned;
        }
#endif
        const unsigned char fill = static_cast<unsigned char>(0xB0 + id);
        std::vector<void*> held;
        held.reserve(64);
        for (std::size_t i = 0; i < per_thread; ++i) {
            void* p = fast_malloc(72);
            if (!p) {
                ++failures;
                return;
            }
            std::memset(p, fill, 72);
            held.push_back(p);
            if (held.size() == 64) {
                for (void* q : held) {
                    Verify(static_cast<const unsigned char*>(q), 72, fill, "cpu_arena_locality");
                    fast_free(q);
                }
                held.clear();
            }
        }
        for (void* q : held)
            fast_free(q);
    };
    std::vector<std::thread> workers;
    const std::int64_t t0 = NowNs();
    for (int id = 0; id < static_cast<int>(threads); ++id)
        workers.emplace_back(worker, id);
    for (auto& w : workers)
        w.join();
    const std::int64_t ns = NowNs() - t0;
    if (failures.load() != 0)
        Fail("cpu_arena_locality: a worker lost a payload");
    EmitPerOp("cpu_arena_locality", "churn_op", ns, static_cast<double>(threads * per_thread));
    Emit("cpu_arena_locality", "pinned_workers", static_cast<double>(pinned.load()), "threads");
#if FASTALLOC_EXPERIMENT_R02B_ENABLED
    // Distinct arenas seen by the (up to four) workers: with the per-CPU
    // selection on a two-CPU runner this is 2, not 4.
    Emit("cpu_arena_locality", "arena_selection", FastAllocTestR02BUsesCpu() ? 1.0 : 0.0, "bool");
#endif
    fast_alloc_purge();
}

struct Options {
    std::size_t scale = 1; // 0 = smoke, 1 = quick, 2 = full
    const char* json = nullptr;
    std::string only;
};

Options Parse(int argc, char** argv) {
    Options o;
    for (int i = 1; i < argc; ++i) {
        const std::string a = argv[i];
        if (a == "--smoke")
            o.scale = 0;
        else if (a == "--quick")
            o.scale = 1;
        else if (a == "--full")
            o.scale = 2;
        else if (a == "--json" && i + 1 < argc)
            o.json = argv[++i];
        else if (a == "--only" && i + 1 < argc)
            o.only = argv[++i];
        else
            Fail("unknown option (use --smoke | --quick | --full [--json FILE] [--only NAME])");
    }
    return o;
}

bool Wanted(const Options& o, const char* name) {
    return o.only.empty() || o.only == name;
}

} // namespace

int main(int argc, char** argv) {
    const Options opts = Parse(argc, argv);
    if (opts.json) {
        g_json = std::fopen(opts.json, "w");
        if (!g_json)
            Fail("cannot open the JSON output file");
    }
    Emit("config", "build",
         static_cast<double>(0
#if FASTALLOC_EXPERIMENT_R01_ENABLED
                             + 1
#endif
#if FASTALLOC_EXPERIMENT_R02_ENABLED
                             + 2
#endif
#if FASTALLOC_EXPERIMENT_R05_ENABLED
                             + 4
#endif
#if FASTALLOC_EXPERIMENT_R10_ENABLED
                             + 8
#endif
#if FASTALLOC_QUARANTINE_ACTIVE
                             + 16
#endif
#if FASTALLOC_EXPERIMENT_R01B_ENABLED
                             + 32
#endif
#if FASTALLOC_EXPERIMENT_R03_ENABLED
                             + 64
#endif
#if FASTALLOC_EXPERIMENT_R02B_ENABLED
                             + 128
#endif
                             ),
         "mask");
    // Scale: smoke = tiny, quick = default, full = larger.
    const std::size_t s = opts.scale == 0 ? 0 : opts.scale;
    const std::size_t producers =
        s == 0 ? 1 : (s == 1 ? 1 : 2); // one producer: the hand-off cost, not a scheduling race
    const std::size_t cross_blocks = s == 0 ? 4000 : (s == 1 ? 200000 : 600000);
    const std::size_t churn_threads = s == 0 ? 16 : (s == 1 ? 400 : 1200);
    const std::size_t churn_blocks = s == 0 ? 8 : 32;
    const std::size_t hot_rounds = s == 0 ? 2 : (s == 1 ? 30 : 90);
    const std::size_t decay_blocks = s == 0 ? 16 : (s == 1 ? 64 : 256);
    const std::size_t purge_slabs = s == 0 ? 4 : (s == 1 ? 16 : 32);
    const std::size_t quarantine_ops = s == 0 ? 20000 : (s == 1 ? 300000 : 1000000);
    const std::size_t small_iters = s == 0 ? 2000 : (s == 1 ? 40000 : 120000);
    const std::size_t large_iters = s == 0 ? 4 : (s == 1 ? 24 : 48);

    if (Wanted(opts, "cross_thread"))
        CrossThread(producers, cross_blocks);
    if (Wanted(opts, "thread_churn"))
        ThreadChurn(churn_threads, churn_blocks);
    if (Wanted(opts, "hot_class"))
        HotClassOverflow(hot_rounds);
    if (Wanted(opts, "decay_retention"))
        DecayRetention(decay_blocks);
    if (Wanted(opts, "purge_syscalls"))
        PurgeSyscalls(purge_slabs);
    if (Wanted(opts, "quarantine_cost"))
        QuarantineCost(quarantine_ops);
    if (Wanted(opts, "boundary_sweep"))
        BoundarySweep(small_iters, large_iters);
    if (Wanted(opts, "flush_locality"))
        FlushLocality(hot_rounds);
    if (Wanted(opts, "page_bin_contention"))
        PageBinContention(large_iters);
    if (Wanted(opts, "cpu_arena_locality"))
        CpuArenaLocality(hot_rounds);

    if (g_json)
        std::fclose(g_json);
    if (g_failed)
        Fail("a scenario reported a corrupted payload");
    std::printf("EXPERIMENTS-OK\n");
    return 0;
}
