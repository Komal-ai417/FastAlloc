// ============================================================================
// relacy_lite: a deterministic race-model harness (section 10, R08).
//
// Relacy Race Detector (dvyukov/relacy) executes a model of a concurrent
// algorithm on every interleaving under a simulated memory model; its
// headers are not available everywhere, so this is the portable equivalent
// the campaign uses:
//
//   * A model "thread" is a SEQUENCE OF STEPS (a step is a closure over the
//     shared model state). One step is the modelling granularity: it is
//     atomic, and the scheduler interleaves WHOLE STEPS.
//   * The scheduler runs on ONE OS thread: there are no real data races,
//     so the model state can be plain variables and every interleaving is
//     reproducible from its seed.
//   * A run = one seed: the scheduler repeatedly picks an unfinished thread
//     (PRNG over the live set) and executes its next step. A sweep of seeds
//     explores different interleavings; the real Relacy would explore all of
//     them, so the sweep is what bounds the campaign.
//   * Invariants are plain boolean predicates over the shared state. A
//     violation at ANY point (checked after every step) or at thread end
//     fails the run; the harness records which thread/step tripped it.
//
// The models in this directory mirror the allocator's protocols
// (pending-list publication, partial drain, steal, TLS retirement) with the
// same step granularity as the interesting operations of the real code, and
// one deliberately broken model that proves the harness catches the bug it
// was built for.
// ============================================================================
#ifndef FASTALLOC_RELACY_LITE_H
#define FASTALLOC_RELACY_LITE_H

#include <cstdint>
#include <cstdio>
#include <functional>
#include <string>
#include <vector>

namespace rlite {

// Deterministic 64-bit PRNG (splitmix64): no platform-dependent rand(), so a
// seed produces the same interleaving everywhere and forever.
inline std::uint64_t NextRandom(std::uint64_t& state) {
    state += 0x9E3779B97F4A7C15ull;
    std::uint64_t z = state;
    z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ull;
    z = (z ^ (z >> 27)) * 0x94D049BB133111EBull;
    return z ^ (z >> 31);
}

struct Shared {
    void* state = nullptr;  // the model's own state object
    const char* model = ""; // for failure lines
    std::uint64_t thread_count = 0;
    // Counted by the harness: steps executed by every thread.
    std::uint64_t steps_executed = 0;
    // Incremented once per run() call: per-thread locals compare their
    // last-reset epoch against it and reset themselves at the first step
    // of a new run (the model state itself is rebuilt by the factory).
    std::uint64_t run_id = 0;
    // Set by a model the moment an invariant fails; the harness reports the
    // current thread and step and stops scheduling further steps.
    bool violated = false;
    std::string violation_text;
};

// A model thread: the step closures are executed one at a time by the
// scheduler. 'shared' is the same object for every thread of the run.
using Step = std::function<void(Shared&)>;

struct ModelThread {
    std::vector<Step> steps;
    std::size_t next = 0; // cursor of the scheduler
};

// Registers invariant predicates: run after EVERY scheduled step and at the
// end of the run. A predicate returns nullptr when the invariant holds and
// a failure description otherwise.
using Invariant = std::function<const char*(Shared&)>;

class Scheduler {
public:
    explicit Scheduler(const char* model_name) { shared_.model = model_name; }

    // The model state is REBUILT for every run (every seed): a sweep must
    // not leak one interleaving's state into the next. The factory returns
    // a shared_ptr<void>; steps and invariants resolve the state from
    // shared_.state at execution time (never capture it once).
    void set_state_factory(std::function<std::shared_ptr<void>()> factory) {
        state_factory_ = std::move(factory);
    }

    void add_thread(std::vector<Step> steps) {
        threads_.push_back(ModelThread{std::move(steps), 0});
    }
    void add_invariant(Invariant inv) { invariants_.push_back(std::move(inv)); }

