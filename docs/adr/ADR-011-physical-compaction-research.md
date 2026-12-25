# ADR-011: Physical compaction (research alternative, not prototyped)

## Status

Research note; deliberately no code. Physical compaction is the one
section-9 idea that cannot be prototyped honestly inside a C/C++ allocator
API, and this ADR records why, plus the shape a prototype would have to
take if the API ever grows handles.

## Question

Section 9, second half: "physical compaction as a research alternative" -
can the allocator move live blocks to undo fragmentation, the way a moving
GC or a handle-based allocator can?

## Why it is not implementable here

- The API hands out raw pointers (`fast_malloc` returns `void*`), and the
  program stores them anywhere: registers, stack slots, other heap blocks.
  Nothing short of a full-heap scan with compiler cooperation can find and
  rewrite them. A C allocator that moves a live block silently corrupts
  every alias the program holds - this is a correctness cliff, not a tuning
  question.
- tcmalloc and mimalloc, the two allocators the brief benchmarks against,
  both refuse it for the same reason: they reduce fragmentation
  structurally (per-size-class slab carving, R10-style span coalescing,
  R01/R01B batched locality) instead of moving blocks.
- The realistic subset - compaction of the allocator's OWN containers - is
  already implemented by other experiments: R10 merges adjacent cached
  spans so the page cache never fragments at the OS boundary, and the
  slab-run bucketing of R01B keeps freed blocks of one slab together.

## What a future prototype would need

- An explicit handle API (`fast_alloc_handle_t` + `fast_deref`), so the
  allocator owns every alias - the design space of moving-GC literature.
  That is a new product, not an experiment on this one.
- A quarantine-style read barrier to keep the handle table consistent
  during moves (R12's quarantine ring is the closest existing mechanism).
- A fragmentation metric to prove the moves pay: live-bytes / resident
  bytes per size class, reportable from the existing stats.

## Proxy measurement that exists today

`bench_experiments boundary_sweep` reports the class-rounding waste and
page-rounding waste of every boundary size, and the R10 merge measurement
(`purge_syscalls`) reports the OS calls saved by coalescing - together they
bound the fragmentation the allocator can actually remove without moving
anything.

## Rollback

Nothing to roll back: no build flag, no code. This ADR exists so the
deferral is a recorded decision with a revisit condition, not an omission.

## Conditions for revisiting

Only with an API change that introduces indirection (handles, GC
cooperation, or a compacting rebuild of user data structures). Until then
the structural mechanisms (slab carving, R10 coalescing, R01B locality)
are the whole toolkit.
