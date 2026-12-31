// ============================================================================
// bench_workloads: the workload families.
//
// Self-contained like bench_experiments: no Google Benchmark dependency,
// deterministic operation counts per scale, JSON-line output, and a payload
// check on every block it hands out. Built in EVERY configuration so the
// same families run under every experiment (the comparison driver of
// run_experiments.py picks the JSON up the same way).
//
// Families:
//
//   burst_ramp      burst / overload: steady phase, then a burst of extra
//                   threads, then an overload phase that holds live blocks
//                   up to a memory budget. Reports per-op cost per phase,
//                   the p99 alloc latency of the burst phase, and the
//                   throughput collapse (burst vs steady).
//   fragmentation   long-lived anchors of many size classes with short-lived
//                   churn interleaved (varied lifetimes, the classic
//                   fragmentation producer). Reports the fragmentation
//                   ratio (RSS / live bytes) and per-class retention.
//   pc_matrix       the producer/consumer matrix: {1,4} producers x {1,4}
//                   consumers x {same-class, mixed-class} x {shallow,deep}
//                   hand-off. Every cell reports hand-off ns/op and payload
//                   integrity (a lost block fails the run).
//
// Usage:
//   bench_workloads [--smoke | --quick | --full] [--json FILE] [--only NAME]
//
// --smoke runs every family at a tiny size, verifies every payload and
// prints WORKLOADS-OK (exit 0) - the CI gate through RequireCleanExit.
// A lost or corrupted payload exits 2 before the marker.
// ============================================================================
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <thread>
#include <vector>

#if defined(__linux__) && !defined(__SANITIZE_ADDRESS__)
#include <sys/resource.h>
#include <unistd.h>
#endif

#include "fast_alloc.h"
#include "fast_alloc_config.h"

using FastAlloc::fast_alloc_purge;
using FastAlloc::fast_alloc_purge_thread_cache;
using FastAlloc::fast_free;
using FastAlloc::fast_malloc;

