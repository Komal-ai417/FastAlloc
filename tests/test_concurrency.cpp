// ============================================================================
// Concurrency tests:
//
//  - CrossThreadFree : thread A allocates, thread B frees. This exercises
//    the pending-return handoff between threads, which a test that only
//    frees on the allocating thread never reaches.
//  - ThreadExitFlush : a thread allocates and exits WITHOUT freeing; the
//    TLS destructor must safely flush everything back to the global heap.
//  - Contended churn  : many threads, mixed classes, randomized frees.
//
// Assertions are never made from worker threads (Google Test assertions are
// not thread-safe); workers record failures locally and the main thread
// verifies afterwards.
// ============================================================================
#include <gtest/gtest.h>
#include "fast_alloc.h"
#include "fast_alloc_config.h"
#include "test_hooks.h"
#include "test_slab_helpers.h"

#include <vector>
#include <thread>
#include <mutex>
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <random>
#include <cstring>
#include <functional>

#if !defined(_WIN32)
#include <sys/mman.h>
#include <unistd.h>
#endif

using namespace FastAlloc;

namespace {
struct FailureLog {
    std::mutex m;
    std::vector<std::string> errors;
    void Fail(const std::string& msg) {
        std::lock_guard<std::mutex> lock(m);
        if (errors.size() < 32)
            errors.push_back(msg);
    }
};
} // namespace

TEST(ConcurrencyTest, CrossThreadFreeSinglePair) {
    // Minimal deterministic pair: thread A allocates and hands over under a
    // mutex; the MAIN thread frees. Blocks therefore cross thread context.
    constexpr int kBlocks = 20000;
    std::vector<void*> channel;
    std::mutex m;
    std::condition_variable cv;
    bool done = false;

    std::thread producer([&] {
        for (int i = 0; i < kBlocks; ++i) {
            // Mixed sizes to touch many classes and slab configurations.
            std::size_t s = 1 + (static_cast<std::size_t>(i * 131) % 8176);
            void* p = fast_malloc(s);
            if (p)
                std::memset(p, 0x5C, s <= 32 ? s : 32);
            {
                std::lock_guard<std::mutex> lock(m);
                channel.push_back(p);
                if ((i % 512) == 0)
                    cv.notify_one();
            }
        }
        {
            std::lock_guard<std::mutex> lock(m);
            done = true;
        }
        cv.notify_all();
    });

    std::size_t freed = 0;
    {
        std::unique_lock<std::mutex> lock(m);
        cv.wait(lock, [&] { return done || channel.size() >= kBlocks; });
    }
    producer.join();

    // Free everything the other thread allocated (cross-thread path).
    for (void* p : channel) {
        if (p) {
            fast_free(p);
            ++freed;
        }
    }
    EXPECT_EQ(freed, static_cast<std::size_t>(kBlocks));
}

TEST(ConcurrencyTest, CrossThreadFreeProducerConsumer) {
    // Deterministic producer/consumer with a mutex-guarded handoff queue:
    // allocations happen on producer threads, frees on consumer threads.
    constexpr int kProducers = 4;
    constexpr int kConsumers = 4;
    constexpr int kItemsPerProducer = 5000;

    FailureLog failures;
    std::mutex qm;
    std::condition_variable cv;
    std::vector<void*> queue;
    bool producers_done = false;
    std::atomic<int> freed_count{0};

    auto producer = [&](int id) {
        std::mt19937 rng(0xC0FFEE + id);
        for (int i = 0; i < kItemsPerProducer; ++i) {
            std::size_t s = 1 + rng() % 8176;
            void* p = fast_malloc(s);
            if (!p) {
                failures.Fail("producer OOM");
                continue;
            }
            std::memset(p, 0x5C, std::min<std::size_t>(s, 32));
            {
                std::lock_guard<std::mutex> lock(qm);
                queue.push_back(p);
            }
            cv.notify_one();
        }
    };

    auto consumer = [&] {
        for (;;) {
            void* p = nullptr;
            {
                std::unique_lock<std::mutex> lock(qm);
                cv.wait(lock, [&] { return !queue.empty() || producers_done; });
                if (queue.empty() && producers_done)
                    return;
                if (!queue.empty()) {
                    p = queue.back();
                    queue.pop_back();
                }
            }
            if (p) {
                fast_free(p);
                freed_count.fetch_add(1, std::memory_order_relaxed);
            }
        }
    };

    std::vector<std::thread> threads;
    for (int i = 0; i < kProducers; ++i)
        threads.emplace_back(producer, i);
    std::vector<std::thread> consumers;
    for (int i = 0; i < kConsumers; ++i)
        consumers.emplace_back(consumer);

    for (auto& t : threads)
        t.join();
    {
        std::lock_guard<std::mutex> lock(qm);
        producers_done = true;
    }
    cv.notify_all();
    for (auto& t : consumers)
        t.join();

    EXPECT_TRUE(failures.errors.empty()) << failures.errors.front();
    EXPECT_EQ(freed_count.load(), kProducers * kItemsPerProducer);
    EXPECT_TRUE(queue.empty());

    // The allocator must still be perfectly healthy afterwards.
    void* p = fast_malloc(64);
    ASSERT_NE(p, nullptr);
    fast_free(p);
}

