// ============================================================================
// Randomized stress / soak test with full pattern verification.
// Deterministic (fixed seed): every allocation is filled with a
// position-dependent pattern and re-verified before free. Any routing,
// double-handout or metadata-corruption bug shows up here.
//
// Run under ASan/TSan/UBSan in CI (see .github/workflows/ci.yml).
// ============================================================================
#include <gtest/gtest.h>
#include "fast_alloc.h"
#include "fast_alloc_config.h"

#include <vector>
#include <atomic>
#include <random>
#include <cstring>
#include <cstdint>
#include <thread>
#include <utility>

using namespace FastAlloc;

namespace {

constexpr unsigned char PatternByte(std::size_t seed, std::size_t i) {
    return static_cast<unsigned char>((seed * 2654435761u + i * 40503u) >> 8);
}

struct LiveBlock {
    void* ptr;
    std::size_t size;
    std::size_t seed;
};

void StressRound(unsigned base_seed, int ops, std::size_t max_live, std::size_t max_size,
                 int realloc_prob) {
    std::mt19937 rng(base_seed);
    std::vector<LiveBlock> live;
    live.reserve(max_live);

    for (int op = 0; op < ops; ++op) {
        int action = static_cast<int>(rng() % 100);
        if (live.size() >= max_live)
            action = 90; // force free/verify
        if (live.empty())
            action = 0; // must allocate

        if (action < 60) {
            std::size_t s = 1 + rng() % max_size;
            void* p = fast_malloc(s);
            ASSERT_NE(p, nullptr);
            std::size_t seed = rng();
            unsigned char* c = static_cast<unsigned char*>(p);
            for (std::size_t i = 0; i < s; ++i)
                c[i] = PatternByte(seed, i);
            live.push_back({p, s, seed});
        } else if (action < 60 + realloc_prob) {
            std::size_t idx = rng() % live.size();
            LiveBlock& b = live[idx];
            std::size_t ns = 1 + rng() % max_size;
            void* np = fast_realloc(b.ptr, ns);
            ASSERT_NE(np, nullptr);
            // Old prefix must survive.
            unsigned char* c = static_cast<unsigned char*>(np);
            std::size_t check = b.size < ns ? b.size : ns;
            for (std::size_t i = 0; i < check; ++i) {
                ASSERT_EQ(c[i], PatternByte(b.seed, i)) << "realloc pattern broken at " << i;
            }
            std::size_t nseed = rng();
            for (std::size_t i = 0; i < ns; ++i)
                c[i] = PatternByte(nseed, i);
            b.ptr = np;
            b.size = ns;
            b.seed = nseed;
        } else {
            std::size_t idx = rng() % live.size();
            LiveBlock b = live[idx];
            live[idx] = live.back();
            live.pop_back();
            // Verify the FULL pattern before freeing.
            unsigned char* c = static_cast<unsigned char*>(b.ptr);
            for (std::size_t i = 0; i < b.size; ++i) {
                ASSERT_EQ(c[i], PatternByte(b.seed, i))
                    << "block corrupted before free at offset " << i;
            }
            fast_free(b.ptr);
        }
    }
    for (LiveBlock b : live)
        fast_free(b.ptr);
}

} // namespace

TEST(StressTest, SmallBlockChurn) {
    StressRound(0xDEADBEEF, 30000, 512, 256, 0);
}

TEST(StressTest, MixedClasses) {
    StressRound(0x5EED1, 30000, 1024, 8176, 0);
}

TEST(StressTest, WithRealloc) {
    StressRound(0xABCDEF, 20000, 512, 8176, 20);
}

TEST(StressTest, LargeBlockChurn) {
    StressRound(0xFEED2, 3000, 64, 2 * 1024 * 1024, 10);
}

