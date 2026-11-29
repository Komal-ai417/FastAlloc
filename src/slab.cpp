#include "slab.h"
#include "fast_alloc_config.h"
#include "debug_aid.h"

#include <atomic>
#include <cassert>
#include <chrono>
#include <cstdio>
#include <cstring>

namespace FastAlloc {

#if !FASTALLOC_DEBUG_ENABLED
std::atomic<uint32_t> state_stamp_key{0};

namespace {

// Spreads the few bits that differ between two processes over the whole word.
uint64_t Mix(uint64_t x) {
    x += 0x9E3779B97F4A7C15ull;
    x = (x ^ (x >> 30)) * 0xBF58476D1CE4E5B9ull;
    x = (x ^ (x >> 27)) * 0x94D049BB133111EBull;
    return x ^ (x >> 31);
}

}  // namespace

uint32_t MakeStateStampKey() {
    // Nothing here is secret on its own: the clock, the placement of the
    // data segment and of the stack and the address of the key itself can
    // all be read by someone who can read memory. Taken together they deny a
    // blind writer a value it could compute; the low bit is set so the key
    // is never the value that means "not made yet".
    int on_stack = 0;
    uint64_t bits = static_cast<uint64_t>(
        std::chrono::steady_clock::now().time_since_epoch().count());
    bits = Mix(bits ^ reinterpret_cast<uintptr_t>(&state_stamp_key));
    bits = Mix(bits ^ reinterpret_cast<uintptr_t>(&on_stack));
    return static_cast<uint32_t>(bits >> 32) | 1u;
}
#endif

void Slab::GiveUpFreeList(const char* reason) {
    const void* node = free_list;
    // Blocks not carved yet remain this slab's to hand out; the dropped
    // list does not.
    const std::size_t uncarved =
        total_blocks > next_new ? total_blocks - next_new : 0;
    const std::size_t dropped =
        free_blocks > uncarved ? free_blocks - uncarved : 0;
    free_list = nullptr;
    free_blocks = uncarved;
    ReportCorruptSlabFreeList(this, node, reason, dropped);
}

void ReportCorruptSlabFreeList(const Slab* slab, const void* node,
                               const char* reason, std::size_t dropped) {
    static std::atomic<bool> reported{false};
    if (!reported.exchange(true, std::memory_order_relaxed)) {
        std::fprintf(stderr,
                     "[fastalloc-invariant] slab %p (class=%u, arena=%u): the "
                     "head of its free list, %p, is not a free block of the "
                     "slab (%s). The rest of that list is dropped; its %zu "
                     "block(s) stay unused for the life of the slab, which "
                     "keeps serving the blocks it still owns. Allocator state "
                     "is protected.\n",
                     static_cast<const void*>(slab), slab->class_idx,
                     slab->arena_index, node, reason, dropped);
        std::fflush(stderr);
    }
}

void ReportForeignSlab(const char* where, const void* block, const void* slab,
                       const char* reason) {
    static std::atomic<bool> reported{false};
    if (!reported.exchange(true, std::memory_order_relaxed)) {
        std::fprintf(stderr,
                     "[fastalloc-invariant] %s: the header of block %p names "
                     "%p as its slab, but %s. The block is dropped and never "
                     "handed out again. Allocator state is protected.\n",
                     where, block, slab, reason);
        std::fflush(stderr);
    }
}

#if FASTALLOC_DEBUG_ENABLED
void Slab::assert_fast(bool cond, const char* msg) {
    if (FAST_UNLIKELY(!cond)) {
        ViolationInfo info{};
        info.kind = Violation::InternalInvariant;
        info.ptr = nullptr;
        info.size = 0;
        info.where = msg;
        info.caller = FAST_RETURN_ADDRESS();
        info.has_record = 0;
        ReportViolation(info);
    }
}
#endif

Slab* Slab::Create(void* memory, std::size_t memory_size, std::size_t block_size, uint32_t arena_index) {
    // Geometry preconditions (public static entry point - internal callers
    // always satisfy these, but a foreign/hostile caller must not reach the
    // division or the eager debug wiring):
    //   - block_size == 0 divides by zero in total_blocks (SIGFPE);
    //   - block_size < sizeof(FreeBlock) makes the debug wiring below write
    //     the 24-byte block header past each block's own storage;
    //   - remaining capacity is checked by SUBTRACTION
    //     (memory_size - sizeof(Slab) >= block_size), never by comparing
    //     against sizeof(Slab) + block_size, which wraps for block_size
    //     near SIZE_MAX and would admit a bogus geometry.
    if (!memory || block_size == 0 || block_size < sizeof(FreeBlock)) {
        return nullptr;
    }
    if (memory_size <= sizeof(Slab) || memory_size - sizeof(Slab) < block_size) {
        return nullptr;
    }

    // Place the Slab header at the very beginning of the raw memory
    Slab* slab = static_cast<Slab*>(memory);
    slab->next = nullptr;
    slab->prev = nullptr;
    slab->block_size = block_size;
    slab->memory_size = memory_size;
    slab->arena_index = arena_index;
    slab->class_idx = static_cast<uint32_t>(SizeToClassIndex(block_size));
    slab->magic = debug::SLAB_MAGIC;

    // Determine the offset for user blocks perfectly aligned
    std::size_t offset = (sizeof(Slab) + ALIGNMENT - 1) & ~(ALIGNMENT - 1);

    if (memory_size < offset + block_size) {
        return nullptr;
    }

    std::size_t available_memory = memory_size - offset;

    slab->total_blocks = available_memory / block_size;
    slab->free_blocks = slab->total_blocks;
    slab->free_list = nullptr;
    slab->first_block_offset = offset;

    char* block_start = static_cast<char*>(memory) + offset;

#if FASTALLOC_DEBUG_ENABLED
    // DEBUG: eager full wiring (unchanged behaviour - the poison/fresh
    // pattern machinery expects every block initialized at creation).
    // Iterate backwards so the free list doles out lower addresses first
    // (good for cache locality)
    slab->next_new = slab->total_blocks; // all blocks pre-wired
    for (std::size_t i = slab->total_blocks; i > 0; --i) {
        FreeBlock* block = reinterpret_cast<FreeBlock*>(block_start + (i - 1) * block_size);
        block->slab = slab;
        block->class_index = slab->class_idx;
        block->next = slab->free_list;
        slab->free_list = block;
        // Fresh-block pattern for everything the free-list link does not use:
        // the link occupies block+16..24, canary lives at block+12.
        block->canary = 0;
        if (block_size > sizeof(FreeBlock)) {
            std::memset(reinterpret_cast<char*>(block) + sizeof(FreeBlock),
                        debug::FRESH, block_size - sizeof(FreeBlock));
        }
    }
#else
    // RELEASE: lazy wiring - O(1) creation, blocks are carved (and their
    // 12-byte headers written) on first allocation. Only the slab header
    // page is touched at creation, so short-lived threads that use a
    // handful of blocks out of a 2048-block slab fault one page instead
    // of all sixteen.
    slab->next_new = 0;
    (void)block_start;
#endif

    return slab;
}

} // namespace FastAlloc