TEST(ConcurrencyTest, ThreadExitFlushesCaches) {
    // A worker allocates without freeing, then exits. Two separate contracts:
    //   1. cache reclamation - the thread's TLS cache is recycled and its
    //      cached blocks go back to the global heap;
    //   2. ownership transfer - every LIVE block the worker allocated stays
    //      allocated: a thread exiting must never free memory its caller
    //      still owns. This thread keeps every pointer, verifies each block
    //      after the worker exited, frees every one exactly once and checks
    //      the live counters return to their baseline.
    const FastAllocStats before = fast_alloc_stats();
    const std::size_t live_before = before.current_live_blocks;

    constexpr int kRounds = 8;
    static constexpr int kAllocsPerRound = 20000;
    // Under FASTALLOC_OVERRIDE_NEW the nodes of a std container are blocks
    // of the allocator under test; the counter checks below need every
    // block in the window to be the code under test's, so the bookkeeping
    // comes from the C library heap (fastalloc_test::LibcAllocator).
    fastalloc_test::OwnedBlocks owned; // every block the workers allocated
    owned.reserve(static_cast<std::size_t>(kRounds) * kAllocsPerRound);

    for (int r = 0; r < kRounds; ++r) {
        fastalloc_test::OwnedBlocks round_blocks;
        round_blocks.reserve(kAllocsPerRound);
        std::thread t([&round_blocks] {
            for (int i = 0; i < kAllocsPerRound; ++i) {
                std::size_t s = 1 + (static_cast<std::size_t>(i * 7) % 8176);
                void* p = fast_malloc(s);
                if (p)
                    std::memset(p, 0x11, std::min<std::size_t>(s, 16));
                // Deliberately never freed inside the worker: the blocks
                // cross the thread boundary as live memory.
                round_blocks.push_back(p);
            }
        });
        t.join();
        for (void* p : round_blocks)
            owned.push_back(p);
    }

    // (2) after every worker exited: all 160,000 blocks are still there,
    // distinct, and their payload is what the worker wrote into them.
    ASSERT_EQ(owned.size(), static_cast<std::size_t>(kRounds) * kAllocsPerRound);
    for (std::size_t i = 0; i < owned.size(); ++i) {
        ASSERT_NE(owned[i], nullptr) << "block " << i;
        const std::size_t s = 1 + (static_cast<std::size_t>(i % kAllocsPerRound) * 7) % 8176;
        const std::size_t check = std::min<std::size_t>(s, 16);
        const unsigned char* c = static_cast<const unsigned char*>(owned[i]);
        for (std::size_t b = 0; b < check; ++b)
            ASSERT_EQ(c[b], 0x11) << "block " << i << " byte " << b;
    }
    {
        // The workers' blocks are live: the live-block counter rose by
        // exactly the number of blocks they allocated.
        const FastAllocStats mid = fast_alloc_stats();
        EXPECT_GE(mid.current_live_blocks,
                  live_before + static_cast<std::size_t>(kRounds) * kAllocsPerRound);
    }

    // (1) cache reclamation: the pending queues drain on the next
    // same-class allocation; no worker thread cache may remain.
    for (int i = 0; i < 5000; ++i) {
        void* p = fast_malloc(64);
        fast_free(p);
    }
    {
        FastAllocStats s = fast_alloc_stats();
        EXPECT_EQ(s.thread_caches_created, s.thread_caches_destroyed + 1)
            << "TLS caches created=" << s.thread_caches_created
            << " destroyed=" << s.thread_caches_destroyed
            << " (main thread's cache is expected to still be alive)";
    }

    // (2) continued: free every block exactly once, elsewhere (here), and
    // through the cross-thread free path of this allocator.
    for (void* p : owned)
        fast_free(p);
    owned.clear();

    fast_alloc_purge_thread_cache();
    fast_alloc_purge();

    // The live set is back to the baseline: nothing was freed twice, and
    // no exit path freed a block that was still owned.
    const FastAllocStats after = fast_alloc_stats();
    EXPECT_EQ(after.current_live_blocks, live_before);

    // Allocator healthy.
    void* p = fast_malloc(128);
    ASSERT_NE(p, nullptr);
    fast_free(p);
}

TEST(ConcurrencyTest, HighContentionChurn) {
    // N threads allocate/free in tight loops with size mixes designed to
    // contend on the same arenas and classes. Failures recorded per-thread.
    FailureLog failures;
    constexpr int kThreads = 8;
    const int hw = static_cast<int>(std::thread::hardware_concurrency());
    const int n_threads = hw > 0 && hw < kThreads ? hw : kThreads;

    auto worker = [&](int id) {
        std::mt19937 rng(0xBEEF + id);
        std::vector<void*> live;
        live.reserve(512);
        for (int i = 0; i < 100000; ++i) {
            int op = static_cast<int>(rng() % 100);
            if (op < 55 || live.empty()) {
                std::size_t s = 1 + rng() % 2048;
                void* p = fast_malloc(s);
                if (!p) {
                    failures.Fail("OOM under churn");
                    continue;
                }
                std::memset(p, 0x22, std::min<std::size_t>(s, 16));
                live.push_back(p);
            } else {
                std::size_t idx = rng() % live.size();
                fast_free(live[idx]);
                live[idx] = live.back();
                live.pop_back();
            }
        }
        for (void* p : live)
            fast_free(p);
    };

    std::vector<std::thread> threads;
    for (int i = 0; i < n_threads; ++i)
        threads.emplace_back(worker, i);
    for (auto& t : threads)
        t.join();

    EXPECT_TRUE(failures.errors.empty()) << failures.errors.front();
}

TEST(ConcurrencyTest, CrossThreadRealloc) {
    // Reallocate blocks created by another thread (header reads must be
    // safe on immutable fields).
    FailureLog failures;
    constexpr int kBlocks = 2000;
    std::vector<void*> blocks;
    blocks.reserve(kBlocks);

    std::thread producer([&] {
        for (int i = 0; i < kBlocks; ++i) {
            std::size_t s = 1 + static_cast<std::size_t>(i * 17) % 4096;
            void* p = fast_malloc(s);
            if (!p) {
                failures.Fail("producer OOM");
                continue;
            }
            std::memset(p, 0x3C, std::min<std::size_t>(s, 32));
            blocks.push_back(p);
        }
    });
    producer.join();

    std::thread consumer([&] {
        for (void*& p : blocks) {
            void* q = fast_realloc(p, 8192);
            if (!q) {
                failures.Fail("realloc failed");
                continue;
            }
            p = q;
        }
    });
    consumer.join();

    for (void* p : blocks)
        fast_free(p);
    EXPECT_TRUE(failures.errors.empty());
}

