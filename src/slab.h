#pragma once
#include <atomic>
#include <cstddef>
#include <cstdint>

#include "fast_alloc_config.h"

namespace FastAlloc {

struct Slab;

// Diagnostic for a slab whose free list could not be trusted at its head
// (see Slab::Allocate): reported once per process.
void ReportCorruptSlabFreeList(const Slab* slab, const void* node, const char* reason,
                               std::size_t dropped);

// Diagnostic for a returned block whose header names a slab that does not
// own it (see BlockSlabProblem): reported once per process.
void ReportForeignSlab(const char* where, const void* block, const void* slab, const char* reason);

// Release-only live/free state stamps, carried in the canary dword.
// Comparing double frees against only the CURRENT freelist head lets a
// second free of any non-head block silently build a freelist cycle
// (A->B->A) or hand one block to two owners - the classic
// allocator-exploitation primitive. Invariants: a block handed to a user is
// stamped LIVE; freeing requires LIVE and stamps FREE; blocks in any free
// container (TLS bin, MPSC pending queue, slab freelist, virgin) are FREE.
// Debug builds keep the canary for underflow detection; the debug registry
// catches double frees there.
//
// Both stamps are mixed with a value private to the process, so a stamp
// cannot be written from knowledge of the source alone: reviving a freed
// block takes a stamp read out of a block of this process. That holds
// against a blind write into the heap and no further; anyone who can read
// the heap copies a stamp and forges it.
#if !FASTALLOC_DEBUG_ENABLED
// Mixed into every state stamp. Zero until the first block is stamped; the
// thread that stamps first makes the value, and every thread uses it from
// then on. Defined in slab.cpp.
extern std::atomic<uint32_t> state_stamp_key;

uint32_t MakeStateStampKey();

inline uint32_t StateStampKey() {
    uint32_t key = state_stamp_key.load(std::memory_order_relaxed);
    if (FAST_UNLIKELY(key == 0)) {
        const uint32_t made = MakeStateStampKey();
        uint32_t expected = 0;
        key = state_stamp_key.compare_exchange_strong(expected, made, std::memory_order_relaxed)
                  ? made
                  : expected;
    }
    return key;
}

inline uint32_t BlockLiveStamp() {
    return StateStampKey() ^ 0xF7EEF7EEu;
}
inline uint32_t BlockFreeStamp() {
    return StateStampKey() ^ 0x5BEE5BEEu;
}
#endif

/**
 * @brief Node for intrusive singly-linked free list
 *
 * Layout (LP64):  slab @0, class_index @8, canary @12, next @16 -> 24 bytes.
 * User pointer is block + USER_OFFSET (16); user bytes overlap 'next' only.
 * 'slab' / 'class_index' are written when the block is carved and never
 * change afterwards; they stay valid in every list the block visits (slab
 * list, TLS cache, pending MPSC queue), which is what makes the O(1) free
 * path possible.
 *
 * DEBUG: 'canary' holds a front canary written at allocation time and
 * validated at free time to catch buffer underflows.
 * RELEASE: 'canary' carries the live/free state stamp instead (see
 * BlockLiveStamp()); it is never overwritten by user data, which starts at
 * offset 16.
 */
struct FreeBlock {
    Slab* slab;           // Always valid (never overwritten by user data)
    uint32_t class_index; // Store class index
    uint32_t canary;      // DEBUG front canary; RELEASE live/free state stamp
    FreeBlock* next;      // Overwritten by user data when allocated!
};

/**
 * @brief A Slab manages a large chunk of contiguous memory (e.g. OS Page),
 * dividing it into fixed-size blocks.
 *
 * WIRING (release): blocks are wired lazily. Slab::Create only initializes
 * the header (O(1), touches one page); Allocate() pops the free list or
 * carves the next virgin block, writing its header on first use. Eager
 * wiring would touch every page of the span at creation (about two thousand
 * headers on the sixteen pages of a 64 KB / 32 B slab), a visible cost in
 * thread-lifecycle and slab-churn workloads. DEBUG builds wire eagerly and
 * apply the FRESH pattern, so poisoning checks see a fully initialized
 * slab.
 */
struct Slab {
    Slab* next; // Intrusive list pointer to link slabs of the same size class
    Slab* prev; // for O(1) removal from that list
    FreeBlock* free_list;
    std::size_t block_size;
    std::size_t total_blocks;
    std::size_t free_blocks;
    std::size_t memory_size;
    std::size_t first_block_offset; // offset of block 0 from 'this'
    std::size_t next_new;           // bump cursor: virgin blocks wired so far
    uint32_t arena_index;
    uint32_t class_idx; // cached class index for lazy carving
    uint64_t magic;     // marks the header as that of a slab