TEST(StressTest, MultithreadedSoak) {
    // Multiple threads running independent pattern-verified churns. Each
    // thread uses its own storage (no cross-thread sharing here - the
    // dedicated cross-thread tests cover that).
    const int kThreads = 4;
    std::atomic<int> failures{0};

    auto worker = [&](unsigned seed) {
        std::mt19937 rng(seed);
        std::vector<LiveBlock> live;
        live.reserve(256);
        for (int op = 0; op < 20000; ++op) {
            int action = static_cast<int>(rng() % 100);
            if (live.size() >= 256)
                action = 90;
            if (live.empty())
                action = 0;
            if (action < 60) {
                std::size_t s = 1 + rng() % 8176;
                void* p = fast_malloc(s);
                if (!p) {
                    ++failures;
                    continue;
                }
                std::size_t sd = rng();
                unsigned char* c = static_cast<unsigned char*>(p);
                for (std::size_t i = 0; i < s; ++i)
                    c[i] = PatternByte(sd, i);
                live.push_back({p, s, sd});
            } else {
                std::size_t idx = rng() % live.size();
                LiveBlock b = live[idx];
                live[idx] = live.back();
                live.pop_back();
                unsigned char* c = static_cast<unsigned char*>(b.ptr);
                bool ok = true;
                for (std::size_t i = 0; i < b.size; ++i) {
                    if (c[i] != PatternByte(b.seed, i)) {
                        ok = false;
                        break;
                    }
                }
                if (!ok)
                    ++failures;
                fast_free(b.ptr);
            }
        }
        for (LiveBlock b : live)
            fast_free(b.ptr);
    };

    std::vector<std::thread> threads;
    for (int i = 0; i < kThreads; ++i) {
        threads.emplace_back(worker, 0x1000u + static_cast<unsigned>(i));
    }
    for (auto& t : threads)
        t.join();

    EXPECT_EQ(failures.load(), 0);
}

TEST(StressTest, FreeInReverseOrder) {
    // LIFO free pattern: entire slabs empty at once, exercising the
    // "slab becomes empty -> return to OS" path heavily.
    std::vector<void*> ptrs;
    for (int i = 0; i < 20000; ++i) {
        void* p = fast_malloc(64);
        ASSERT_NE(p, nullptr);
        *static_cast<uint64_t*>(p) = i;
        ptrs.push_back(p);
    }
    for (std::size_t i = ptrs.size(); i-- > 0;) {
        fast_free(ptrs[i]);
    }
}

TEST(StressTest, InterleavedFreeOrder) {
    // Round-robin free pattern: slabs drain gradually.
    std::vector<void*> ptrs;
    for (int i = 0; i < 10000; ++i) {
        void* p = fast_malloc(128);
        ASSERT_NE(p, nullptr);
        ptrs.push_back(p);
    }
    for (std::size_t i = 0; i < ptrs.size(); ++i) {
        fast_free(ptrs[(i * 7 + 3) % ptrs.size()]);
    }
}

// ============================================================================
// Tagged churn: every block carries a tag that names the slot it lives in,
// and the tag is read back before the block is given back.
// ============================================================================

// xorshift64, the generator of the tagged churn cases. Every case runs its
// own stream from a fixed seed, so a failure can be reproduced.
namespace {

struct TagRng {
    std::uint64_t state;
    explicit TagRng(std::uint64_t seed) : state(seed == 0 ? 1 : seed) {}
    std::uint64_t next() {
        state ^= state << 13;
        state ^= state >> 7;
        state ^= state << 17;
        return state;
    }
    std::uint64_t below(std::uint64_t n) { return next() % n; }
};

// The first eight bytes of a block, written and read without assuming that
// the block is eight bytes aligned.
void WriteTag(void* p, std::uint64_t tag) {
    std::memcpy(p, &tag, sizeof(tag));
}

std::uint64_t ReadTag(const void* p) {
    std::uint64_t tag = 0;
    std::memcpy(&tag, p, sizeof(tag));
    return tag;
}

} // namespace