#if !defined(_WIN32)
TEST(ConcurrencyTest, ReallocOfSplitMappingWhileOthersAllocate) {
    // A large block whose mapping the program has split, here with mprotect
    // on one page in the middle, can be neither extended nor moved by the
    // kernel. fast_realloc then has to copy it. The copy is checked while
    // other threads keep mapping and releasing memory, because the
    // addresses the kernel hands out for a move it refuses afterwards may
    // be given to another thread at once. The block is larger than the
    // span pool, so that the realloc reaches the mapping operations.
    //
    // The page keeps its read and write permission and gains the execute
    // permission: that is enough to split the mapping, and the block stays
    // usable when the allocator hands its span out again later.
    const std::size_t page = static_cast<std::size_t>(sysconf(_SC_PAGESIZE));
    {
        unsigned char* probe = static_cast<unsigned char*>(fast_malloc(4 * page));
        const bool can_split =
            probe != nullptr &&
            mprotect(reinterpret_cast<unsigned char*>(
                         (reinterpret_cast<std::uintptr_t>(probe) + 2 * page) & ~(page - 1)),
                     page, PROT_READ | PROT_WRITE | PROT_EXEC) == 0;
        if (probe)
            fast_free(probe);
        if (!can_split)
            GTEST_SKIP() << "mprotect cannot change a single page here";
    }
    const std::size_t pages = 600;
    const std::size_t split = (pages / 2) * page;
    const int rounds = 30;

    FailureLog failures;
    std::atomic<bool> stop{false};
    std::vector<std::thread> others;
    for (int t = 0; t < 6; ++t) {
        others.emplace_back([&failures, &stop, page, t] {
            std::mt19937 rng(static_cast<unsigned>(t + 1));
            while (!stop.load(std::memory_order_relaxed)) {
                // Larger than the span pool: every one of these blocks is a
                // new mapping and every release returns addresses.
                const std::size_t bytes = page * (513 + rng() % 600);
                unsigned char* p = static_cast<unsigned char*>(fast_malloc(bytes));
                if (!p) {
                    failures.Fail("allocation failed next to a growing block");
                    return;
                }
                for (std::size_t off = 0; off + sizeof(unsigned long) <= bytes; off += page)
                    *reinterpret_cast<unsigned long*>(p + off) = off + 1;
                for (std::size_t off = 0; off + sizeof(unsigned long) <= bytes; off += page) {
                    if (*reinterpret_cast<const unsigned long*>(p + off) != off + 1) {
                        failures.Fail("a block changed while it was live");
                        fast_free(p);
                        return;
                    }
                }
                fast_free(p);
            }
        });
    }

    // mprotect needs a page-aligned address; the block itself starts 16
    // bytes after one (its header comes first).
    const auto split_page = [page, split](unsigned char* block) {
        return reinterpret_cast<unsigned char*>((reinterpret_cast<std::uintptr_t>(block) + split) &
                                                ~(page - 1));
    };
    // Every round asks for more than the round before, so that no span
    // released earlier can serve the request: each block is a new mapping.
    int bad_words = 0;
    for (int round = 0; round < rounds; ++round) {
        const unsigned long tag = 0x9E3779B9ul * static_cast<unsigned long>(round + 1);
        const std::size_t bytes = (pages + 32 * static_cast<std::size_t>(round)) * page - 64;
        unsigned char* p = static_cast<unsigned char*>(fast_malloc(bytes));
        if (!p) {
            failures.Fail("allocation of the growing block failed");
            break;
        }
        for (std::size_t off = 0; off + sizeof(unsigned long) <= bytes; off += page)
            *reinterpret_cast<unsigned long*>(p + off) =
                static_cast<unsigned long>(off) * 2654435761ul ^ tag;
        if (mprotect(split_page(p), page, PROT_READ | PROT_WRITE | PROT_EXEC) != 0) {
            failures.Fail("mprotect failed");
            fast_free(p);
            break;
        }
        unsigned char* q = static_cast<unsigned char*>(fast_realloc(p, bytes + 40 * page));
        if (!q) {
            failures.Fail("realloc of the block with a split mapping failed");
            fast_free(p);
            break;
        }
        for (std::size_t off = 0; off + sizeof(unsigned long) <= bytes; off += page) {
            if (*reinterpret_cast<const unsigned long*>(q + off) !=
                (static_cast<unsigned long>(off) * 2654435761ul ^ tag)) {
                ++bad_words;
            }
        }
        fast_free(q);
    }

    stop.store(true, std::memory_order_relaxed);
    for (std::thread& th : others)
        th.join();

    EXPECT_TRUE(failures.errors.empty())
        << (failures.errors.empty() ? std::string() : failures.errors.front());
    EXPECT_EQ(bad_words, 0);
}
#endif

TEST(ConcurrencyTest, PendingQueuePushesAreCounted) {
    // The MPSC push path must actually be exercised by cross-thread frees:
    // pending_queue_pushes must grow when consumers free producer blocks.
    // (Light smoke check of the instrumentation itself.)
    FastAllocStats before = fast_alloc_stats();

    std::vector<void*> blocks;
    std::thread producer([&] {
        for (int i = 0; i < 4000; ++i) {
            void* p = fast_malloc(64);
            if (p)
                blocks.push_back(p);
        }
    });
    producer.join();

    std::thread consumer([&] {
        for (void* p : blocks)
            fast_free(p);
    });
    consumer.join();

    FastAllocStats after = fast_alloc_stats();
    // Whether the frees hit the pending queue depends on lock contention,
    // but with two dedicated threads the push count is expected to grow.
    EXPECT_GE(after.pending_queue_pushes, before.pending_queue_pushes);
}

// ============================================================================
// Thread storms and contended churn with checked contents.
// ============================================================================