    /**
     * @brief Formats a raw memory buffer into a Slab.
     * The Slab header is placed at the beginning of the memory.
     * @param memory Pointer to raw aligned memory mapping.
     * @param memory_size The total size of the memory mapping.
     * @param block_size The size of each element in the slab.
     * @param arena_index The arena that owns this slab.
     * @return Pointer to the initialized Slab.
     */
    static Slab* Create(void* memory, std::size_t memory_size, std::size_t block_size,
                        uint32_t arena_index);

    /**
     * @brief Why 'node' cannot be the head of this slab's free list.
     *
     * FreeBlock::next lives in the user area, so a write through a dangling
     * pointer to a returned block can replace a link of the list. Nothing is
     * read through 'node' before its address is known to lie inside the
     * block area of this slab.
     * @return The reason, or nullptr when 'node' is a free block of this slab.
     */
    inline const char* FreeListHeadProblem(const void* node) const {
        const std::uintptr_t first = reinterpret_cast<std::uintptr_t>(this) + first_block_offset;
        const std::uintptr_t at = reinterpret_cast<std::uintptr_t>(node);
        if (at < first || at - first >= total_blocks * block_size) {
            return "the address lies outside the block area of the slab";
        }
        const FreeBlock* block = static_cast<const FreeBlock*>(node);
        if (block->slab != this) {
            return "the header of the block names another slab";
        }
#if !FASTALLOC_DEBUG_ENABLED
        if (block->canary != BlockFreeStamp()) {
            return "the block is not stamped free";
        }
#endif
        return nullptr;
    }

    /**
     * @brief Why 'block' is not one of the blocks of this slab.
     *
     * A block is returned through the slab its header names, so the header
     * has to place the block inside this slab, at a block boundary, and in
     * this slab's class.
     * @return The reason, or nullptr when the block is one of this slab's.
     */
    inline const char* OwnershipProblem(const FreeBlock* block) const {
        if (block->class_index != class_idx) {
            return "the block is of another class than the slab";
        }
        const std::uintptr_t first = reinterpret_cast<std::uintptr_t>(this) + first_block_offset;
        const std::uintptr_t at = reinterpret_cast<std::uintptr_t>(block);
        if (at < first || at - first >= total_blocks * block_size) {
            return "the block lies outside the block area of the slab";
        }
        if ((at - first) % block_size != 0) {
            return "the block does not start at a block boundary of the slab";
        }
        return nullptr;
    }

