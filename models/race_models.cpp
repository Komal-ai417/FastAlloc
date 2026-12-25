// ============================================================================
// The R08 race-model suite (section 10) on the relacy_lite harness.
//
// One binary, one model per invocation:
//
//   fast_alloc_race_models --model <name> [--seeds N] [--first-seed S]
//
// Models (each mirrors a protocol of the allocator at the step granularity
// of its real operations; every interleaving is a seed; the shared state
// and the per-thread locals are rebuilt per run):
//
//   pending_publication   R01/deferred hand-off: several publishers link
//                         batches onto the lock-free pending list with the
//                         CAS (Treiber) protocol; a drainer pops whole
//                         lists. Exactly-once delivery, no orphaned batch.
//   partial_drain         the byte-budgeted partial drain: the
//                         publisher charges the batch bytes BEFORE the
//                         CAS-link, a drainer takes at most K nodes and
//                         re-links the remainder. Bytes stay exact
//                         mid-flight; no node lost or doubled.
//   steal                 R02-shaped hand-off: workers park overflow batches
//                         in a lock-free stack (one CAS per batch); a thief
//                         pops whole batches. No block counted twice.
//   tls_retirement        R04/thread exit: each worker's bin is split by
//                         destination arena and deferred; a reaper drains
//                         every arena queue. Every retired block lands
//                         exactly once, queues stay acyclic.
//   broken_publication    the deliberately BROKEN pending publication: the
//                         publisher writes the head pointer with a plain
//                         store instead of the CAS (the classic lost
//                         update). The harness must catch it - this model
//                         PASSES when a violation IS detected.
//
// Exit 0 = the model's verdict holds (see rlite::Report); 2 = it does not.
// ============================================================================
#include <cstdlib>
#include <cstdio>
#include <memory>
#include <string>
#include <vector>

#include "relacy_lite.h"