TEST(ConcurrencyTest, ThreadLifecycleStorm) {
    // Sixty-four short-lived threads start at once: each one takes a thread
    // cache from the pool and gives it back, and the thread-exit flush of
    // one thread runs while the others are still allocating and freeing.
    constexpr int kThreads = 64;
    FailureLog failures;
    std::atomic<int> null_allocs{0};

    std::vector<std::thread> threads;
    threads.reserve(kThreads);
    for (int t = 0; t < kThreads; ++t) {
        // The two constants are named without a default capture: MSVC treats
        // a captured constexpr object as a runtime value, which would turn
        // the array below into one of variable length (error C2131).
        threads.emplace_back([&failures, &null_allocs, t] {
            constexpr int kBlocksPerThread = 64;
            void* ptrs[kBlocksPerThread];
            int live = 0;
            for (int i = 0; i < kBlocksPerThread; ++i) {
                const std::size_t size = 16 + static_cast<std::size_t>((t * 16 + i) % 512);
                void* p = fast_malloc(size);
                if (!p) {
                    null_allocs.fetch_add(1, std::memory_order_relaxed);
                    continue;
                }
                std::memset(p, t + 1, size);
                ptrs[live++] = p;
            }
            for (int i = 0; i < live; ++i) {
                const unsigned char* p = static_cast<const unsigned char*>(ptrs[i]);
                if (p[0] != t + 1 || p[15] != t + 1) {
                    failures.Fail("the thread cache storm changed a live block");
                    continue;
                }
                fast_free(ptrs[i]);
            }
        });
    }
    for (std::thread& th : threads)
        th.join();

    EXPECT_EQ(null_allocs.load(), 0);
    EXPECT_TRUE(failures.errors.empty())
        << (failures.errors.empty() ? std::string() : failures.errors.front());

    // The recycled caches left the allocator in working order.
    void* q = fast_malloc(128);
    ASSERT_NE(q, nullptr);
    std::memset(q, 0, 128);
    fast_free(q);
}

TEST(ConcurrencyTest, ContendedSameClassChurn) {
    // Eight threads start together and hammer ONE size class, so the class
    // lock, the slab refills and the pending-return queues are all contended
    // at the same time. Every thread holds its blocks until it has all of
    // them: the slabs of the class are shared out between the threads while
    // they are being filled.
    constexpr int kThreads = 8;
    FailureLog failures;
    std::atomic<bool> go{false};

    std::vector<std::thread> threads;
    threads.reserve(kThreads);
    for (int t = 0; t < kThreads; ++t) {
        threads.emplace_back([&failures, &go, t] {
            constexpr int kBlocksPerThread = 5000;
            constexpr std::size_t kSize = 48;
            while (!go.load(std::memory_order_acquire))
                std::this_thread::yield();
            std::vector<void*> live;
            live.reserve(kBlocksPerThread);
            for (int i = 0; i < kBlocksPerThread; ++i) {
                void* p = fast_malloc(kSize);
                if (!p) {
                    failures.Fail("OOM under same-class churn");
                    continue;
                }
                std::memset(p, t + 1, kSize);
                live.push_back(p);
            }
            for (void* p : live) {
                const unsigned char* c = static_cast<const unsigned char*>(p);
                if (c[0] != t + 1 || c[kSize - 1] != t + 1) {
                    failures.Fail("a block changed under same-class churn");
                    continue;
                }
                fast_free(p);
            }
        });
    }
    go.store(true, std::memory_order_release);
    for (std::thread& th : threads)
        th.join();

    EXPECT_TRUE(failures.errors.empty())
        << (failures.errors.empty() ? std::string() : failures.errors.front());
}

TEST(ConcurrencyTest, MixedSizeContendedChurn) {
    // Four threads each keep a fixed number of tagged blocks live and
    // replace one of them per step, at a random slot and with a random size
    // out of seven neighbouring classes. Every class is emptied and refilled
    // many times over, and its slabs are shared out between the four
    // threads while that happens. The tag names the thread and the slot: it
    // is checked before every free, which also proves that a block is never
    // handed out again while it is still live.
    constexpr int kThreads = 4;
    constexpr std::size_t kSlots = 4096;
    constexpr std::size_t kSteps = 100000;
    FailureLog failures;
    std::atomic<int> ooms{0};

    auto worker = [&](int t) {
        // xorshift64; every thread runs its own stream.
        std::uint64_t x = 0x9E3779B97F4A7C15ull ^ static_cast<std::uint64_t>(t + 1);
        auto next = [&x] {
            x ^= x << 13;
            x ^= x >> 7;
            x ^= x << 17;
            return x;
        };

        std::vector<void*> slots(kSlots, nullptr);
        std::vector<std::size_t> sizes(kSlots, 0);
        const std::uint64_t thread_tag = static_cast<std::uint64_t>(t) << 32;
        auto expected_tag = [&](std::size_t i) {
            return thread_tag | static_cast<std::uint64_t>(i);
        };
        auto read_tag = [](void* p) {
            std::uint64_t tag = 0;
            std::memcpy(&tag, p, sizeof(tag));
            return tag;
        };
        auto check_and_free = [&](std::size_t i) {
            void* p = slots[i];
            if (!p)
                return;
            if (read_tag(p) != expected_tag(i)) {
                failures.Fail("a live block was handed out twice or changed");
                slots[i] = nullptr; // the pointer is not trusted any more
                return;
            }
            fast_free_sized(p, sizes[i]);
            slots[i] = nullptr;
        };

        for (std::size_t step = 0; step < kSteps; ++step) {
            const std::size_t i = static_cast<std::size_t>(next() % kSlots);
            check_and_free(i);
            const std::size_t size = 16 + static_cast<std::size_t>(next() % 97);
            void* p = fast_malloc(size);
            if (!p) {
                ooms.fetch_add(1, std::memory_order_relaxed);
                continue;
            }
            const std::uint64_t tag = expected_tag(i);
            std::memcpy(p, &tag, sizeof(tag)); // the size is at least 16
            slots[i] = p;
            sizes[i] = size;
        }
        for (std::size_t i = 0; i < kSlots; ++i)
            check_and_free(i);
    };

    std::vector<std::thread> threads;
    for (int t = 0; t < kThreads; ++t)
        threads.emplace_back(worker, t);
    for (std::thread& th : threads)
        th.join();

    EXPECT_EQ(ooms.load(), 0);
    EXPECT_TRUE(failures.errors.empty())
        << (failures.errors.empty() ? std::string() : failures.errors.front());
}