    /**
     * @brief Allocates an object from this slab.
     *
     * The head of the free list is checked (FreeListHeadProblem) before
     * anything is read through it. Outside debug builds a head that fails
     * is reported and the rest of the list is given up; those blocks stay
     * unused for the life of the slab. Debug builds report an internal
     * invariant violation and stop.
     * @return Pointer to object, or nullptr if slab is full.
     */
    inline void* Allocate() {
#if FASTALLOC_DEBUG_ENABLED
        // Invariant check: the free-block accounting must agree with the
        // servable state. A slab may legitimately be called while FULL -
        // the contract of this method is "nullptr if slab is full" - so the
        // debug check must not flag that; it must flag only the cases where
        // the counters and the servable state disagree:
        //   - free_blocks > 0 but nothing can be served (lost blocks), or
        //   - free_blocks == 0 but something could still be served
        //     (over-counted / over-served state).
        assert_fast((free_list != nullptr || next_new < total_blocks) == (free_blocks > 0),
                    "free_blocks disagrees with the servable-block state");
#endif
        if (FAST_UNLIKELY(free_list != nullptr)) {
            if (const char* problem = FreeListHeadProblem(free_list)) {
#if FASTALLOC_DEBUG_ENABLED
                assert_fast(false, problem);
#else
                GiveUpFreeList(problem);
#endif
            }
        }
        if (FAST_LIKELY(free_list != nullptr)) {
            FreeBlock* block = free_list;
            free_list = block->next;
            free_blocks--;
            return block;
        }
        if (FAST_LIKELY(next_new < total_blocks)) {
            // Carve the next virgin block (release lazy wiring).
            FreeBlock* block = reinterpret_cast<FreeBlock*>(
                reinterpret_cast<char*>(this) + first_block_offset + next_new * block_size);
            block->slab = this;
            block->class_index = class_idx;
#if FASTALLOC_DEBUG_ENABLED
            block->canary = 0;
#else
            block->canary = BlockFreeStamp(); // enters free-container space
#endif
            next_new++;
            free_blocks--;
            return block;
        }
        return nullptr;
    }

    /**
     * @brief Returns an object to this slab's free list.
     * @param ptr The pointer to return.
     */
    inline void Deallocate(void* ptr) {
        FreeBlock* block = static_cast<FreeBlock*>(ptr);
#if FASTALLOC_DEBUG_ENABLED
        assert_fast(block->slab == this, "Block returned to wrong slab");
        assert_fast(free_blocks < total_blocks, "Double free / free_blocks overflow");
        assert_fast(free_list != block, "Double return of the free-list head");
#endif
        if (FAST_UNLIKELY(free_list == block)) {
            // Guard against double return of current free list head.
            return;
        }
        block->next = free_list;
        free_list = block;
        free_blocks++;
    }

    [[nodiscard]] bool IsFull() const { return free_blocks == 0; }
    [[nodiscard]] bool IsEmpty() const { return free_blocks == total_blocks; }

    /**
     * @brief Gives up what is left of the free list after its head failed
     * the check in Allocate(). Blocks not carved yet remain this slab's to
     * hand out; the dropped ones are never handed out again.
     * @param reason One of the texts of FreeListHeadProblem().
     */
    void GiveUpFreeList(const char* reason);

private:
#if FASTALLOC_DEBUG_ENABLED
    static void assert_fast(bool cond, const char* msg); // -> ReportViolation
#endif
};

/**
 * @brief Why the header of 'block' does not describe a block of the slab it
 *        names, or nullptr when it does.
 *
 * FreeBlock::slab sits right before the user area and can be overwritten by
 * the program, so the slab it names is trusted only once its header says
 * that the block is one of its own. The slab header is read only after its
 * address passed the plausibility check. 'block' itself has to be readable.
 *
 * @param block The block header to check.
 * @param arena_count The number of arenas a slab can belong to.
 * @return The reason, or nullptr when the block belongs to the slab it names.
 */
inline const char* BlockSlabProblem(const FreeBlock* block, std::uint32_t arena_count) {
    const Slab* slab = block->slab;
    if (!IsPlausibleHeapPtr(slab)) {
        return "the address is not a plausible heap address";
    }
    if (slab->magic != debug::SLAB_MAGIC) {
        return "the address is not the header of a slab";
    }
    if (slab->arena_index >= arena_count) {
        return "the slab names an arena that does not exist";
    }
    return slab->OwnershipProblem(block);
}

// Whether a header that failed BlockSlabProblem() names an address that is
// not the header of any slab, as opposed to a slab that does not own the
// block. Debug builds report the two as different violations.
inline bool NamesNoSlab(const FreeBlock* block) {
    const Slab* slab = block->slab;
    return !IsPlausibleHeapPtr(slab) || slab->magic != debug::SLAB_MAGIC;
}

} // namespace FastAlloc
