# ADR-003: Time-based decay for the page-span cache behind an injectable clock

## Status

Prototyped behind `FASTALLOC_EXPERIMENT_R05` (compiled out by default).
**Not adopted for the default build**: the decay does what jemalloc's decay
does for idle memory (releases a bounded fraction per sweep, everything after
a full idle interval), but it taxes every page-cache insert and miss with a
clock read, and the measured "next burst" cost after a decay is the page
faults the default design only pays after an explicit purge. The default
stays the bounded cache; the experiment is selectable with
`FASTALLOC_R05_DECAY_MS`.

## Question

Section 9.2 R05: compare immediate release, the current bounded caching and
time-based gradual decay under identical caps, with an injected monotonic
clock for deterministic tests of zero decay, disabled decay, half interval,
deadline, large jumps, clock regression and empty periods; measure retained
memory at fixed elapsed intervals while idle and after the next burst.

## Source of the idea

jemalloc (R05, `src/decay.c`, `test/unit/decay.c`): an injected `nstime_t`
clock, half-interval => `new_pages/2` purged, full period => all, zero new
pages => 0, deadline jitter for exactly 1 vs 2 intervals, clock-regression
rollback in `decay_maybe_update_time`, a runtime `timer_scale` that emulates
a slow clock. libpas paces its scavenger on a 100 ms tick with a minimum
empty age. FastAlloc had no clock seam anywhere in `os_memory.cpp` /
`page_cache_limit.h`.

## Existing design

Occupancy-driven bounded cache: per-bin cap (2 MB worth, 2-64 entries),
global cap (`FASTALLOC_PAGE_CACHE_MB`, 64 MB default), insert beyond the cap
bypasses to the OS at once, `fast_alloc_purge()` releases everything on
demand. Bins are LIFO lists of same-size spans.

## Alternatives considered

1. **Per-span timestamps with age eligibility** (jemalloc's `decay.c`):
   each span carries an insert time and a sweep releases spans older than the
   interval. Needs a timestamp in `PageNode` (16 B per span) and still
   releases nothing until the interval has fully elapsed for the oldest
   span - a burst parked at t0 releases nothing at t0 + I/2.
2. **Proportional oldest-first sweep** - chosen: the bins are LIFO, so the
   list order IS the age order; a sweep at elapsed e releases the oldest
   `floor(cached * e / interval)` spans of every bin (all once e >= interval).
   No per-span state, the same "half interval => half of the spans" property
   for a uniformly parked burst, and a bounded release per sweep.

## Implementation (src/global_heap.cpp)

- `DecayClockNow()`: the steady clock in ns, or a manual reading installed by
  the test hook (`FastAllocTestSetDecayClockNs`); `FastAllocTestClearDecayClock`
  returns to the real clock and re-arms the sweep state.
- `SweepDecay(now)`: one pass over the bins; under each bin lock the list is
  reversed (oldest first), the oldest `release_n` are cut off, the remainder
  is restored to LIFO, the byte counter is adjusted, and the cut spans are
  released OUTSIDE the bin lock through the shared `ReleaseDetachedSpans`
  (R10's merge applies when both experiments are on). `elapsed == 0`,
  a clock that went backwards (the last-sweep reading rolls back to `now`)
  and an interval of 0 (decay disabled) release nothing; the first sweep
  after a clock change only re-arms.
- `MaybeSweepDecay()` on the page-cache insert and miss paths: one quarter
  interval after the last sweep, at most one sweeper (try-flag), nothing when
  the cache is empty or decay is disabled. The explicit hook
  `FastAllocTestDecaySweep()` ignores the cadence for tests and the benchmark.
- Explicit purges still release everything; the caps of the default design
  still apply (decay only releases earlier than the cap would).

## Correctness argument

The sweep runs under each bin lock for the list surgery and adjusts
`page_cache_total_bytes` before releasing the lock (the same accounting the
purge does), so a concurrent `PageHeapFree` admission never counts already
detached spans. Releases happen outside the bin lock; a released span is no
longer in any bin, so no allocator path can reach it. The lock order class
lock -> bin lock is preserved when the sweep runs inside `PageHeapFree`
called under a class lock (bin-lock holders never take class locks). The
amortized sweep checks the interval and the cache's byte count before any
clock read, so an empty cache or a disabled decay costs two relaxed loads.

## Complexity and memory bound

~110 lines; no extra memory (no per-span state).

## Platform constraints

`std::chrono::steady_clock` everywhere; the manual clock is test-only.

## Benchmarks and observed effects (review host: 2 vCPU, GCC 14.2 -O3)

Tests (Release build with the experiment, 26/26 CTest entries incl. the
regular suite; 8 `R05Test` cases): `HalfIntervalReleasesTheOldestHalfThenTheRestGradually`
(8 spans parked: sweep at 0 -> 8, at I/2 -> 4 released, at I -> 2, at 2I -> 2,
0 left), `FullIntervalReleasesEverythingAndSoDoesALargerJump` (I and 10I ->
8 released), `DisabledDecayKeepsTheBoundedCachePolicy` (interval 0: nothing
decays, an explicit purge still releases all 8), `ClockRegressionRollsBackAndReleasesNothing`
(clock to t0 - I/2 -> 0 released, 4 remain; a full interval from the rolled-
back reading -> the 4 released), `EmptyPeriodsAndRepeatedSweepsAreHarmless`
(two further sweeps release 0, the sweep counter moves by exactly 2),
`SteadyClockDecaysAfterRealTime` (real clock, 1 ms interval, 20 ms sleep ->
all 8), `MemoryIsReusableAfterDecayAndNextBurstPaysTheFaults`,
`AmortizedSweepRunsOnPageCacheTraffic` (a parked burst stays until the next
page-cache traffic runs the sweep: exactly one sweep, <= 1 span left).

`bench_experiments` `decay_retention` (64 x 128 KiB blocks, 15 spans parked
= 2,027,520 bytes; manual clock, interval 1000 ms, quick scale):

| Sweep at | cached bytes after | released by the sweep |
| :-- | --: | --: |
| 0 (burst just parked) | 2,027,520 (15 spans) | 0 |
| +1/4 interval | 1,622,016 (12 spans) | 3 spans |
| +1/2 interval | 1,216,512 (9 spans) | 3 spans |
| +1 interval | 675,840 (5 spans) | 4 spans |

With intermediate sweeps the release is geometric (a quarter of the
remainder per quarter interval); without them, one sweep after a full
interval releases everything (the tests above). The next burst after the
decay paid 3 minor faults on the review host (fresh pages of a THP-backed
pool chunk) - the cost the default design pays only after `fast_alloc_purge()`.

## Decision

Not adopted for the default build. The bounded cache plus an explicit purge
remains the policy; the clock seam and the deterministic tests are retained
inside the experiment for any future decay policy.

## Conditions for revisiting

- A long-idle service whose RSS after a burst matters more than its
  page-fault cost on the next burst: measure `decay_retention` and the
  workload's own RSS with `FASTALLOC_EXPERIMENT_R05` and an interval between
  1 s and 10 s.
- jemalloc's `timer_scale` emulation (a runtime clock multiplier) can be
  added to the seam if slow-clock tests are wanted.

## Rollback

Build without `FASTALLOC_EXPERIMENT_R05`: compiled out, default library
unchanged.