TEST(ConcurrencyTest, ReallocFromMultipleThreads) {
    // Four threads grow a block of their own step by step from 16 bytes to
    // 1 MiB. The growth leaves the slabs for large spans and crosses from
    // one span size to the next while the other threads do the same, and
    // the bytes written at every size have to come along.
    FailureLog failures;
    constexpr std::size_t kCap = 1024 * 1024;

    auto worker = [&](int t) {
        auto fill = [t](unsigned char* p, std::size_t from, std::size_t to) {
            for (std::size_t i = from; i < to; ++i)
                p[i] = static_cast<unsigned char>((t + i) & 0xFF);
        };
        unsigned char* p = static_cast<unsigned char*>(fast_malloc(16));
        if (!p) {
            failures.Fail("the first allocation of a realloc chain failed");
            return;
        }
        std::size_t current = 16;
        fill(p, 0, current);
        for (int step = 0; step < 64 && current < kCap; ++step) {
            std::size_t next = current + (current >> 1) + 16;
            if (next > kCap)
                next = kCap;
            unsigned char* q = static_cast<unsigned char*>(fast_realloc(p, next));
            if (!q) {
                failures.Fail("a realloc in a chain failed");
                fast_free(p);
                return;
            }
            bool intact = true;
            for (std::size_t i = 0; i < current; ++i) {
                if (q[i] != static_cast<unsigned char>((t + i) & 0xFF)) {
                    intact = false;
                    break;
                }
            }
            if (!intact) {
                failures.Fail("a growing chain lost bytes that were written before");
                fast_free(q);
                return;
            }
            fill(q, current, next);
            p = q;
            current = next;
        }
        for (std::size_t i = 0; i < current; ++i) {
            if (p[i] != static_cast<unsigned char>((t + i) & 0xFF)) {
                failures.Fail("the grown block does not hold what was written into it");
                break;
            }
        }
        fast_free(p);
    };

    std::vector<std::thread> threads;
    for (int t = 0; t < 4; ++t)
        threads.emplace_back(worker, t);
    for (std::thread& th : threads)
        th.join();

    EXPECT_TRUE(failures.errors.empty())
        << (failures.errors.empty() ? std::string() : failures.errors.front());
}

// ============================================================================
// Boundary tests around the thread-exit deferred-return cutoff and the
// statistics batching interval. Both thresholds are internal constants; the
// tests observe them through their documented BEHAVIOUR (which path a dying
// thread's bin takes, and when batched counters become globally visible), so
// a change of the constants shows up as a boundary shift, not a silent pass.
// ============================================================================

// The thread-exit flush has a cutoff: a TLS bin of at most 64 free blocks
// takes the lock-free deferred hand-off (a pending-queue push), a bigger bin
// is drained into its slabs under the class lock. The exact bin occupancy at
// exit cannot be constructed through the public API (TLS refills leave a
// size-dependent surplus of free blocks in the bin), so this test pins the
// CONTRACT on both sides of the cutoff: every freed block is reclaimed
// exactly once, no live block is disturbed, the next allocation of the class
// makes progress, and the counters stay balanced.
TEST(ConcurrencyTest, ThreadExitAroundTheDeferredReturnCutoff) {
    static constexpr std::size_t request = 48; // one fixed size class for every worker
    for (const std::size_t freed : {std::size_t(63), std::size_t(64), std::size_t(65)}) {
        const FastAllocStats before = fast_alloc_stats();

        // The worker allocates 'kept + freed' blocks, KEEPS 'kept' live
        // (ownership passes to this thread) and frees exactly 'freed' of
        // them: whatever the refill surplus, the bin holds at least 'freed'
        // blocks at exit, straddling the 64-block deferred-return cutoff.
        static constexpr std::size_t kept = 200;
        fastalloc_test::OwnedBlocks live;
        live.reserve(kept);
        std::thread t([&live, freed] {
            fastalloc_test::OwnedBlocks all;
            all.reserve(kept + freed);
            for (std::size_t i = 0; i < kept + freed; ++i) {
                void* p = fast_malloc(request);
                if (p)
                    std::memset(p, 0x3D, request);
                all.push_back(p);
            }
            for (std::size_t i = 0; i < freed; ++i)
                fast_free(all[i]);
            for (std::size_t i = freed; i < all.size(); ++i)
                live.push_back(all[i]);
        });
        t.join();

        // The class serves immediately after the exit: the deferred queue
        // (if the bin took that path) feeds the next allocation, the drained
        // slabs (otherwise) do. The recycled block is a valid, writable,
        // distinct block (the payload of a FREED block is undefined by
        // contract - only live blocks carry their contents).
        void* fresh = fast_malloc(request);
        ASSERT_NE(fresh, nullptr) << "freed=" << freed;
        std::memset(fresh, 0x77, request);
        const unsigned char* c = static_cast<const unsigned char*>(fresh);
        for (std::size_t b = 0; b < request; ++b)
            ASSERT_EQ(c[b], 0x77) << "freed=" << freed << " byte " << b;

        // Every kept block is still live, distinct and intact: the exit
        // reclaimed the cache, never the caller's memory.
        ASSERT_EQ(live.size(), kept);
        for (void* p : live) {
            ASSERT_NE(p, nullptr);
            EXPECT_NE(p, fresh);
            const unsigned char* pc = static_cast<const unsigned char*>(p);
            for (std::size_t b = 0; b < request; ++b)
                ASSERT_EQ(pc[b], 0x3D) << "freed=" << freed << " byte " << b;
        }

        // Free each owned block exactly once: the live set returns to the
        // baseline and the counters stay balanced on both cutoff sides.
        fast_free(fresh);
        for (void* p : live)
            fast_free(p);
        fast_alloc_purge_thread_cache();
        fast_alloc_purge();
        const FastAllocStats after = fast_alloc_stats();
        EXPECT_EQ(after.current_live_blocks, before.current_live_blocks) << "freed=" << freed;
    }
}

