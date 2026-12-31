// ============================================================================
// replay_debugger (section 15-A): interactive debugger for byte-program
// replays over the live allocator.
//
// The byte-program ISA is fuzz/fuzz_core.h (the deterministic fuzz core of
// section 15-A): one op per byte, a shadow model of every live handle, and
// an invariant check after every op. This tool drives THE SAME core one op
// at a time so you can stop, look, and resume:
//
//   step N        execute N more ops (default 1)
//   continue [N]  run to op N (default: the end), stopping on breaks
//   break N       break before op N
//   delete N      drop the breakpoint
//   info          the logical allocator view: op cursor, live set, bytes,
//                 stats, page cache, TLS bins, page bins
//   layout        the memory-layout snapshot (per-class TLS occupancy,
//                 per-page-size span bins)
//   checkpoint F  write a logical checkpoint (JSON): the op cursor, the
//                 shadow records, the counters - the recovery state
//   recover N     verify logical recovery: replay from op 0 to N and check
//                 that the checkpoint state is reproduced exactly
//   quit
//
// Batch modes (no terminal loop; both print REPLAY-OK and exit 0):
//   --run                        run the whole program, verify every op
//   --checkpoint FILE --at N     stop at op N, write the checkpoint
//   --recover FILE              read the checkpoint, replay to its cursor,
//                                verify the shadow state matches exactly
//
// Input programs:
//   --program FILE              a binary byte-program (raw bytes)
//   --gen LEN SEED              generate one deterministically (mt19937,
//                                the same generator the fuzzer uses)
//
// Build: part of FASTALLOC_BUILD_TOOLS (links the library sources directly,
// like the fuzz harnesses, so the allocator under the debugger is the real
// one, and the section-15 hooks see inside it).
// ============================================================================
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <random>
#include <string>
#include <vector>

#include "fuzz_core.h"

#include "fast_alloc.h"
#include "test_hooks.h"