TEST(StressTest, RandomizedTaggedChurnSingleThread) {
    // A thousand slots, each holding one tagged block or nothing. Half a
    // million steps choose between an allocation of any size, a free, a
    // growing realloc, calloc, a sized free and an over-aligned allocation.
    // The tag names the slot; it is checked before every free and after
    // every realloc, so a block that is handed out again while it is still
    // live, or damaged on the way, is caught at once.
    constexpr std::size_t kSlots = 1024;
    constexpr std::size_t kSteps = 500000;
    TagRng rng(0xC0FFEE);
    std::vector<void*> slots(kSlots, nullptr);
    std::vector<std::size_t> sizes(kSlots, 0);
    auto tag_of = [](std::size_t i) { return 0xDEADBEEF00000000ull | i; };

    // Gives the block of a slot back, after checking its tag.
    auto release = [&](std::size_t i, std::size_t step) {
        void* p = slots[i];
        if (!p)
            return;
        ASSERT_EQ(ReadTag(p), tag_of(i)) << "slot " << i << " at step " << step;
        fast_free(p);
        slots[i] = nullptr;
    };

    for (std::size_t step = 0; step < kSteps; ++step) {
        const std::size_t i = static_cast<std::size_t>(rng.below(kSlots));
        const std::uint64_t op = rng.below(100);
        if (op < 45) {
            // A fresh allocation of any size, small or large.
            release(i, step);
            const std::size_t size = 8 + static_cast<std::size_t>(rng.below(8185));
            void* p = fast_malloc(size);
            ASSERT_NE(p, nullptr) << "size " << size;
            WriteTag(p, tag_of(i));
            slots[i] = p;
            sizes[i] = size;
        } else if (op < 85) {
            release(i, step);
        } else if (op < 92) {
            // Grow the block of the slot; the tag travels with the bytes.
            if (slots[i]) {
                const std::size_t grown = sizes[i] + 1 + static_cast<std::size_t>(rng.below(4096));
                void* q = fast_realloc(slots[i], grown);
                ASSERT_NE(q, nullptr) << "grown size " << grown;
                ASSERT_EQ(ReadTag(q), tag_of(i)) << "slot " << i << " at step " << step;
                slots[i] = q;
                sizes[i] = grown;
            }
        } else if (op < 96) {
            // calloc hands out zeros, then carries the tag like the rest.
            release(i, step);
            const std::size_t count = 1 + static_cast<std::size_t>(rng.below(64));
            unsigned char* p = static_cast<unsigned char*>(fast_calloc(count, 16));
            ASSERT_NE(p, nullptr) << "count " << count;
            for (std::size_t k = 0; k < count * 16; ++k) {
                ASSERT_EQ(p[k], 0) << "byte " << k << " of a calloc block is not zero";
            }
            WriteTag(p, tag_of(i));
            slots[i] = p;
            sizes[i] = count * 16;
        } else if (op < 98) {
            // The sized free, with the size the block was asked for.
            if (slots[i] && sizes[i] <= 8176) {
                ASSERT_EQ(ReadTag(slots[i]), tag_of(i)) << "slot " << i << " at step " << step;
                fast_free_sized(slots[i], sizes[i]);
                slots[i] = nullptr;
            }
        } else {
            // An over-aligned block of the supported alignments.
            release(i, step);
            static const std::size_t alignments[] = {32, 64, 256, 4096};
            const std::size_t alignment = alignments[rng.below(4)];
            const std::size_t size = 8 + static_cast<std::size_t>(rng.below(1017));
            void* p = fast_aligned_alloc(alignment, size);
            ASSERT_NE(p, nullptr) << "alignment " << alignment << " size " << size;
            ASSERT_EQ(reinterpret_cast<std::uintptr_t>(p) % alignment, 0u);
            WriteTag(p, tag_of(i));
            slots[i] = p;
            sizes[i] = size;
        }
    }
    for (std::size_t i = 0; i < kSlots; ++i)
        release(i, kSteps);
}