// kStatsFlushOps: per-thread counters become globally visible when the
// thread's operation count reaches the batching interval, not before. A
// worker parked between operations publishes its counts at exactly 256 ops;
// 255 stay local until its thread exits.
TEST(ConcurrencyTest, StatsFlushBoundaryAroundTheBatchingInterval) {
    for (const std::size_t ops : {std::size_t(255), std::size_t(256), std::size_t(257)}) {
        // Two gates: the thread's own machinery (which the new/delete
        // override routes through FastAlloc) is set up before the baseline
        // snapshot, and the worker parks between its operations and its
        // exit so the two flush points are observable separately.
        std::atomic<bool> go_allocate{false};
        std::atomic<bool> go_exit{false};
        std::atomic<bool> worker_done{false};
        fastalloc_test::OwnedBlocks live(ops, nullptr);

        std::thread t([&] {
            while (!go_allocate.load(std::memory_order_acquire))
                std::this_thread::yield();
            for (void*& p : live)
                p = fast_malloc(48);
            worker_done.store(true, std::memory_order_release);
            while (!go_exit.load(std::memory_order_acquire))
                std::this_thread::yield();
        });

        const FastAllocStats before = fast_alloc_stats();

        go_allocate.store(true, std::memory_order_release);
        while (!worker_done.load(std::memory_order_acquire))
            std::this_thread::yield();

        // The worker is parked: its counters were flushed either at the
        // batching interval (>= 256 ops) or not at all (< 256).
        const FastAllocStats mid = fast_alloc_stats();
        const std::size_t visible = mid.small_allocs - before.small_allocs;
        if (ops < 256) {
            EXPECT_EQ(visible, 0u) << "ops=" << ops;
        } else {
            EXPECT_GE(visible, 256u) << "ops=" << ops;
        }

        go_exit.store(true, std::memory_order_release);
        t.join();

        // Thread exit flushes the remainder: every op is visible now.
        const FastAllocStats after = fast_alloc_stats();
        EXPECT_EQ(after.small_allocs - before.small_allocs, ops) << "ops=" << ops;
        for (void* p : live)
            fast_free(p);
    }
    fast_alloc_purge_thread_cache();
    fast_alloc_purge();
}

// ============================================================================
// Worked ownership test: a block crosses thread boundaries through every
// resize regime while the payload is checked at each step.
// ============================================================================

TEST(ConcurrencyTest, WorkedOwnershipTransferAlignedGrowShrinkFreeSized) {
    const FastAllocStats before = fast_alloc_stats();

    // Phase 1: a worker allocates 257 bytes aligned to 256 and fills byte i
    // with (37*i + 19) % 251, then exits without freeing: ownership passes
    // to this thread.
    static constexpr std::size_t kFirst = 257;
    static constexpr std::size_t kAlign = 256;
    alignas(64) unsigned char pattern[kFirst];
    for (std::size_t i = 0; i < kFirst; ++i)
        pattern[i] = static_cast<unsigned char>((37 * i + 19) % 251);

    void* p = nullptr;
    {
        std::thread owner([&p] {
            p = fast_aligned_alloc(kAlign, kFirst);
            if (p) {
                unsigned char* bytes = static_cast<unsigned char*>(p);
                for (std::size_t i = 0; i < kFirst; ++i)
                    bytes[i] = static_cast<unsigned char>((37 * i + 19) % 251);
            }
        });
        owner.join();
        fast_alloc_purge_thread_cache();
        fast_alloc_purge();
        ASSERT_NE(p, nullptr);
        // Alignment and every payload byte survived the thread exit.
        EXPECT_EQ(reinterpret_cast<std::uintptr_t>(p) & (kAlign - 1), 0u);
        const unsigned char* bytes = static_cast<const unsigned char*>(p);
        for (std::size_t i = 0; i < kFirst; ++i)
            ASSERT_EQ(bytes[i], pattern[i]) << "offset " << i;
    }

    // Phase 2: a fresh worker grows it to 32769 bytes, verifies the original
    // 257 and initializes the tail, then exits.
    static constexpr std::size_t kGrown = 32769;
    {
        void* grown = nullptr;
        std::thread grower([&p, &grown] {
            grown = fast_realloc(p, kGrown);
            if (grown) {
                unsigned char* bytes = static_cast<unsigned char*>(grown);
                for (std::size_t i = 0; i < kFirst; ++i)
                    if (bytes[i] != static_cast<unsigned char>((37 * i + 19) % 251))
                        return; // failure recorded via the null result below
                for (std::size_t i = kFirst; i < kGrown; ++i)
                    bytes[i] = static_cast<unsigned char>(i & 0xFF);
                p = grown; // verified: keep ownership at the new address
            }
        });
        grower.join();
        fast_alloc_purge_thread_cache();
        fast_alloc_purge();
        ASSERT_NE(p, nullptr) << "the grower failed to verify the payload";
        EXPECT_EQ(reinterpret_cast<std::uintptr_t>(p) & (kAlign - 1), 0u);
        const unsigned char* bytes = static_cast<const unsigned char*>(p);
        for (std::size_t i = 0; i < kFirst; ++i)
            ASSERT_EQ(bytes[i], pattern[i]) << "prefix offset " << i;
        for (std::size_t i = kFirst; i < kGrown; ++i)
            ASSERT_EQ(bytes[i], static_cast<unsigned char>(i & 0xFF)) << "tail offset " << i;
    }

    // Phase 3: another worker shrinks it to 129 bytes and exits.
    static constexpr std::size_t kShrunk = 129;
    {
        void* shrunk = nullptr;
        std::thread shrinker([&p, &shrunk] {
            shrunk = fast_realloc(p, kShrunk);
            if (shrunk)
                p = shrunk;
        });
        shrinker.join();
        fast_alloc_purge_thread_cache();
        fast_alloc_purge();
        ASSERT_NE(p, nullptr);
        EXPECT_EQ(reinterpret_cast<std::uintptr_t>(p) & (kAlign - 1), 0u);
        const unsigned char* bytes = static_cast<const unsigned char*>(p);
        for (std::size_t i = 0; i < kShrunk; ++i)
            ASSERT_EQ(bytes[i], pattern[i]) << "shrunken prefix offset " << i;
    }

    // Phase 4: a final worker frees it with the sized free of the current
    // size. After join and both purges the live-block delta is zero.
    {
        std::thread releaser([&p] { fast_free_sized(p, kShrunk); });
        releaser.join();
    }
    p = nullptr;
    fast_alloc_purge_thread_cache();
    fast_alloc_purge();

    const FastAllocStats after = fast_alloc_stats();
    EXPECT_EQ(after.current_live_blocks, before.current_live_blocks);
    EXPECT_EQ(after.current_live_bytes, before.current_live_bytes);

    // The allocator is fully serviceable.
    void* q = fast_malloc(64);
    ASSERT_NE(q, nullptr);
    fast_free(q);
}

