# ADR-010: Per-CPU arena selection (platform-gated)

## Status

Prototyped behind `FASTALLOC_EXPERIMENT_R02B` (compiled out by default).
Not adopted: the gain is unmeasurable on the 2-vCPU review host, and the
selection primitive (`sched_getcpu`) is a glibc extension - the exact
portability problem the audit brief flagged when it deferred per-CPU
caching. The experiment confines the primitive to one small function behind
a platform gate, which is the shape any future adoption must keep.

## Question

Section 9, second half: per-CPU caching was deferred as non-portable. Can
the portable part be kept (threads of one CPU share one arena) while the
non-portable part (naming the current CPU) is isolated behind a gate, so
the round-robin default remains everywhere else?

## Source of the idea

mimalloc's `_mi_cpu_id` (per-CPU arenas on Windows via
`GetCurrentProcessorNumber`, on Linux via `sched_getcpu`) and tcmalloc's
per-CPU caches. The audit brief's deferral note: "explicitly deferred as
non-portable" - this experiment is the gated prototype.

## Existing design

`TLSCache::TLSCache()` takes the next arena round-robin
(`GetNextArena()`): two threads pinned to one CPU land in different
arenas, and the arena's cache lines (class locks, transfer caches, pending
queues) ping-pong between cores.

## What was built

- `ChooseArenaIndex()` (src/tls_cache.cpp): on Linux/glibc the arena of a
  new thread cache is `sched_getcpu() % NUM_ARENAS`, so every thread of one
  CPU shares one arena. Every other platform (MSVC, musl, macOS) keeps the
  round-robin default; the gate is `__linux__ && __GLIBC__` and the
  prototype is declared at file scope (a mid-file `_GNU_SOURCE` is too late
  once pthread.h has pulled sched.h in).
- No arena semantics change: slabs still carry their arena at creation,
  frees still route by the block's own slab arena, pending queues and
  transfer caches are untouched. Only the initial choice differs.
- `FastAllocTestThreadArena()` / `FastAllocTestR02BUsesCpu()` hooks expose
  the choice and whether the platform path compiled.

## Tests and benchmarks

- `tests/test_experiments.cpp` `R02BTest`: the arena index is valid on
  every platform; pinned threads (pthread_setaffinity_np) on a >= 2-CPU
  Linux/glibc host take arena = cpu % 16; cross-CPU frees (producer pinned
  to CPU 0, consumer to CPU 1) keep every payload and return the live
  balance exactly.
- `bench_experiments` `cpu_arena_locality`: pinned workers churn a hot
  class; `arena_selection` reports whether the CPU path compiled.
- CI: `r02b-release` and the combined second-wave row.

## Measurements

Quick scale, medians of 5 (docs/adr/round2_experiments.md): the pinned
hot-class churn measures 29.9 ns/op baseline against 31.9 ns/op with R02B
(x1.07, inside the noise band; two cores cannot show cache-line ping-pong).
`arena_selection` = 1 confirms the per-CPU path compiled and served every
worker. The measurement harness is ready for a many-core host.

## Decision

Not adopted; kept as the opt-in with the platform gate that any future
adoption must keep. Windows would need `GetCurrentProcessorNumber` added
to the same gate - one line, but it must be measured before it exists.

## Conditions for revisiting

- Measure on >= 8 cores: adopt only if `cpu_arena_locality` improves
  beyond noise and no cross-CPU free regression appears (the R02BTest
  exchange case is the regression guard).
- Add the Windows primitive to the same gate when that platform is
  measured.

## Rollback

Build without `FASTALLOC_EXPERIMENT_R02B`: the constructor takes the
round-robin arena again.
