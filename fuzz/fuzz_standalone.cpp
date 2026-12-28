// Standalone entropy-driven fuzzer (no libFuzzer dependency; g++-buildable):
// runs random byte-programs against a persistent allocator state, checks
// invariants after every op, and prints progress. Exit code 0 = clean run
// WITH MEANINGFUL WORK (zero-work runs are rejected, not reported clean).
// Build: g++ -O2 -std=gnu++17 -I../include -I../src fuzz_standalone.cpp
//        [../src/*.cpp] -pthread
// Usage: ./fuzz_standalone <seconds> [seed] [fixed_ops]
//   <seconds>    > 0, numeric: the time budget of the campaign
//   [seed]       unsigned decimal integer (default: derived from the clock)
//   [fixed_ops]  optional: run exactly this many inputs instead of a time
//                budget. Deterministic: the same seed and the same op count
//                replay the exact same campaign (same programs, same
//                allocator state sequence).
// Invalid budgets (non-numeric, <= 0) are rejected with usage and exit 2.
#include "fuzz_core.h"
#include <charconv>
#include <chrono>
#include <cmath>
#include <cstring>
#include <cstdio>
#include <cstdlib>
#include <cerrno>
#include <random>

namespace {

// Parses a strictly positive number (seconds). Returns false on any text a
// double cannot fully consume, or on values <= 0: a "dry run" must be an
// explicit choice, never a silent side effect of a bad argument.
bool ParsePositiveBudget(const char* text, double& out) {
    if (!text || !*text)
        return false;
    char* end = nullptr;
    errno = 0;
    const double v = std::strtod(text, &end);
    if (errno != 0 || end == text || *end != '\0')
        return false;
    if (!std::isfinite(v) || v <= 0.0)
        return false;
    out = v;
    return true;
}

// Parse directly into the destination type. A partial conversion would run
// a different replay, and a signed count could turn into a huge unsigned one.
template <typename UInt>
bool ParseUnsigned(const char* text, UInt& out) {
    if (!text || !*text)
        return false;
    if (*text == '+')
        ++text;
    const char* end = text + std::strlen(text);
    const auto result = std::from_chars(text, end, out);
    return result.ec == std::errc{} && result.ptr == end;
}

void PrintUsage(const char* argv0) {
    std::fprintf(stderr,
                 "usage: %s <seconds> [seed] [fixed_ops]\n"
                 "  <seconds>   time budget, a number > 0\n"
                 "  seed        optional unsigned decimal RNG seed (default: clock)\n"
                 "  fixed_ops   optional: run exactly N inputs (deterministic replay)\n",
                 argv0);
}

} // namespace

int main(int argc, char** argv) {
    double budget = 0.0;
    if (argc > 1 && !ParsePositiveBudget(argv[1], budget)) {
        std::fprintf(stderr, "invalid budget: '%s' (must be a number > 0)\n", argv[1]);
        PrintUsage(argv[0]);
        return 2;
    }
    std::size_t fixed_ops = 0;
    if (argc > 3 && (!ParseUnsigned(argv[3], fixed_ops) || fixed_ops == 0)) {
        std::fprintf(stderr, "invalid op count: '%s' (must be an integer > 0)\n", argv[3]);
        PrintUsage(argv[0]);
        return 2;
    }
    unsigned seed = 0;
    if (argc > 2) {
        // A non-numeric seed is rejected the same way: it would silently
        // change the campaign instead of running the requested one.
        if (!ParseUnsigned(argv[2], seed)) {
            std::fprintf(stderr, "invalid seed: '%s'\n", argv[2]);
            PrintUsage(argv[0]);
            return 2;
        }
    } else {
        seed = static_cast<unsigned>(std::chrono::steady_clock::now().time_since_epoch().count());
    }
    if (argc < 2) {
        PrintUsage(argv[0]);
        return 2;
    }
    std::mt19937 rng(seed);
    fuzzcore::Shadow shadow;
    fuzzcore::Stats st;
    auto t0 = std::chrono::steady_clock::now();
    std::size_t inputs = 0;
    for (;;) {
        if (fixed_ops == 0) {
            double el =
                std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
            if (el >= budget)
                break;
        } else if (inputs >= fixed_ops) {
            break;
        }
        std::size_t len = 1 + rng() % 96; // 1..96 byte-ops per input
        std::vector<uint8_t> prog(len);
        for (auto& b : prog)
            b = static_cast<uint8_t>(rng() & 0xFF);
        ++inputs;
        if (!fuzzcore::RunProgram(prog.data(), prog.size(), shadow, st)) {
            std::fprintf(stderr, "STANDALONE FUZZ FAILURE (seed=%u input=%zu)\nbytes:", seed,
                         inputs);
            for (auto b : prog)
                std::fprintf(stderr, "%02x", b);
            std::fprintf(stderr, "\n");
            std::fprintf(stderr, "repro: %s <seconds> %u%s\n", argv[0], seed,
                         fixed_ops ? " <the same fixed_ops count>"
                                   : " <fixed_ops large enough to reach the input>");
            return 1;
        }
        // periodically drain: force cross-class reuse pressure
        if (inputs % 512 == 0) {
            shadow.drain();
        }
    }
    // A campaign that did no work has no verdict: "clean" must mean "every
    // invariant held over a non-empty campaign".
    if (inputs == 0 || shadow.total_ops == 0) {
        std::fprintf(stderr,
                     "[fuzz-standalone] campaign did no work (inputs=%zu ops=%zu): refusing the "
                     "clean verdict\n",
                     inputs, shadow.total_ops);
        return 1;
    }
    // Final state check, then a deterministic drain so the exit state is clean.
    for (auto& kv : shadow.live) {
        const unsigned char* b = static_cast<const unsigned char*>(kv.first);
        if (b[0] != kv.second.fill) {
            std::fprintf(stderr, "STANDALONE FUZZ FAILURE: live marker lost at campaign end\n");
            return 1;
        }
    }
    std::fprintf(stderr,
                 "[fuzz-standalone] inputs=%zu ops=%zu live=%zu bytes=%zu "
                 "(a=%zu L=%zu al=%zu c=%zu r=%zu f=%zu sf=%zu ch=%zu z=%zu dr=%zu) seed=%u "
                 "budget=%.0fs fixed=%zu\n",
                 inputs, shadow.total_ops, shadow.live.size(), shadow.bytes_live(), st.allocs,
                 st.allocs_large, st.aligned, st.callocs, st.reallocs, st.frees, st.sized_frees,
                 st.churn, st.zero_size_ops, st.drains, seed, budget, fixed_ops);
    std::printf("FUZZ-CLEAN inputs=%zu ops=%zu\n", inputs, shadow.total_ops);
    return 0;
}