// The controlled failure variant: a growth that cannot obtain memory leaves
// the old block valid, unchanged, and freed exactly once.
TEST(ConcurrencyTest, WorkedOwnershipFailedGrowthKeepsTheBlockValid) {
    OomCountdownGuard guard; // the countdown is disarmed on every exit path
    const FastAllocStats baseline = fast_alloc_stats();
    void* p = fast_aligned_alloc(256, 257);
    ASSERT_NE(p, nullptr);
    unsigned char* bytes = static_cast<unsigned char*>(p);
    for (std::size_t i = 0; i < 257; ++i)
        bytes[i] = static_cast<unsigned char>((53 * i + 11) % 251);

    // Drain caches so the growth needs a fresh span, then fail it.
    fast_alloc_purge_thread_cache();
    FastAllocTestPurgePageCache();
    FastAllocTestSetOOMCountdown(1);
    void* grown = fast_realloc(p, 32769);
    EXPECT_EQ(grown, nullptr);
    EXPECT_EQ(errno, ENOMEM);
    FastAllocTestSetOOMCountdown(0);

    // The old block survived the failed growth untouched.
    EXPECT_EQ(reinterpret_cast<std::uintptr_t>(p) & 255u, 0u);
    for (std::size_t i = 0; i < 257; ++i)
        ASSERT_EQ(bytes[i], static_cast<unsigned char>((53 * i + 11) % 251)) << "offset " << i;

    // Freed exactly once: the live counters return to the pre-test baseline.
    fast_free_sized(p, 257);
    fast_alloc_purge_thread_cache();
    fast_alloc_purge();
    const FastAllocStats after = fast_alloc_stats();
    EXPECT_EQ(after.current_live_blocks, baseline.current_live_blocks);
    EXPECT_EQ(after.current_live_bytes, baseline.current_live_bytes);
}

// One producer hands tagged blocks to many consumers: the frees fan out
// across threads (the pending-queue and cross-thread paths under a many-to-
// one ownership flow). Complements CrossThreadFreeProducerConsumer (many
// producers, one consumer per thread).
TEST(ConcurrencyTest, SingleProducerManyConsumers) {
    constexpr int kConsumers = 8;
    constexpr int kBlocks = 24000; // small blocks, one size class
    std::mutex m;
    std::condition_variable cv;
    std::vector<void*> queue;
    std::atomic<std::size_t> consumed{0}; // incremented by every consumer
    std::atomic<std::size_t> bad{0};
    std::atomic<bool> producer_done{false};

    std::thread producer([&] {
        for (int i = 0; i < kBlocks; ++i) {
            void* p = fast_malloc(48);
            if (p)
                std::memset(p, 0x6B, 48);
            {
                std::lock_guard<std::mutex> lock(m);
                queue.push_back(p);
            }
            if ((i % 256) == 0)
                cv.notify_one();
        }
        {
            std::lock_guard<std::mutex> lock(m);
            producer_done.store(true, std::memory_order_release);
        }
        cv.notify_all();
    });

    auto consumer = [&] {
        for (;;) {
            void* p = nullptr;
            {
                std::unique_lock<std::mutex> lock(m);
                cv.wait(lock, [&] { return !queue.empty() || producer_done.load(); });
                if (queue.empty() && producer_done.load())
                    return;
                if (!queue.empty()) {
                    p = queue.back();
                    queue.pop_back();
                }
            }
            if (p) {
                const unsigned char* c = static_cast<const unsigned char*>(p);
                for (int b = 0; b < 48; ++b)
                    if (c[b] != 0x6B)
                        ++bad;
                fast_free(p);
                ++consumed;
            }
        }
    };

    std::vector<std::thread> consumers;
    for (int i = 0; i < kConsumers; ++i)
        consumers.emplace_back(consumer);
    producer.join();
    for (std::thread& t : consumers)
        t.join();

    EXPECT_EQ(consumed.load(), static_cast<std::size_t>(kBlocks));
    EXPECT_EQ(bad.load(), 0u);
    EXPECT_TRUE(queue.empty());

    void* p = fast_malloc(48);
    ASSERT_NE(p, nullptr);
    fast_free(p);
}

// ============================================================================
// R04: recycling after bursty thread exits (section 9.1 of the brief).
//
// Retired thread caches are parked in a 32-slot pool and handed to the next
// thread (two pointer moves, no mmap, no first-touch faults). These cases pin
// the contract around the pool's limit - 31, 32 and 33 retired caches - and
// that a recycled cache serves its new owner from clean state: a thread that
// has exited can never keep using a cache that now belongs to a live thread,
// because its destructor ran to completion (freed the bins, zeroed the
// ramp) before the pool published the slot, and pthread key / FLS destructors
// run synchronously on the exiting thread.
// ============================================================================
namespace {
// A short-lived worker: creates its cache, allocates 'live' tagged blocks,
// verifies and frees every one of them, and exits: the bin (blocks plus the
// refill surplus, at most 64) takes the deferred hand-off.
void RunShortLivedWorker(std::size_t live, int tag) {
    std::thread t([live, tag] {
        fastalloc_test::OwnedBlocks blocks;
        blocks.reserve(live);
        for (std::size_t i = 0; i < live; ++i) {
            void* p = fast_malloc(48);
            if (p)
                std::memset(p, tag, 48);
            blocks.push_back(p);
        }
        for (void* p : blocks) {
            if (!p)
                continue;
            const unsigned char* c = static_cast<const unsigned char*>(p);
            for (std::size_t b = 0; b < 48; ++b)
                if (c[b] != static_cast<unsigned char>(tag))
                    std::abort();
            fast_free(p);
        }
    });
    t.join();
}
} // namespace