TEST(StressTest, InterleavedReallocChains) {
    // 256 blocks, every one of them grown or shrunk in each of 2000 rounds.
    // A block changes its size class many times over, backwards and
    // forwards, while 255 other blocks are changed around it. A marker in
    // the first byte has to survive every step.
    TagRng rng(0x5DEECE66D);
    constexpr std::size_t kBlocks = 256;
    constexpr std::size_t kRounds = 2000;
    std::vector<unsigned char*> blocks;
    std::vector<std::size_t> sizes;
    blocks.reserve(kBlocks);
    sizes.reserve(kBlocks);
    for (std::size_t i = 0; i < kBlocks; ++i) {
        const std::size_t size = 16 + static_cast<std::size_t>(rng.below(64));
        unsigned char* p = static_cast<unsigned char*>(fast_malloc(size));
        ASSERT_NE(p, nullptr);
        *p = 0x42;
        blocks.push_back(p);
        sizes.push_back(size);
    }

    for (std::size_t round = 0; round < kRounds; ++round) {
        for (std::size_t i = 0; i < kBlocks; ++i) {
            const bool grow = rng.below(2) == 0;
            std::size_t next = 0;
            if (grow) {
                next = sizes[i] + 1 + static_cast<std::size_t>(rng.below(512));
            } else {
                // Shrink, but never below one byte.
                const std::size_t cut = 1 + static_cast<std::size_t>(rng.below(64));
                next = sizes[i] > cut ? sizes[i] - cut : 1;
            }
            unsigned char* q = static_cast<unsigned char*>(fast_realloc(blocks[i], next));
            ASSERT_NE(q, nullptr) << "round " << round << " block " << i;
            ASSERT_EQ(q[0], 0x42) << "round " << round << " block " << i << ": marker lost";
            blocks[i] = q;
            sizes[i] = next;
        }
    }
    for (unsigned char* p : blocks)
        fast_free(p);
}

TEST(StressTest, ExtremeSizeSweep) {
    // Sizes from 1 byte to 64 KiB in steps of 37 bytes, then random sizes up
    // to 4 MiB. Every byte of every block is written and read back.
    TagRng rng(0xABCD);
    std::vector<std::size_t> sizes;
    for (std::size_t size = 1; size <= 65536; size += 37)
        sizes.push_back(size);
    for (int k = 0; k < 64; ++k) {
        sizes.push_back(65536 + static_cast<std::size_t>(rng.below(4 * 1024 * 1024)));
    }
    for (std::size_t size : sizes) {
        unsigned char* p = static_cast<unsigned char*>(fast_malloc(size));
        ASSERT_NE(p, nullptr) << "size " << size;
        for (std::size_t i = 0; i < size; ++i)
            p[i] = static_cast<unsigned char>(i & 0xFF);
        for (std::size_t i = 0; i < size; ++i) {
            ASSERT_EQ(p[i], static_cast<unsigned char>(i & 0xFF))
                << "size " << size << " byte " << i;
        }
        fast_free(p);
    }
}