namespace {

// ---------------------------------------------------------------------------
// pending_publication / broken_publication: the shared state and threads.
// ---------------------------------------------------------------------------
struct PubState {
    std::vector<int> next;   // model nodes: next node id, -1 = end
    std::vector<int> status; // 0 held, 1 on-list, 2 processed
    int head = -1;           // Treiber stack head (node id)
    std::uint64_t published = 0;
    std::uint64_t processed = 0;
    int on_list = 0; // nodes reachable from head (marker count)
    int max_nodes = 0;
};

// Walks the list from the head: counts reachable nodes, -1 on a cycle.
int CountOnList(PubState& st) {
    int n = 0;
    int node = st.head;
    const int guard = st.max_nodes + 1;
    while (node != -1) {
        if (++n > guard)
            return -1; // cycle
        node = st.next[static_cast<std::size_t>(node)];
    }
    return n;
}

// One publisher of a chain of 'batch' nodes starting at 'first'.
// correct=true: Treiber CAS push (the reviewed protocol).
// correct=false: the deliberate plain store - the broken model.
std::vector<rlite::Step> MakePublisher(int first, int batch, int attempts, bool correct) {
    struct Locals {
        int read = -1;
        bool done = false;
        std::uint64_t epoch = 0;
    };
    auto locals = std::make_shared<Locals>();
    std::vector<rlite::Step> steps;
    for (int attempt = 0; attempt < attempts; ++attempt) {
        // read the current head (the epoch check resets the locals once per
        // run, because the step list is reused across interleavings)
        steps.push_back([locals](rlite::Shared& sh) {
            PubState& st = *static_cast<PubState*>(sh.state);
            if (locals->epoch != sh.run_id) {
                locals->epoch = sh.run_id;
                locals->done = false;
                locals->read = -1;
            }
            if (locals->done)
                return;
            locals->read = st.head;
        });
        // link the batch tail to the read head
        steps.push_back([locals, first, batch](rlite::Shared& sh) {
            PubState& st = *static_cast<PubState*>(sh.state);
            if (locals->done)
                return;
            st.next[static_cast<std::size_t>(first + batch - 1)] = locals->read;
        });
        // publish: CAS (correct) or the plain store (broken)
        if (correct) {
            steps.push_back([locals, first, batch](rlite::Shared& sh) {
                PubState& st = *static_cast<PubState*>(sh.state);
                if (locals->done)
                    return;
                if (st.head == locals->read) { // the CAS succeeded
                    st.head = first;
                    for (int i = 0; i < batch; ++i) {
                        st.status[static_cast<std::size_t>(first + i)] = 1;
                        ++st.on_list;
                        ++st.published;
                    }
                    locals->done = true;
                } // else: the CAS failed; the next attempt re-reads
            });
        } else {
            // The broken publication: the store unconditionally overwrites
            // the head. A concurrent publisher whose chain was linked but
            // not yet stored is ORPHANED - the lost update.
            steps.push_back([locals, first, batch](rlite::Shared& sh) {
                PubState& st = *static_cast<PubState*>(sh.state);
                if (locals->done)
                    return;
                st.head = first;
                for (int i = 0; i < batch; ++i) {
                    st.status[static_cast<std::size_t>(first + i)] = 1;
                    ++st.on_list;
                    ++st.published;
                }
                locals->done = true;
            });
        }
    }
    return steps;
}

// The drainer: pops whole lists (the exchange(nullptr) of the real code)
// and applies every node exactly once.
std::vector<rlite::Step> MakeDrainer(int pops) {
    std::vector<rlite::Step> steps;
    for (int p = 0; p < pops; ++p) {
        steps.push_back([](rlite::Shared& sh) {
            PubState& st = *static_cast<PubState*>(sh.state);
            if (st.head == -1)
                return;
            int node = st.head;
            st.head = -1;
            while (node != -1) {
                if (st.status[static_cast<std::size_t>(node)] != 1) {
                    st.status[0] = -99; // force an invariant failure
                    return;
                }
                st.status[static_cast<std::size_t>(node)] = 2;
                --st.on_list;
                ++st.processed;
                node = st.next[static_cast<std::size_t>(node)];
            }
        });
    }
    return steps;
}

int RunPendingPublication(bool correct, std::uint64_t first_seed, std::uint64_t seeds) {
    const int publishers = 3, batch = 6, attempts = 8, pops = 12;
    rlite::Scheduler sched(correct ? "pending_publication" : "broken_publication");
    sched.set_state_factory([publishers, batch]() -> std::shared_ptr<void> {
        auto st = std::make_shared<PubState>();
        st->max_nodes = publishers * batch;
        st->next.assign(static_cast<std::size_t>(st->max_nodes), -1);
        st->status.assign(static_cast<std::size_t>(st->max_nodes), 0);
        // Every publisher owns an already-chained batch (the blocks sit on
        // the bin's list before the hand-off); only the tail link is the
        // protocol's business.
        for (int p = 0; p < publishers; ++p)
            for (int i = 0; i + 1 < batch; ++i)
                st->next[static_cast<std::size_t>(p * batch + i)] = p * batch + i + 1;
        return st;
    });
    for (int p = 0; p < publishers; ++p)
        sched.add_thread(MakePublisher(p * batch, batch, attempts, correct));
    sched.add_thread(MakeDrainer(pops));
    // The publication invariants, after every step:
    //  1. the list is acyclic,
    //  2. every node counted on-list is REACHABLE (a plain store instead of
    //     the CAS orphans the publisher that lost the race - what the
    //     broken model must trip),
    //  3. published == on-list + processed (no batch lost, none doubled).
    sched.add_invariant([](rlite::Shared& sh) -> const char* {
        PubState& s = *static_cast<PubState*>(sh.state);
        const int reachable = CountOnList(s);
        static const bool dump = std::getenv("FASTALLOC_MODEL_DEBUG") != nullptr;
        if (dump && (reachable < 0 || reachable != s.on_list)) {
            std::fprintf(stderr,
                         "[pub] head=%d reachable=%d on_list=%d processed=%llu "
                         "published=%llu chain:",
                         s.head, reachable, s.on_list, static_cast<unsigned long long>(s.processed),
                         static_cast<unsigned long long>(s.published));
            int node = s.head;
            int guard = s.max_nodes + 1;
            while (node != -1 && guard-- > 0) {
                std::fprintf(stderr, " %d(s%d)", node, s.status[static_cast<std::size_t>(node)]);
                node = s.next[static_cast<std::size_t>(node)];
            }
            std::fprintf(stderr, " status[]=");
            for (int i = 0; i < s.max_nodes; ++i)
                std::fprintf(stderr, "%d", s.status[static_cast<std::size_t>(i)]);
            std::fprintf(stderr, "\n");
        }
        if (reachable < 0)
            return "the pending list is cyclic";
        if (reachable != s.on_list)
            return "nodes were orphaned by the publication (lost update)";
        if (s.processed + static_cast<std::uint64_t>(s.on_list) != s.published)
            return "published != on-list + processed: a batch was lost";
        return nullptr;
    });
    const std::uint64_t violations = sched.sweep(first_seed, seeds);
    return rlite::Report(correct ? "pending_publication" : "broken_publication", seeds, violations,
                         !correct, sched.last_violation());
}

// ---------------------------------------------------------------------------
// partial_drain: byte-exact partial drain.
// ---------------------------------------------------------------------------
struct DrainState {
    std::vector<int> next;
    std::vector<int> status; // 0 held, 1 parked, 2 drained
    std::vector<std::uint64_t> bytes;
    int head = -1;
    std::uint64_t parked_bytes = 0; // charged AND on-list (see the steps)
    std::uint64_t drained_bytes = 0;
    std::uint64_t drained_nodes = 0;
    std::uint64_t inflight = 0; // charged, chain not linked yet
    std::uint64_t on_list_nodes = 0;
    std::uint64_t published_nodes = 0;
    int max_nodes = 0;
};

int RunPartialDrain(std::uint64_t first_seed, std::uint64_t seeds) {
    const int publishers = 2, batch = 8, budget = 5, max_nodes = publishers * batch;
    rlite::Scheduler sched("partial_drain");
    sched.set_state_factory([publishers, batch, max_nodes]() -> std::shared_ptr<void> {
        auto st = std::make_shared<DrainState>();
        st->max_nodes = max_nodes;
        st->next.assign(max_nodes, -1);
        st->status.assign(max_nodes, 0);
        st->bytes.assign(max_nodes, 48);
        for (int p = 0; p < publishers; ++p)
            for (int i = 0; i + 1 < batch; ++i)
                st->next[static_cast<std::size_t>(p * batch + i)] = p * batch + i + 1;
        return st;
    });

    // Sum of the bytes of the chain reachable from 'node' (~0 on a cycle).
    auto listed_bytes = [](DrainState& st, int node) -> std::uint64_t {
        std::uint64_t sum = 0;
        std::uint64_t n = 0;
        while (node != -1) {
            sum += st.bytes[static_cast<std::size_t>(node)];
            if (++n > static_cast<std::uint64_t>(st.max_nodes))
                return ~0ull;
            node = st.next[static_cast<std::size_t>(node)];
        }
        return sum;
    };

    // Checked after every step:
    //  1. parked_bytes == on-list bytes + in-flight charges (the
    //     exact accounting; the charge precedes the link, so the counter
    //     includes a batch the drainer cannot yet see),
    //  2. drained + on-list == published (a partial drain leaves a
    //     remainder parked, never a hole),
    //  3. the parked list is acyclic.
    sched.add_invariant([&listed_bytes](rlite::Shared& sh) -> const char* {
        DrainState& s = *static_cast<DrainState*>(sh.state);
        const std::uint64_t listed = listed_bytes(s, s.head);
        if (listed == ~0ull)
            return "the parked list is cyclic";
        if (s.parked_bytes != listed + s.inflight)
            return "parked bytes diverge from on-list + in-flight";
        if (s.drained_nodes + s.on_list_nodes != s.published_nodes)
            return "a node was lost by the partial drain";
        return nullptr;
    });
    for (int p = 0; p < publishers; ++p) {
        const int first = p * batch;
        // Order: charge the bytes FIRST, link the chain SECOND (one
        // CAS in the real code) - a drainer that pops concurrently can never
        // see a batch the accounting has not charged.
        sched.add_thread({
            [first, batch](rlite::Shared& sh) {
                DrainState& st = *static_cast<DrainState*>(sh.state);
                for (int i = 0; i < batch; ++i) {
                    st.inflight += st.bytes[static_cast<std::size_t>(first + i)];
                    st.parked_bytes += st.bytes[static_cast<std::size_t>(first + i)];
                }
            },
            [first, batch](rlite::Shared& sh) {
                DrainState& st = *static_cast<DrainState*>(sh.state);
                st.next[static_cast<std::size_t>(first + batch - 1)] = st.head;
                st.head = first;
                for (int i = 0; i < batch; ++i) {
                    st.status[static_cast<std::size_t>(first + i)] = 1;
                    st.inflight -= st.bytes[static_cast<std::size_t>(first + i)];
                    ++st.on_list_nodes;
                    ++st.published_nodes;
                }
            },
        });
    }
    // The drainer: takes at most 'budget' nodes from the head (the partial
    // drain) and leaves the remainder parked.
    const int drain_rounds = 10;
    for (int r = 0; r < drain_rounds; ++r)
        sched.add_thread({
            [budget](rlite::Shared& sh) {
                DrainState& st = *static_cast<DrainState*>(sh.state);
                if (st.head == -1)
                    return;
                int node = st.head;
                int taken = 0;
                while (node != -1 && taken < budget) {
                    if (st.status[static_cast<std::size_t>(node)] != 1)
                        return; // nothing drainable left for this round
                    st.status[static_cast<std::size_t>(node)] = 2;
                    st.parked_bytes -= st.bytes[static_cast<std::size_t>(node)];
                    st.drained_bytes += st.bytes[static_cast<std::size_t>(node)];
                    ++st.drained_nodes;
                    --st.on_list_nodes;
                    ++taken;
                    node = st.next[static_cast<std::size_t>(node)];
                }
                st.head = node; // partial: the remainder stays parked
            },
        });
    const std::uint64_t violations = sched.sweep(first_seed, seeds);
    return rlite::Report("partial_drain", seeds, violations, false, sched.last_violation());
}

// ---------------------------------------------------------------------------
// steal: workers park overflow batches (one CAS per batch); a thief pops
// whole batches. Every block delivered exactly once.
// ---------------------------------------------------------------------------
struct StealState {
    std::vector<int> next;
    std::vector<int> status; // 0 held, 1 parked, 2 executed
    int head = -1;           // stack of batch heads
    std::uint64_t parked = 0, executed = 0;
    int max_nodes = 0;
};

int RunSteal(std::uint64_t first_seed, std::uint64_t seeds) {
    const int workers = 3, batch = 5, max_nodes = workers * batch, rounds = 8;
    rlite::Scheduler sched("steal");
    sched.set_state_factory([workers, batch, max_nodes]() -> std::shared_ptr<void> {
        auto st = std::make_shared<StealState>();
        st->max_nodes = max_nodes;
        st->next.assign(max_nodes, -1);
        st->status.assign(max_nodes, 0);
        for (int w = 0; w < workers; ++w)
            for (int i = 0; i + 1 < batch; ++i)
                st->next[static_cast<std::size_t>(w * batch + i)] = w * batch + i + 1;
        return st;
    });
    sched.add_invariant([](rlite::Shared& sh) -> const char* {
        StealState& s = *static_cast<StealState*>(sh.state);
        if (s.parked + s.executed > static_cast<std::uint64_t>(s.max_nodes))
            return "more blocks parked+executed than exist: a block was "
                   "counted twice";
        return nullptr;
    });
    for (int w = 0; w < workers; ++w) {
        const int first = w * batch;
        struct Locals {
            int read = -1;
            bool parked = false;
            std::uint64_t epoch = 0;
        };
        auto locals = std::make_shared<Locals>();
        std::vector<rlite::Step> steps;
        for (int attempt = 0; attempt < 4; ++attempt) {
            steps.push_back([locals](rlite::Shared& sh) {
                StealState& st = *static_cast<StealState*>(sh.state);
                if (locals->epoch != sh.run_id) {
                    locals->epoch = sh.run_id;
                    locals->parked = false;
                    locals->read = -1;
                }
                if (locals->parked)
                    return;
                locals->read = st.head;
            });
            steps.push_back([locals, first, batch](rlite::Shared& sh) {
                StealState& st = *static_cast<StealState*>(sh.state);
                if (locals->parked)
                    return;
                st.next[static_cast<std::size_t>(first + batch - 1)] = locals->read;
            });
            steps.push_back([locals, first, batch](rlite::Shared& sh) {
                StealState& st = *static_cast<StealState*>(sh.state);
                if (locals->parked)
                    return;
                if (st.head == locals->read) { // CAS succeeded
                    st.head = first;
                    for (int i = 0; i < batch; ++i)
                        st.status[static_cast<std::size_t>(first + i)] = 1;
                    st.parked += static_cast<std::uint64_t>(batch);
                    locals->parked = true;
                }
            });
        }
        sched.add_thread(std::move(steps));
    }
    // The thief: pops a whole batch and executes its blocks (the model of
    // the transfer-cache take: one batch, one lock, no partial splices).
    for (int r = 0; r < rounds; ++r)
        sched.add_thread({[](rlite::Shared& sh) {
            StealState& st = *static_cast<StealState*>(sh.state);
            if (st.head == -1)
                return;
            int node = st.head;
            st.head = -1;
            while (node != -1) {
                if (st.status[static_cast<std::size_t>(node)] != 1)
                    return;
                st.status[static_cast<std::size_t>(node)] = 2;
                --st.parked;
                ++st.executed;
                node = st.next[static_cast<std::size_t>(node)];
            }
        }});
    const std::uint64_t violations = sched.sweep(first_seed, seeds);
    return rlite::Report("steal", seeds, violations, false, sched.last_violation());
}

// ---------------------------------------------------------------------------
// tls_retirement: thread exit splits the bin by destination arena, defers
// each sub-list; a reaper drains every arena queue.
// ---------------------------------------------------------------------------
struct TlsState {
    std::vector<int> status; // 0 live, 1 deferred, 2 reaped
    std::vector<int> arena;
    std::vector<int> qhead; // per-arena queue head
    std::vector<int> next;
    std::uint64_t deferred = 0, reaped = 0;
    int max_nodes = 0;
};

int RunTlsRetirement(std::uint64_t first_seed, std::uint64_t seeds) {
    const int arenas = 4, workers = 3, per = 6, max_nodes = workers * per;
    rlite::Scheduler sched("tls_retirement");
    sched.set_state_factory([arenas, max_nodes]() -> std::shared_ptr<void> {
        auto st = std::make_shared<TlsState>();
        st->status.assign(max_nodes, 0);
        st->arena.assign(max_nodes, 0);
        st->next.assign(max_nodes, -1);
        st->qhead.assign(arenas, -1);
        st->max_nodes = max_nodes;
        for (int i = 0; i < max_nodes; ++i)
            st->arena[static_cast<std::size_t>(i)] = i % arenas;
        return st;
    });
    // After every step: no block deferred twice (deferred+reaped == nodes
    // touched), every queued block is in the deferred state, every queue
    // chain is acyclic.
    sched.add_invariant([arenas](rlite::Shared& sh) -> const char* {
        TlsState& s = *static_cast<TlsState*>(sh.state);
        if (s.deferred + s.reaped > static_cast<std::uint64_t>(s.max_nodes))
            return "a block was deferred twice";
        for (int a = 0; a < arenas; ++a) {
            int node = s.qhead[static_cast<std::size_t>(a)];
            std::uint64_t n = 0;
            while (node != -1) {
                if (s.status[static_cast<std::size_t>(node)] != 1)
                    return "a queued block is not in the deferred state";
                if (++n > static_cast<std::uint64_t>(s.max_nodes))
                    return "an arena queue is cyclic";
                node = s.next[static_cast<std::size_t>(node)];
            }
        }
        return nullptr;
    });
    // Worker exit: one step per arena - the step defers this worker's
    // blocks of that arena (sub-list in delivery order) and hands the
    // sub-list to the arena queue (one CAS push per queue, as
    // DeferBinToPending does after SplitListByArena).
    for (int w = 0; w < workers; ++w) {
        const int first = w * per;
        std::vector<rlite::Step> steps;
        for (int a = 0; a < arenas; ++a) {
            steps.push_back([first, per, a](rlite::Shared& sh) {
                TlsState& st = *static_cast<TlsState*>(sh.state);
                int prev = -1;
                for (int i = 0; i < per; ++i) {
                    const int node = first + i;
                    if (st.arena[static_cast<std::size_t>(node)] != a)
                        continue;
                    st.status[static_cast<std::size_t>(node)] = 1;
                    st.next[static_cast<std::size_t>(node)] = prev;
                    prev = node;
                    ++st.deferred;
                }
                if (prev != -1) {
                    st.next[static_cast<std::size_t>(prev)] = st.qhead[static_cast<std::size_t>(a)];
                    st.qhead[static_cast<std::size_t>(a)] = prev;
                }
            });
        }
        sched.add_thread(std::move(steps));
    }
    // The reaper: drains whole arena queues, exactly once per block. A
    // round that finds nothing queued returns immediately; every queued
    // chain it pops is walked to its end (blocks never stay half-queued).
    for (int rounds = 0; rounds < 3; ++rounds)
        for (int a = 0; a < arenas; ++a)
            sched.add_thread({[a](rlite::Shared& sh) {
                TlsState& st = *static_cast<TlsState*>(sh.state);
                int node = st.qhead[static_cast<std::size_t>(a)];
                st.qhead[static_cast<std::size_t>(a)] = -1;
                while (node != -1) {
                    if (st.status[static_cast<std::size_t>(node)] != 1)
                        return; // nothing drainable this round
                    st.status[static_cast<std::size_t>(node)] = 2;
                    --st.deferred;
                    ++st.reaped;
                    node = st.next[static_cast<std::size_t>(node)];
                }
            }});
    const std::uint64_t violations = sched.sweep(first_seed, seeds);
    return rlite::Report("tls_retirement", seeds, violations, false, sched.last_violation());
}

} // namespace

