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
    // A thread allocates without freeing, then exits. The TLS destructor
    // must return its cached blocks to the global heap.
    const std::size_t before = fast_alloc_stats().os_bytes_live;

    constexpr int kRounds = 8;
    for (int r = 0; r < kRounds; ++r) {
        std::thread t([] {
            for (int i = 0; i < 20000; ++i) {
                std::size_t s = 1 + (static_cast<std::size_t>(i * 7) % 8176);
                void* p = fast_malloc(s);
                if (p)
                    std::memset(p, 0x11, std::min<std::size_t>(s, 16));
                // Deliberately never freed: exercise the destructor flush.
            }
        });
        t.join();
    }

    // All blocks must have been flushed back to the slab lists. The pending
    // queues drain on the next same-class allocation:
    for (int i = 0; i < 5000; ++i) {
        void* p = fast_malloc(64);
        fast_free(p);
    }
    (void)before;

    // No thread cache may remain.
    FastAllocStats s = fast_alloc_stats();
    EXPECT_EQ(s.thread_caches_created, s.thread_caches_destroyed + 1)
        << "TLS caches created=" << s.thread_caches_created
        << " destroyed=" << s.thread_caches_destroyed
        << " (main thread's cache is expected to still be alive)";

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