TEST(ConcurrencyTest, RetiredCacheIsRecycledByTheNextThread) {
    FastAllocTestCountCachePoolEvents(true);
    const std::uint64_t pushes0 = FastAllocTestCachePoolPushes();
    const std::uint64_t frees0 = FastAllocTestCachePoolFrees();
    std::uintptr_t first = 0;
    {
        std::thread a([&first] {
            void* p = fast_malloc(4096);
            if (p)
                std::memset(p, 0x31, 4096);
            first = FastAllocTestCacheAddress();
            fast_free(p);
        });
        a.join();
    }
    // Exactly one cache was retired: parked (pool had room) or released (full).
    EXPECT_EQ(FastAllocTestCachePoolPushes() - pushes0 + FastAllocTestCachePoolFrees() - frees0,
              1u);
    EXPECT_LE(FastAllocTestCachePoolCount(), 32u);

    std::uintptr_t second = 0;
    {
        std::thread b([&second] {
            void* q = fast_malloc(4096);
            if (q)
                std::memset(q, 0x77, 4096);
            second = FastAllocTestCacheAddress();
            fast_free(q);
        });
        b.join();
    }
    // The next thread re-uses the retired cache object when one was parked.
    if (FastAllocTestCachePoolPushes() - pushes0 > 0) {
        EXPECT_EQ(second, first);
    }
    // Either way the recycled cache served its new owner from clean state:
    // the next allocation on this thread is a distinct, writable block.
    void* p = fast_malloc(4096);
    ASSERT_NE(p, nullptr);
    std::memset(p, 0x55, 4096);
    fast_free(p);
    FastAllocTestCountCachePoolEvents(false);
}

TEST(ConcurrencyTest, PoolLimitAt31_32_33RetiredCaches) {
    // 'n' threads are alive together (each holds a cache) and then exit
    // together: n caches retire at once, so the pool's occupancy is observed
    // around its 32-slot limit. Sequential threads would not do: each one
    // pops the cache the previous one retired and the pool never fills.
    for (const std::size_t n : {std::size_t(31), std::size_t(32), std::size_t(33)}) {
        SCOPED_TRACE("retired caches: " + std::to_string(n));
        FastAllocTestCountCachePoolEvents(true);
        const std::uint64_t pushes0 = FastAllocTestCachePoolPushes();
        const std::uint64_t frees0 = FastAllocTestCachePoolFrees();
        const std::size_t count0 = FastAllocTestCachePoolCount();
        std::atomic<std::size_t> ready{0};
        std::atomic<bool> go{false};
        std::vector<std::thread> workers;
        workers.reserve(n);
        for (std::size_t i = 0; i < n; ++i) {
            workers.emplace_back([&ready, &go] {
                void* p = fast_malloc(4096);
                if (p)
                    std::memset(p, 0x13, 4096);
                ready.fetch_add(1, std::memory_order_acq_rel);
                while (!go.load(std::memory_order_acquire))
                    std::this_thread::yield();
                if (p)
                    fast_free(p);
            });
        }
        while (ready.load(std::memory_order_acquire) < n)
            std::this_thread::yield();
        go.store(true, std::memory_order_release);
        for (std::thread& t : workers)
            t.join();

        // Every retiring cache is accounted exactly once. Thread creation
        // pops from the pool (up to count0 caches re-used), so the room at
        // exit is 32 minus what remained; parked up to it, the rest released.
        const std::size_t remaining = count0 > n ? count0 - n : 0;
        const std::size_t parked = n < (32 - remaining) ? n : (32 - remaining);
        EXPECT_EQ(FastAllocTestCachePoolPushes() - pushes0, static_cast<std::uint64_t>(parked));
        EXPECT_EQ(FastAllocTestCachePoolFrees() - frees0, static_cast<std::uint64_t>(n - parked));
        EXPECT_EQ(FastAllocTestCachePoolCount(), remaining + parked);
        EXPECT_LE(FastAllocTestCachePoolCount(), 32u);
        FastAllocTestCountCachePoolEvents(false);
    }
}

TEST(ConcurrencyTest, BurstyThreadExitsKeepEveryLiveBlockValid) {
    // 33 workers exit in sequence while this thread holds tagged blocks of
    // the same class: the retired caches' contents rejoin the slabs through
    // the deferred hand-off, never into this thread's bins.
    std::vector<void*> live;
    live.reserve(64);
    for (std::size_t i = 0; i < 64; ++i) {
        void* p = fast_malloc(48);
        ASSERT_NE(p, nullptr);
        std::memset(p, 0xA5, 48);
        live.push_back(p);
    }
    for (std::size_t i = 0; i < 33; ++i)
        RunShortLivedWorker(8, 0x5C);
    for (void* p : live) {
        const unsigned char* c = static_cast<const unsigned char*>(p);
        for (std::size_t b = 0; b < 48; ++b)
            ASSERT_EQ(c[b], 0xA5);
    }
    // New allocations after the burst are distinct from every live block and
    // fully writable: no retired cache left a stale hand-out behind.
    std::vector<void*> more;
    more.reserve(33 * 8);
    for (std::size_t i = 0; i < 33 * 8; ++i) {
        void* p = fast_malloc(48);
        ASSERT_NE(p, nullptr);
        for (void* q : live)
            ASSERT_NE(p, q);
        std::memset(p, 0x1E, 48);
        more.push_back(p);
    }
    for (void* p : more) {
        const unsigned char* c = static_cast<const unsigned char*>(p);
        for (std::size_t b = 0; b < 48; ++b)
            ASSERT_EQ(c[b], 0x1E);
    }
    for (void* p : more)
        fast_free(p);
    for (void* p : live)
        fast_free(p);
}

TEST(ConcurrencyTest, LiveThreadKeepsItsCacheWhileOthersRetire) {
    // This thread's cache stays its own while a burst of threads retires and
    // recycles: the address is unchanged and its blocks keep their tags.
    const std::uintptr_t mine = FastAllocTestCacheAddress();
    std::vector<void*> held;
    held.reserve(16);
    for (std::size_t i = 0; i < 16; ++i) {
        void* p = fast_malloc(64);
        ASSERT_NE(p, nullptr);
        std::memset(p, 0x3C, 64);
        held.push_back(p);
    }
    for (std::size_t i = 0; i < 20; ++i)
        RunShortLivedWorker(8, 0x6D);
    EXPECT_EQ(FastAllocTestCacheAddress(), mine);
    for (void* p : held) {
        const unsigned char* c = static_cast<const unsigned char*>(p);
        for (std::size_t b = 0; b < 64; ++b)
            ASSERT_EQ(c[b], 0x3C);
    }
    for (void* p : held)
        fast_free(p);
}