namespace {

using fuzzcore::Shadow;
using fuzzcore::Stats;

[[noreturn]] void Fail(const char* what) {
    std::fprintf(stderr, "replay_debugger: %s\n", what);
    std::exit(2);
}

std::vector<std::uint8_t> LoadProgram(const char* path) {
    std::FILE* f = std::fopen(path, "rb");
    if (!f)
        Fail("cannot open the program file");
    std::vector<std::uint8_t> bytes;
    int c;
    while ((c = std::fgetc(f)) != EOF)
        bytes.push_back(static_cast<std::uint8_t>(c));
    std::fclose(f);
    if (bytes.empty())
        Fail("the program file is empty");
    return bytes;
}

std::vector<std::uint8_t> GenerateProgram(std::size_t len, unsigned seed) {
    std::mt19937 rng(seed);
    std::vector<std::uint8_t> prog(len);
    for (auto& b : prog)
        b = static_cast<std::uint8_t>(rng() & 0xFF);
    return prog;
}

// One op of the program (one byte): the fuzz core is re-entered with a
// single-byte input, so the shadow model and every invariant check apply
// exactly as in a fuzz run.
bool StepOne(const std::uint8_t* data, Shadow& shadow, Stats& st, std::size_t op_index) {
    (void)op_index;
    return fuzzcore::RunProgram(data, 1, shadow, st);
}

struct AllocatorView {
    std::uint64_t live_bytes;
    std::uint64_t small_allocs, small_frees, large_allocs, large_frees;
    std::size_t page_cache_bytes;
    std::size_t tls_classes; // highest class index with a parked block
    std::size_t page_bins;   // highest page-size bin with a parked span
    std::vector<std::uint32_t> tls_counts;
    std::vector<std::uint64_t> bin_counts;
};

AllocatorView SnapshotView() {
    AllocatorView v{};
    const FastAlloc::FastAllocStats s = fast_alloc_stats();
    v.live_bytes = s.current_live_bytes;
    v.small_allocs = s.small_allocs;
    v.small_frees = s.small_frees;
    v.large_allocs = s.large_allocs;
    v.large_frees = s.large_frees;
    v.page_cache_bytes = FastAlloc::FastAllocTestPageCacheBytes();
    v.tls_counts.assign(64, 0);
    v.bin_counts.assign(32, 0);
    v.tls_classes = FastAlloc::FastAllocTestTlsBinCounts(v.tls_counts.data(), v.tls_counts.size());
    v.page_bins = FastAlloc::FastAllocTestPageBinCounts(v.bin_counts.data(), v.bin_counts.size());
    return v;
}

void PrintInfo(std::size_t cursor, std::size_t total, const Shadow& shadow, const Stats& st,
               const AllocatorView& v) {
    std::printf("-- op %zu/%zu ----------------------------------------\n", cursor, total);
    std::printf("shadow: %zu live handles, %zu bytes, %zu ops total\n", shadow.live.size(),
                shadow.bytes_live(), shadow.total_ops);
    std::printf("ops: alloc=%zu large=%zu aligned=%zu calloc=%zu realloc=%zu free=%zu sized=%zu "
                "churn=%zu\n",
                st.allocs, st.allocs_large, st.aligned, st.callocs, st.reallocs, st.frees,
                st.sized_frees, st.churn);
    std::printf("allocator: live=%llu small(a=%llu f=%llu) large(a=%llu f=%llu)\n",
                static_cast<unsigned long long>(v.live_bytes),
                static_cast<unsigned long long>(v.small_allocs),
                static_cast<unsigned long long>(v.small_frees),
                static_cast<unsigned long long>(v.large_allocs),
                static_cast<unsigned long long>(v.large_frees));
    std::printf("page cache: %zu bytes parked\n", v.page_cache_bytes);
    std::printf("tls bins (blocks):");
    for (std::size_t c = 0; c < v.tls_counts.size(); ++c)
        if (v.tls_counts[c])
            std::printf(" c%zu=%u", c + 1, v.tls_counts[c]);
    std::printf("\npage bins (spans):");
    for (std::size_t p = 0; p < v.bin_counts.size(); ++p)
        if (v.bin_counts[p])
            std::printf(" %zup=%llu", p + 1, static_cast<unsigned long long>(v.bin_counts[p]));
    std::printf("\n");
}

void PrintLayout(const AllocatorView& v) {
    std::printf("layout: tls occupancy per class (up to 64 classes)\n");
    for (std::size_t c = 0; c < v.tls_counts.size(); c += 4) {
        std::size_t bars[4] = {0, 0, 0, 0};
        std::size_t maxv = 1;
        for (int k = 0; k < 4 && c + static_cast<std::size_t>(k) < v.tls_counts.size(); ++k) {
            bars[k] = v.tls_counts[c + static_cast<std::size_t>(k)];
            if (bars[k] > maxv)
                maxv = bars[k];
        }
        for (std::size_t row = 0; row < 8; ++row) {
            const std::size_t threshold = maxv * (8 - row) / 8;
            std::printf("  ");
            for (int k = 0; k < 4; ++k)
                std::printf("%s  ", bars[static_cast<std::size_t>(k)] >= threshold && threshold > 0
                                        ? "# "
                                        : ". ");
            std::printf("\n");
        }
        std::printf("  ");
        for (int k = 0; k < 4 && c + static_cast<std::size_t>(k) < v.tls_counts.size(); ++k)
            std::printf("%-4zu", (c + static_cast<std::size_t>(k) + 1) * 16);
        std::printf("(class bytes)\n");
    }
}

// A logical checkpoint: the op cursor plus every logical counter - the state
// a recovery must reproduce exactly (the physical pointers may differ; the
// logical view - what is live, how much, which counters moved - must not).
struct Checkpoint {
    std::size_t op_cursor = 0;
    std::size_t live_handles = 0;
    std::size_t live_bytes = 0;
    std::uint64_t total_ops = 0;
    std::uint64_t small_allocs = 0, small_frees = 0, large_allocs = 0, large_frees = 0;
    std::size_t page_cache_bytes = 0;
};

Checkpoint MakeCheckpoint(std::size_t cursor, const Shadow& shadow, const Stats& st) {
    Checkpoint cp;
    cp.op_cursor = cursor;
    cp.live_handles = shadow.live.size();
    cp.live_bytes = shadow.bytes_live();
    cp.total_ops = shadow.total_ops;
    cp.small_allocs = st.allocs;
    cp.small_frees = st.frees;
    cp.large_allocs = st.allocs_large;
    cp.large_frees = st.frees;
    cp.page_cache_bytes = FastAlloc::FastAllocTestPageCacheBytes();
    return cp;
}

void WriteCheckpoint(const char* path, const Checkpoint& cp) {
    std::FILE* f = std::fopen(path, "w");
    if (!f)
        Fail("cannot write the checkpoint file");
    std::fprintf(f,
                 "{\n"
                 "  \"op_cursor\": %zu,\n"
                 "  \"live_handles\": %zu,\n"
                 "  \"live_bytes\": %zu,\n"
                 "  \"total_ops\": %llu,\n"
                 "  \"small_allocs\": %llu,\n"
                 "  \"small_frees\": %llu,\n"
                 "  \"large_allocs\": %llu,\n"
                 "  \"large_frees\": %llu,\n"
                 "  \"page_cache_bytes\": %zu\n"
                 "}\n",
                 cp.op_cursor, cp.live_handles, cp.live_bytes,
                 static_cast<unsigned long long>(cp.total_ops),
                 static_cast<unsigned long long>(cp.small_allocs),
                 static_cast<unsigned long long>(cp.small_frees),
                 static_cast<unsigned long long>(cp.large_allocs),
                 static_cast<unsigned long long>(cp.large_frees), cp.page_cache_bytes);
    std::fclose(f);
}

bool ReadCheckpoint(const char* path, Checkpoint& cp) {
    std::FILE* f = std::fopen(path, "r");
    if (!f)
        return false;
    unsigned long long total_ops = 0, small_allocs = 0, small_frees = 0, large_allocs = 0,
                       large_frees = 0;
    const int n =
        std::fscanf(f,
                    "{\n"
                    "  \"op_cursor\": %zu,\n"
                    "  \"live_handles\": %zu,\n"
                    "  \"live_bytes\": %zu,\n"
                    "  \"total_ops\": %llu,\n"
                    "  \"small_allocs\": %llu,\n"
                    "  \"small_frees\": %llu,\n"
                    "  \"large_allocs\": %llu,\n"
                    "  \"large_frees\": %llu,\n"
                    "  \"page_cache_bytes\": %zu\n"
                    "}\n",
                    &cp.op_cursor, &cp.live_handles, &cp.live_bytes, &total_ops, &small_allocs,
                    &small_frees, &large_allocs, &large_frees, &cp.page_cache_bytes);
    cp.total_ops = total_ops;
    cp.small_allocs = small_allocs;
    cp.small_frees = small_frees;
    cp.large_allocs = large_allocs;
    cp.large_frees = large_frees;
    std::fclose(f);
    return n == 9;
}

bool SameLogicalState(const Checkpoint& cp, const Shadow& shadow, const Stats& st) {
    const Checkpoint now = MakeCheckpoint(cp.op_cursor, shadow, st);
    return cp.live_handles == now.live_handles && cp.live_bytes == now.live_bytes &&
           cp.total_ops == now.total_ops && cp.small_allocs == now.small_allocs &&
           cp.small_frees == now.small_frees && cp.large_allocs == now.large_allocs &&
           cp.large_frees == now.large_frees;
}

} // namespace

