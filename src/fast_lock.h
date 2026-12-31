#pragma once
#include <atomic>
#include <cstdint>
#include <thread>

#include "fast_alloc_config.h"

#if defined(__linux__) && !defined(FASTALLOC_WINVA_EMULATION)
#define FASTALLOC_FUTEX_LOCK 1
#include <sys/syscall.h>
#include <unistd.h>
#include <linux/futex.h>
#ifndef FUTEX_WAIT_PRIVATE
#define FUTEX_WAIT_PRIVATE FUTEX_WAIT
#define FUTEX_WAKE_PRIVATE FUTEX_WAKE
#endif
#else
#define FASTALLOC_FUTEX_LOCK 0
#endif

namespace FastAlloc {

// ===========================================================================
// FastLock: adaptive mutex for the allocator's short critical sections.
//
// Uncontended acquisition is one compare_exchange (like the previous
// atomic_flag spinlocks). Under contention it spins briefly (the critical
// sections are tens of nanoseconds when the holder is running), then - on
// Linux - degrades to a futex wait, so a holder that the OS descheduled
// (oversubscribed machine, noisy neighbor) does not leave every other
// thread burning scheduling quanta in a pause/yield loop. The previous
// spin-then-sched_yield loop measured catastrophically under exactly that
// condition: one preemption inside a held class lock stalled four worker
// threads for whole scheduler quanta, while glibc's futex-backed arena
// mutexes slept through it.
//
// State: 0 = free, 1 = held, 2 = held with waiters. The classic three-state
// futex mutex (no priority inheritance; the allocator's locks are not held
// across allocator-external work, so unbounded priority inversion cannot
// arise).
// ===========================================================================
class FastLock {
public:
    FastLock() = default;
    FastLock(const FastLock&) = delete;
    FastLock& operator=(const FastLock&) = delete;

    inline void lock() {
        std::uint32_t expected = 0;
        if (FAST_LIKELY(state_.compare_exchange_weak(expected, kHeld, std::memory_order_acquire,
                                                     std::memory_order_relaxed))) {
            return;
        }
        lock_slow();
    }

    inline void unlock() {
#if FASTALLOC_FUTEX_LOCK
        const std::uint32_t prev = state_.exchange(kFree, std::memory_order_release);
        if (FAST_UNLIKELY(prev == kHeldWithWaiters)) {
            wake_one();
        }
#else
        state_.store(kFree, std::memory_order_release);
#endif
    }

    inline bool try_lock() {
        std::uint32_t expected = 0;
        return state_.compare_exchange_weak(expected, kHeld, std::memory_order_acquire,
                                            std::memory_order_relaxed);
    }

private:
    static constexpr std::uint32_t kFree = 0;
    static constexpr std::uint32_t kHeld = 1;
    static constexpr std::uint32_t kHeldWithWaiters = 2;

    std::atomic<std::uint32_t> state_{0};

    void lock_slow() {
        // Spin phase: the holder is probably on another core, running the
        // tens-of-nanoseconds critical section right now.
        for (int spins = 0; spins < 64; ++spins) {
            std::uint32_t expected = 0;
            if (state_.compare_exchange_weak(expected, kHeld, std::memory_order_acquire,
                                             std::memory_order_relaxed)) {
                return;
            }
            FAST_CPU_PAUSE();
        }
#if FASTALLOC_FUTEX_LOCK
        // Futex phase: publish a waiter and sleep until a release wakes us.
        // exchange() (not CAS) so the waiter mark cannot be lost between the
        // read and the mark; if the lock meanwhile became free, val==kFree
        // and the loop exits without sleeping.
        std::uint32_t val = state_.exchange(kHeldWithWaiters, std::memory_order_acquire);
        while (val != kFree) {
            futex_wait(kHeldWithWaiters);
            val = state_.exchange(kHeldWithWaiters, std::memory_order_acquire);
        }
#else
        // No futex on this platform: yield loop (previous behaviour).
        while (true) {
            std::uint32_t expected = 0;
            if (state_.compare_exchange_weak(expected, kHeld, std::memory_order_acquire,
                                             std::memory_order_relaxed)) {
                return;
            }
            std::this_thread::yield();
        }
#endif
    }

#if FASTALLOC_FUTEX_LOCK
    // The futex word is the state_'s 32-bit representation (futex requires
    // a 32-bit aligned word; std::atomic<uint32_t> is layout-compatible and
    // lock-free here - static_asserted below).
    static_assert(decltype(state_)::is_always_lock_free,
                  "FastLock state must be a lock-free atomic for futex use");
    std::uint32_t* futex_word() noexcept {
        return reinterpret_cast<std::uint32_t*>(&state_);
    }
    static long futex(std::uint32_t* addr, int op, std::uint32_t val) noexcept {
        return ::syscall(SYS_futex, addr, op, val, nullptr, nullptr, 0);
    }
    void futex_wait(std::uint32_t expected) noexcept {
        // EAGAIN (value changed between exchange and wait) returns at once;
        // the surrounding loop re-reads.
        futex(futex_word(), FUTEX_WAIT_PRIVATE, expected);
    }
    void wake_one() noexcept { futex(futex_word(), FUTEX_WAKE_PRIVATE, 1); }
#endif
};

// Scoped guard, drop-in for the old ScopedSpinLock.
class ScopedFastLock {
    FastLock& lock_;

public:
    explicit ScopedFastLock(FastLock& l) : lock_(l) { lock_.lock(); }
    ~ScopedFastLock() { lock_.unlock(); }
    ScopedFastLock(const ScopedFastLock&) = delete;
    ScopedFastLock& operator=(const ScopedFastLock&) = delete;
};

} // namespace FastAlloc