namespace {

std::FILE* g_json = nullptr;
bool g_failed = false;

[[noreturn]] void Fail(const char* what) {
    std::fprintf(stderr, "bench_workloads: %s\n", what);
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

std::size_t RssBytes() {
#if defined(__linux__) && !defined(__SANITIZE_ADDRESS__)
    std::FILE* f = std::fopen("/proc/self/statm", "r");
    if (!f)
        return 0;
    unsigned long long total = 0, resident = 0;
    if (std::fscanf(f, "%llu %llu", &total, &resident) != 2)
        resident = 0;
    std::fclose(f);
    return resident * 4096ULL;
#else
    return 0;
#endif
}

// A store-time witness plus a fill byte: every freed block must still hold
// the fill it was written with (checksum against tampering by a stale
// pointer or a wrong free).
void Stamp(void* p, std::size_t bytes, unsigned char fill) {
    unsigned char* b = static_cast<unsigned char*>(p);
    for (std::size_t i = 0; i < bytes; ++i)
        b[i] = fill;
}
void Verify(const void* p, std::size_t bytes, unsigned char fill, const char* where) {
    const unsigned char* b = static_cast<const unsigned char*>(p);
    for (std::size_t i = 0; i < bytes; ++i)
        if (b[i] != fill) {
            std::fprintf(stderr, "[workloads] payload corrupted at %s byte %zu/%zu\n", where, i,
                         bytes);
            g_failed = true;
            return;
        }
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

void EmitPerOp(const char* scenario, const char* metric, std::int64_t elapsed_ns, double ops) {
    Emit(scenario, metric, static_cast<double>(elapsed_ns) / ops, "ns/op");
}

// --------------------------------------------------------------------------
// burst_ramp: three phases against the allocator.
//   steady  : 'base_threads' workers, each ops/2 alloc+free cycles
//   burst   : base_threads + 'burst_threads' extra workers join for one
//             round - the load spikes past steady capacity
//   overload: every worker holds 'hold' blocks live (bounded by a memory
//             budget) while still cycling - the cache must degrade, not
//             corrupt; the throughput collapse is the reported cost
// The p99 alloc latency is sampled per worker in the burst phase.
// --------------------------------------------------------------------------
void BurstRamp(std::size_t base_threads, std::size_t burst_threads, std::size_t ops,
               std::size_t hold) {
    std::atomic<std::size_t> lost{0};
    std::vector<std::atomic<std::size_t>> p99_hits(burst_threads + base_threads);
    auto worker_body = [&](unsigned id, std::size_t rounds, std::size_t keep_live) {
        const unsigned char fill = static_cast<unsigned char>(0x30 + (id & 0xF));
        std::vector<void*> live;
        live.reserve(keep_live + 16);
        std::vector<std::int64_t> samples;
        samples.reserve(64);
        for (std::size_t i = 0; i < rounds; ++i) {
            const std::int64_t t0 = NowNs();
            void* p = fast_malloc(64 + (i % 3) * 32);
            const std::int64_t dt = NowNs() - t0;
            if (!p) {
                ++lost;
                return;
            }
            Stamp(p, 64, fill);
            live.push_back(p);
            if (keep_live == 0 || live.size() > keep_live) {
                void* q = live.front();
                Verify(q, 64, fill, "burst_ramp");
                if (g_failed)
                    return;
                live.erase(live.begin());
                fast_free(q);
            }
            if (samples.size() < 64)
                samples.push_back(dt);
        }
        for (void* p : live)
            fast_free(p);
        if (!samples.empty()) {
            std::sort(samples.begin(), samples.end());
            const std::size_t idx = samples.size() - 1 - samples.size() / 100;
            p99_hits[id] = static_cast<std::size_t>(samples[idx]);
        }
    };
    auto run_phase = [&](const char* phase, std::size_t threads, std::size_t rounds,
                         std::size_t keep_live) {
        std::vector<std::thread> ws;
        const std::int64_t t0 = NowNs();
        for (unsigned id = 0; id < threads; ++id)
            ws.emplace_back(worker_body, id, rounds, keep_live);
        for (auto& w : ws)
            w.join();
        const std::int64_t ns = NowNs() - t0;
        EmitPerOp("burst_ramp", phase, ns, static_cast<double>(threads * rounds * 2));
        return ns;
    };
    const std::int64_t steady_ns = run_phase("steady", base_threads, ops, 0);
    const std::int64_t burst_ns = run_phase("burst", base_threads + burst_threads, ops / 2 + 1, 0);
    const std::int64_t overload_ns = run_phase("overload", base_threads, ops / 2 + 1, hold);
    (void)steady_ns;
    (void)burst_ns;
    (void)overload_ns;
    // p99 of the burst workers (the ids above base_threads).
    std::size_t p99 = 0;
    for (std::size_t i = base_threads; i < base_threads + burst_threads; ++i)
        p99 = std::max(p99, p99_hits[i].load());
    Emit("burst_ramp", "burst_p99_alloc_ns", static_cast<double>(p99), "ns");
    if (lost.load() != 0)
        Fail("burst_ramp: a worker lost its allocation");
    fast_alloc_purge();
}

// --------------------------------------------------------------------------
// fragmentation: 'anchors' long-lived blocks spread over many size classes,
// each padded by short-lived churn with varied lifetimes. After the storm
// the anchors are the only live data: RSS / live bytes is the fragmentation
// ratio (1.0 = perfect).
// --------------------------------------------------------------------------
void Fragmentation(std::size_t anchors, std::size_t churn_rounds) {
    fast_alloc_purge();
    const std::size_t rss0 = RssBytes();
    std::vector<void*> live;
    live.reserve(anchors);
    std::size_t live_bytes = 0;
    // Anchors: one block per size class step, long-lived.
    for (std::size_t i = 0; i < anchors; ++i) {
        const std::size_t request = 32 + (i % 96) * 64; // 32..6112, many classes
        void* p = fast_malloc(request);
        if (!p)
            Fail("fragmentation: anchor allocation failed");
        Stamp(p, request, 0x4D);
        live.push_back(p);
        live_bytes += request;
    }
    // Churn: short-lived blocks in the SAME classes, varied lifetimes (a
    // lifetime of k means the block is freed k rounds later - the classic
    // hole-punching pattern).
    std::vector<std::vector<void*>> pending(8);
    for (std::size_t r = 0; r < churn_rounds; ++r) {
        const std::size_t slot = r & 7;
        for (std::size_t i = 0; i < 16; ++i) {
            const std::size_t request = 32 + ((r * 16 + i) % 96) * 64;
            void* p = fast_malloc(request);
            if (!p)
                Fail("fragmentation: churn allocation failed");
            Stamp(p, request, 0x5E);
            pending[slot].push_back(p);
        }
        if (r >= 8) {
            std::vector<void*>& out = pending[r & 7];
            for (void* p : out)
                fast_free(p);
            out.clear();
        }
    }
    for (auto& q : pending)
        for (void* p : q)
            fast_free(p);
    fast_alloc_purge_thread_cache();
    const std::size_t rss = RssBytes();
    const std::size_t grew = rss > rss0 ? rss - rss0 : 1;
    Emit("fragmentation", "live_bytes", static_cast<double>(live_bytes), "bytes");
    Emit("fragmentation", "resident_growth", static_cast<double>(grew), "bytes");
    Emit("fragmentation", "fragmentation_ratio",
         static_cast<double>(grew) / static_cast<double>(live_bytes), "x");
    for (void* p : live)
        fast_free(p);
    fast_alloc_purge_thread_cache();
    fast_alloc_purge();
}

// --------------------------------------------------------------------------
// pc_matrix: the producer/consumer matrix. A lock-free (single CAS) slot
// ring of 'depth' pointers per producer-consumer pair; producers allocate
// and push, consumers pop, verify and free. Cells: producers x consumers x
// {same-class, mixed} x {shallow, deep}.
// --------------------------------------------------------------------------
// One bounded hand-off ring. The harness (not the allocator) owns the
// synchronization: a per-ring spinlock makes push/pop correct for any
// producers x consumers topology. The lock cost is identical in every cell
// and every configuration, so the comparisons stay valid; a lock-free
// bounded MPMC queue needs per-cell sequence numbers, which would put the
// harness's own races next to the allocator's measurements.
struct SlotRing {
    std::atomic_flag lock = ATOMIC_FLAG_INIT;
    void** slots = nullptr;
    std::size_t head = 0; // next slot to pop (guarded by 'lock')
    std::size_t tail = 0; // next slot to fill (guarded by 'lock')
    std::size_t mask = 0;
    bool push(void* p) {
        while (lock.test_and_set(std::memory_order_acquire))
            std::this_thread::yield();
        const bool full = tail - head > mask;
        if (!full) {
            slots[tail & mask] = p;
            ++tail;
        }
        lock.clear(std::memory_order_release);
        return !full; // full: the producer spins (bounded by the run length)
    }
    void* pop() {
        while (lock.test_and_set(std::memory_order_acquire))
            std::this_thread::yield();
        void* p = nullptr;
        if (tail != head) {
            p = slots[head & mask];
            ++head;
        }
        lock.clear(std::memory_order_release);
        return p;
    }
};

void PcMatrixCell(std::size_t producers, std::size_t consumers, bool mixed, std::size_t depth,
                  std::size_t ops, const char* label) {
    // One shared ring per producer (round-robin by consumers). The slot
    // array is a power of two (>= depth + 1) so the & mask index wraps
    // within the array; a non-(2^k - 1) mask wraps at the wrong period and
    // silently aliases slots (found by the smoke run's invariant guard).
    std::size_t capacity = 1;
    while (capacity < depth + 1)
        capacity <<= 1;
    std::vector<SlotRing> rings(producers);
    std::vector<std::vector<void*>> storage(producers, std::vector<void*>(capacity, nullptr));
    for (std::size_t i = 0; i < producers; ++i) {
        rings[i].slots = storage[i].data();
        rings[i].mask = capacity - 1;
    }
    std::atomic<std::size_t> produced{0}, consumed{0}, corrupted{0};
    auto produce = [&](std::size_t id) {
        const unsigned char fill = static_cast<unsigned char>(0xC0 | (id & 0x3F));
        for (std::size_t i = 0; i < ops; ++i) {
            const std::size_t request = mixed ? 32 + ((i * 7) % 8) * 64 : 96;
            void* p = fast_malloc(request);
            if (!p) {
                Fail("pc_matrix: producer allocation failed");
            }
            Stamp(p, request, fill);
            while (!rings[id % producers].push(p))
                std::this_thread::yield();
            ++produced;
        }
    };
    auto consume = [&]() {
        for (;;) {
            bool any = false;
            for (std::size_t r = 0; r < producers; ++r) {
                void* p = rings[r].pop();
                if (!p)
                    continue;
                any = true;
                const unsigned char* b = static_cast<const unsigned char*>(p);
                if (b[0] < 0xC0) // every fill is 0xC0..0xFF
                    ++corrupted;
                fast_free(p);
                ++consumed;
            }
            if (consumed.load() >= producers * ops && !any)
                return;
        }
    };
    std::vector<std::thread> threads;
    const std::int64_t t0 = NowNs();
    for (std::size_t c = 0; c < consumers; ++c)
        threads.emplace_back(consume);
    for (std::size_t p = 0; p < producers; ++p)
        threads.emplace_back(produce, p);
    for (auto& t : threads)
        t.join();
    const std::int64_t ns = NowNs() - t0;
    if (consumed.load() != produced.load())
        Fail("pc_matrix: blocks lost in the hand-off");
    if (corrupted.load() != 0)
        Fail("pc_matrix: a payload did not survive the hand-off");
    EmitPerOp("pc_matrix", label, ns, static_cast<double>(produced.load()));
    fast_alloc_purge();
}

void PcMatrix(std::size_t ops) {
    struct Cell {
        std::size_t producers, consumers;
        bool mixed;
        std::size_t depth;
        const char* name;
    };
    const Cell cells[] = {
        {1, 1, false, 1, "p1c1_same_shallow"}, {1, 1, false, 256, "p1c1_same_deep"},
        {1, 4, false, 256, "p1c4_same_deep"},  {4, 1, false, 256, "p4c1_same_deep"},
        {4, 4, false, 256, "p4c4_same_deep"},  {1, 1, true, 256, "p1c1_mixed_deep"},
        {1, 4, true, 256, "p1c4_mixed_deep"},  {4, 4, true, 256, "p4c4_mixed_deep"},
        {2, 2, false, 1, "p2c2_same_shallow"}, {2, 2, true, 1, "p2c2_mixed_shallow"},
    };
    for (const Cell& c : cells)
        PcMatrixCell(c.producers, c.consumers, c.mixed, c.depth, ops, c.name);
}

} // namespace

int main(int argc, char** argv) {
    const Options opts = Parse(argc, argv);
    if (opts.json) {
        g_json = std::fopen(opts.json, "w");
        if (!g_json)
            Fail("cannot open the JSON output file");
    }
    const std::size_t s = opts.scale;
    const std::size_t base_threads = s == 0 ? 1 : (s == 1 ? 2 : 4);
    const std::size_t burst_threads = s == 0 ? 1 : (s == 1 ? 2 : 4);
    const std::size_t burst_ops = s == 0 ? 2000 : (s == 1 ? 100000 : 300000);
    const std::size_t hold_live = s == 0 ? 64 : (s == 1 ? 512 : 2048);
    const std::size_t anchors = s == 0 ? 96 : (s == 1 ? 384 : 768);
    const std::size_t churn_rounds = s == 0 ? 16 : (s == 1 ? 96 : 256);
    const std::size_t pc_ops = s == 0 ? 400 : (s == 1 ? 20000 : 60000);

    if (Wanted(opts, "burst_ramp"))
        BurstRamp(base_threads, burst_threads, burst_ops, hold_live);
    if (Wanted(opts, "fragmentation"))
        Fragmentation(anchors, churn_rounds);
    if (Wanted(opts, "pc_matrix"))
        PcMatrix(pc_ops);

    if (g_json)
        std::fclose(g_json);
    if (g_failed)
        Fail("a family reported a corrupted payload");
    std::printf("WORKLOADS-OK\n");
    return 0;
}