    // Runs one interleaving ('seed'). Returns true when every invariant
    // held through every step of every thread.
    bool run(std::uint64_t seed) {
        shared_.steps_executed = 0;
        shared_.violated = false;
        shared_.violation_text.clear();
        shared_.thread_count = threads_.size();
        ++shared_.run_id;
        if (state_factory_)
            owned_state_ = state_factory_();
        shared_.state = owned_state_.get();
        for (auto& t : threads_)
            t.next = 0;
        std::uint64_t rng = seed * 0xD1B54A32D192ED03ull + 1;
        std::size_t unfinished = threads_.size();
        while (unfinished > 0 && !shared_.violated) {
            // Pick the next thread uniformly at random among the unfinished.
            std::size_t pick = static_cast<std::size_t>(NextRandom(rng) % unfinished);
            std::size_t idx = 0;
            for (std::size_t i = 0; i < threads_.size(); ++i) {
                if (threads_[i].next >= threads_[i].steps.size())
                    continue;
                if (pick == 0) {
                    idx = i;
                    break;
                }
                --pick;
            }
            ModelThread& t = threads_[idx];
            if (t.next < t.steps.size()) {
                t.steps[t.next](shared_);
                ++t.next;
                ++shared_.steps_executed;
                if (t.next >= t.steps.size())
                    --unfinished;
            }
            if (!check_invariants())
                return false;
        }
        return check_invariants();
    }

    // Runs a seed sweep; returns the number of interleavings that violated
    // an invariant. The deliberately broken model uses this to prove the
    // harness catches its bug (expect_violation = true).
    std::uint64_t sweep(std::uint64_t first_seed, std::uint64_t seeds) {
        std::uint64_t violations = 0;
        last_violation_.clear();
        for (std::uint64_t s = 0; s < seeds; ++s)
            if (!run(first_seed + s)) {
                ++violations;
                if (last_violation_.empty())
                    last_violation_ = shared_.violation_text;
            }
        return violations;
    }

    const std::string& last_violation() const { return last_violation_; }

    const Shared& shared() const { return shared_; }

private:
    bool check_invariants() {
        for (auto& inv : invariants_) {
            if (const char* failure = inv(shared_)) {
                shared_.violated = true;
                if (shared_.violation_text.empty())
                    shared_.violation_text = failure;
                return false;
            }
        }
        return true;
    }

    Shared shared_;
    std::vector<ModelThread> threads_;
    std::vector<Invariant> invariants_;
    std::string last_violation_;
    std::function<std::shared_ptr<void>()> state_factory_;
    std::shared_ptr<void> owned_state_;
};

// Reports the sweep result the way the campaign wants it (exit code of the
// model binary):
//   expect_violation = false: PASS = zero violating interleavings.
//   expect_violation = true : PASS = at least one (the harness must catch
//                             the deliberate bug for at least one seed).
inline int Report(const char* model, std::uint64_t seeds, std::uint64_t violations,
                  bool expect_violation, const std::string& reason = "") {
    if (!expect_violation && violations == 0) {
        std::printf("MODEL-OK %s (%llu interleavings, no violation)\n", model,
                    static_cast<unsigned long long>(seeds));
        return 0;
    }
    if (expect_violation && violations > 0) {
        std::printf("MODEL-OK %s (the deliberate bug was caught in %llu of %llu "
                    "interleavings)\n",
                    model, static_cast<unsigned long long>(violations),
                    static_cast<unsigned long long>(seeds));
        return 0;
    }
    std::printf(
        "MODEL-FAIL %s: %s (%llu violating of %llu interleavings)\n", model,
        expect_violation ? "the harness did not catch the deliberate bug" : "an invariant failed",
        static_cast<unsigned long long>(violations), static_cast<unsigned long long>(seeds));
    if (!reason.empty())
        std::printf("  first violation: %s\n", reason.c_str());
    return 2;
}

} // namespace rlite

#endif // FASTALLOC_RELACY_LITE_H