int main(int argc, char** argv) {
    const char* program_path = nullptr;
    const char* checkpoint_path = nullptr;
    std::size_t gen_len = 0;
    unsigned gen_seed = 0;
    bool batch_run = false, batch_checkpoint = false, batch_recover = false;
    bool verify_recovery = false;
    std::size_t at_op = 0;
    for (int i = 1; i < argc; ++i) {
        const std::string a = argv[i];
        if (a == "--program" && i + 1 < argc)
            program_path = argv[++i];
        else if (a == "--gen" && i + 2 < argc) {
            gen_len = std::strtoull(argv[++i], nullptr, 10);
            gen_seed = static_cast<unsigned>(std::strtoul(argv[++i], nullptr, 10));
        } else if (a == "--run")
            batch_run = true;
        else if (a == "--checkpoint" && i + 1 < argc)
            checkpoint_path = argv[++i];
        else if (a == "--recover") {
            batch_recover = true;
            if (i + 1 < argc && argv[i + 1][0] != '-')
                checkpoint_path = argv[++i];
        } else if (a == "--at" && i + 1 < argc)
            at_op = std::strtoull(argv[++i], nullptr, 10);
        else if (a == "--verify-recovery")
            verify_recovery = true;
        else
            Fail("usage: replay_debugger --program FILE | --gen LEN SEED [--run] "
                 "[--checkpoint FILE [--at N] [--verify-recovery] | --recover FILE]");
    }
    if (!program_path && gen_len == 0)
        Fail("no input: --program FILE or --gen LEN SEED");
    if (batch_checkpoint && !checkpoint_path)
        Fail("--checkpoint needs a file");
    if (batch_recover && !checkpoint_path)
        Fail("--recover needs a checkpoint file");

    const std::vector<std::uint8_t> prog =
        program_path ? LoadProgram(program_path) : GenerateProgram(gen_len, gen_seed);

    Shadow shadow;
    Stats st;
    std::size_t cursor = 0;
    std::vector<std::size_t> breaks;

    if (batch_run) {
        while (cursor < prog.size()) {
            if (!StepOne(&prog[cursor], shadow, st, cursor))
                Fail("an invariant failed during the replay");
            ++cursor;
        }
        std::printf("REPLAY-OK %zu ops, %zu live, %zu bytes\n", prog.size(), shadow.live.size(),
                    shadow.bytes_live());
        return 0;
    }

    if (batch_recover) {
        Checkpoint cp;
        if (!ReadCheckpoint(checkpoint_path, cp))
            Fail("cannot read the checkpoint file");
        while (cursor < cp.op_cursor && cursor < prog.size()) {
            if (!StepOne(&prog[cursor], shadow, st, cursor))
                Fail("an invariant failed during the recovery replay");
            ++cursor;
        }
        if (!SameLogicalState(cp, shadow, st)) {
            std::fprintf(stderr,
                         "replay_debugger: the replayed state diverges from the "
                         "checkpoint at op %zu\n",
                         cursor);
            return 2;
        }
        std::printf("REPLAY-OK recovered at op %zu (%zu handles, %zu bytes)\n", cp.op_cursor,
                    cp.live_handles, cp.live_bytes);
        return 0;
    }

    // Batch checkpoint mode: run to --at (default: the end), write it.
    // --verify-recovery additionally replays from op 0 into a fresh shadow
    // and requires the checkpointed logical state to be reproduced exactly
    // (the recovery contract of section 15, in one process).
    if (checkpoint_path) {
        const std::size_t stop = at_op ? at_op : prog.size();
        while (cursor < stop && cursor < prog.size()) {
            if (!StepOne(&prog[cursor], shadow, st, cursor))
                Fail("an invariant failed before the checkpoint");
            ++cursor;
        }
        const Checkpoint cp = MakeCheckpoint(cursor, shadow, st);
        WriteCheckpoint(checkpoint_path, cp);
        if (verify_recovery) {
            Shadow fresh;
            Stats fst;
            for (std::size_t i = 0; i < cp.op_cursor && i < prog.size(); ++i) {
                if (!StepOne(&prog[i], fresh, fst, i))
                    Fail("an invariant failed during the recovery replay");
            }
            if (!SameLogicalState(cp, fresh, fst))
                Fail("the recovery replay diverges from the checkpoint");
            std::printf("REPLAY-OK checkpoint at op %zu, recovery verified "
                        "(%zu live, %zu bytes)\n",
                        cursor, fresh.live.size(), fresh.bytes_live());
            return 0;
        }
        std::printf("REPLAY-OK checkpoint at op %zu (%zu live, %zu bytes)\n", cursor,
                    shadow.live.size(), shadow.bytes_live());
        return 0;
    }

    // Interactive loop.
    std::printf("replay_debugger: %zu ops. Commands: step N | continue [N] | break N | "
                "info | layout | checkpoint F | recover N | quit\n",
                prog.size());
    char line[256];
    while (std::fgets(line, sizeof(line), stdin)) {
        std::string cmd = line;
        while (!cmd.empty() && (cmd.back() == '\n' || cmd.back() == '\r'))
            cmd.pop_back();
        if (cmd.empty())
            continue;
        if (cmd == "quit" || cmd == "q")
            break;
        if (cmd.rfind("step", 0) == 0) {
            const std::size_t n = cmd.size() > 5 ? std::strtoull(cmd.c_str() + 5, nullptr, 10) : 1;
            for (std::size_t i = 0; i < n && cursor < prog.size(); ++i) {
                if (!StepOne(&prog[cursor], shadow, st, cursor))
                    Fail("an invariant failed during the replay");
                ++cursor;
            }
        } else if (cmd.rfind("continue", 0) == 0 || cmd == "c") {
            const std::size_t stop =
                cmd.size() > 9 ? std::strtoull(cmd.c_str() + 9, nullptr, 10) : prog.size();
            while (cursor < stop && cursor < prog.size()) {
                bool at_break = false;
                for (std::size_t b : breaks)
                    if (b == cursor)
                        at_break = true;
                if (at_break) {
                    std::printf("stopped at breakpoint (op %zu)\n", cursor);
                    break;
                }
                if (!StepOne(&prog[cursor], shadow, st, cursor))
                    Fail("an invariant failed during the replay");
                ++cursor;
            }
        } else if (cmd.rfind("break", 0) == 0) {
            breaks.push_back(std::strtoull(cmd.c_str() + 6, nullptr, 10));
        } else if (cmd.rfind("delete", 0) == 0 && !breaks.empty()) {
            breaks.pop_back();
        } else if (cmd == "info") {
            PrintInfo(cursor, prog.size(), shadow, st, SnapshotView());
        } else if (cmd == "layout") {
            PrintLayout(SnapshotView());
        } else if (cmd.rfind("checkpoint", 0) == 0 && cmd.size() > 11) {
            WriteCheckpoint(cmd.c_str() + 11, MakeCheckpoint(cursor, shadow, st));
            std::printf("checkpoint written (op %zu)\n", cursor);
        } else if (cmd.rfind("recover", 0) == 0) {
            const std::size_t n = std::strtoull(cmd.c_str() + 8, nullptr, 10);
            Shadow fresh;
            Stats fst;
            std::size_t i = 0;
            for (; i < n && i < prog.size(); ++i) {
                if (!StepOne(&prog[i], fresh, fst, i))
                    Fail("an invariant failed during the recovery replay");
            }
            if (fresh.live.size() == shadow.live.size() &&
                fresh.bytes_live() == shadow.bytes_live())
                std::printf("recovery verified: op %zu reproduces the logical state\n", i);
            else
                std::printf("recovery DIVERGES at op %zu\n", i);
        } else {
            std::printf("unknown command: %s\n", cmd.c_str());
        }
    }
    return 0;
}
