// Helpers for tests that look at slab headers directly: which slab a block
// belongs to, and blocks of one class that fill whole slabs. The library
// puts its internal headers on the tests' include path.
#pragma once
#include "fast_alloc.h"
#include "fast_alloc_config.h"
#include "slab.h"

#include <cstddef>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <map>
#include <vector>

namespace fastalloc_test {

using FastAlloc::FreeBlock;
using FastAlloc::Slab;

// Memory for the tests' own bookkeeping. A test that compares the allocator's
// counters around an operation needs every block taken and returned in between
// to be the code under test's. With the global operator new replaced, the
// nodes of a std container are blocks of the allocator under test as well, so
// these come from the C library heap, which the replacement leaves alone.
template <class T> struct LibcAllocator {
    using value_type = T;

    LibcAllocator() noexcept = default;
    template <class U> LibcAllocator(const LibcAllocator<U>&) noexcept {}

    T* allocate(std::size_t n) {
        if (n > static_cast<std::size_t>(-1) / sizeof(T))
            std::abort();
        void* const p = std::malloc(n * sizeof(T));
        if (p == nullptr)
            std::abort();
        return static_cast<T*>(p);
    }
    void deallocate(T* p, std::size_t) noexcept { std::free(p); }
};

template <class A, class B>
bool operator==(const LibcAllocator<A>&, const LibcAllocator<B>&) noexcept {
    return true;
}
template <class A, class B>
bool operator!=(const LibcAllocator<A>&, const LibcAllocator<B>&) noexcept {
    return false;
}

// Blocks the caller owns, and the same grouped by the slab their headers name.
using OwnedBlocks = std::vector<void*, LibcAllocator<void*>>;
using BlocksBySlab = std::map<const Slab*, OwnedBlocks, std::less<const Slab*>,
                              LibcAllocator<std::pair<const Slab* const, OwnedBlocks>>>;

// The header of the block that carries 'user'.
inline const FreeBlock* BlockOf(const void* user) {
    return reinterpret_cast<const FreeBlock*>(static_cast<const char*>(user) -
                                              FastAlloc::USER_OFFSET);
}

// 'count' blocks of 'request', all owned by the caller and filled with 0x5A.
inline OwnedBlocks AllocOwned(std::size_t request, std::size_t count) {
    OwnedBlocks out;
    for (std::size_t i = 0; i < count; ++i) {
        void* p = FastAlloc::fast_malloc(request);
        if (!p)
            std::abort();
        std::memset(p, 0x5A, request);
        out.push_back(p);
    }
    return out;
}

// Adds 'count' owned blocks of 'request' to 'by_slab', under the slab their
// headers name.
inline void AddOwned(BlocksBySlab& by_slab, std::size_t request, std::size_t count) {
    for (void* p : AllocOwned(request, count)) {
        by_slab[BlockOf(p)->slab].push_back(p);
    }
}

// How many of the slabs in 'by_slab' hold nothing but the caller's blocks.
inline std::size_t CountWholeSlabs(const BlocksBySlab& by_slab) {
    std::size_t whole = 0;
    for (const auto& entry : by_slab) {
        if (entry.second.size() == entry.first->total_blocks)
            ++whole;
    }
    return whole;
}

// Blocks of 'request', all owned by the caller, allocated until at least
// 'want' slabs hold nothing but blocks of this call. Nothing is freed on the
// way, so every slab created here holds only these blocks.
inline BlocksBySlab OwnedWholeSlabs(std::size_t request, std::size_t want) {
    BlocksBySlab by_slab;
    for (std::size_t i = 0; i < 8192 && CountWholeSlabs(by_slab) < want; i += 128) {
        AddOwned(by_slab, request, 128);
    }
    return by_slab;
}

} // namespace fastalloc_test