TEST(StressTest, BurstThenFreeStorm) {
    // Thirty thousand small blocks at once, each tagged with its index. The
    // tags are read back in reverse order, then the blocks are freed in the
    // order they were taken in. A second burst is freed in a shuffled order
    // that comes from a fixed seed.
    constexpr std::size_t kBurst = 30000;
    {
        std::vector<unsigned char*> ptrs;
        ptrs.reserve(kBurst);
        for (std::size_t i = 0; i < kBurst; ++i) {
            const std::size_t size = 16 * (1 + i % 64);
            unsigned char* p = static_cast<unsigned char*>(fast_malloc(size));
            ASSERT_NE(p, nullptr) << "block " << i;
            WriteTag(p, i);
            ptrs.push_back(p);
        }
        for (std::size_t k = ptrs.size(); k-- > 0;) {
            ASSERT_EQ(ReadTag(ptrs[k]), k) << "block " << k;
        }
        for (unsigned char* p : ptrs)
            fast_free(p);
    }
    {
        std::vector<unsigned char*> ptrs;
        ptrs.reserve(kBurst);
        for (std::size_t i = 0; i < kBurst; ++i) {
            const std::size_t size = 16 * (1 + i % 128);
            unsigned char* p = static_cast<unsigned char*>(fast_malloc(size));
            ASSERT_NE(p, nullptr) << "block " << i;
            WriteTag(p, i);
            ptrs.push_back(p);
        }
        std::vector<std::size_t> order(kBurst);
        for (std::size_t i = 0; i < kBurst; ++i)
            order[i] = i;
        TagRng rng(0xFEED);
        for (std::size_t i = order.size(); i-- > 1;) {
            const std::size_t j = static_cast<std::size_t>(rng.below(i + 1));
            std::swap(order[i], order[j]);
        }
        for (std::size_t index : order) {
            ASSERT_EQ(ReadTag(ptrs[index]), index) << "block " << index;
            fast_free(ptrs[index]);
        }
    }
}

TEST(StressTest, MultiThreadedStressWithTags) {
    // Four threads, each running a tagged churn over 512 slots of its own.
    // The tag names the thread and the slot. The blocks that are still live
    // at the end are handed over to the main thread, which checks every tag
    // and frees the blocks cross-thread.
    constexpr int kThreads = 4;
    constexpr std::size_t kSlots = 512;
    constexpr std::size_t kSteps = 100000;
    std::atomic<int> failures{0};
    // Written by thread t alone, read by the main thread after the join.
    std::vector<void*> handed[kThreads];
    std::vector<std::size_t> handed_slot[kThreads];

    auto worker = [&](int t) {
        TagRng rng(0x9E3779B9ull ^ static_cast<std::uint64_t>(t + 1));
        auto tag_of = [&](std::size_t i) {
            return 0xCAFE000000000000ull | (static_cast<std::uint64_t>(t) << 32) | i;
        };
        std::vector<void*> slots(kSlots, nullptr);
        for (std::size_t step = 0; step < kSteps; ++step) {
            const std::size_t i = static_cast<std::size_t>(rng.below(kSlots));
            if (slots[i]) {
                if (ReadTag(slots[i]) != tag_of(i)) {
                    failures.fetch_add(1, std::memory_order_relaxed);
                }
                fast_free(slots[i]);
                slots[i] = nullptr;
            }
            const std::size_t size = 16 + static_cast<std::size_t>(rng.below(2048));
            void* q = fast_malloc(size);
            if (!q) {
                failures.fetch_add(1, std::memory_order_relaxed);
                continue;
            }
            WriteTag(q, tag_of(i));
            slots[i] = q;
        }
        for (std::size_t i = 0; i < kSlots; ++i) {
            if (slots[i]) {
                handed[t].push_back(slots[i]);
                handed_slot[t].push_back(i);
            }
        }
    };

    std::vector<std::thread> threads;
    for (int t = 0; t < kThreads; ++t)
        threads.emplace_back(worker, t);
    for (std::thread& th : threads)
        th.join();
    EXPECT_EQ(failures.load(), 0);

    std::size_t freed = 0;
    for (int t = 0; t < kThreads; ++t) {
        for (std::size_t k = 0; k < handed[t].size(); ++k) {
            const std::uint64_t expected =
                0xCAFE000000000000ull | (static_cast<std::uint64_t>(t) << 32) | handed_slot[t][k];
            ASSERT_EQ(ReadTag(handed[t][k]), expected)
                << "thread " << t << " slot " << handed_slot[t][k];
            fast_free(handed[t][k]);
            ++freed;
        }
    }
    // Every slot is live when a thread's run ends.
    EXPECT_EQ(freed, static_cast<std::size_t>(kThreads) * kSlots);
}