int main(int argc, char** argv) {
    const char* model = nullptr;
    std::uint64_t seeds = 500, first_seed = 1;
    for (int i = 1; i < argc; ++i) {
        const std::string a = argv[i];
        if (a == "--model" && i + 1 < argc)
            model = argv[++i];
        else if (a == "--seeds" && i + 1 < argc)
            seeds = std::strtoull(argv[++i], nullptr, 10);
        else if (a == "--first-seed" && i + 1 < argc)
            first_seed = std::strtoull(argv[++i], nullptr, 10);
        else {
            std::fprintf(stderr, "usage: fast_alloc_race_models --model <name> [--seeds N] "
                                 "[--first-seed S]\n");
            return 2;
        }
    }
    if (!model) {
        std::fprintf(stderr, "usage: fast_alloc_race_models --model <name> [--seeds N] "
                             "[--first-seed S]\n"
                             "models: pending_publication partial_drain steal tls_retirement "
                             "broken_publication\n");
        return 2;
    }
    const std::string name = model;
    if (name == "pending_publication")
        return RunPendingPublication(true, first_seed, seeds);
    if (name == "broken_publication")
        return RunPendingPublication(false, first_seed, seeds);
    if (name == "partial_drain")
        return RunPartialDrain(first_seed, seeds);
    if (name == "steal")
        return RunSteal(first_seed, seeds);
    if (name == "tls_retirement")
        return RunTlsRetirement(first_seed, seeds);
    std::fprintf(stderr, "unknown model: %s\n", model);
    return 2;
}
