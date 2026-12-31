# ADR-012: The section-12 workload families

## Status

Implemented as `bench_workloads` (built in every configuration, ctest
smoke `bench_workloads_smoke`, CI row `workloads`): the burst/overload
family, the fragmentation producer and the full producer/consumer matrix.
Measurement tooling, not library changes; the default build is untouched.

## Question

Section 12's gap: bench_suite carries 10 workloads, but three families the
audit brief wants were missing - burst/overload behaviour, fragmentation
under mixed lifetimes, and the full producer/consumer matrix beyond the
single-pair cross_thread scenario.

## What was built

- `burst_ramp`: three phases (steady, a burst of extra threads, an
  overload phase that holds a rolling live window), reporting per-op cost
  per phase, the burst phase's p99 allocation latency, and the throughput
  collapse (burst vs steady).
- `fragmentation`: long-lived anchors over many size classes with
  interleaved short-lived churn of varied lifetimes (the classic
  hole-punching pattern); reports live bytes, resident growth and the
  fragmentation ratio (resident/live).
- `pc_matrix`: ten cells - {1,4} producers x {1,4} consumers x
  {same-class, mixed-class} x {shallow, deep} - each a lock-guarded
  bounded ring (the harness's own synchronization; see the source comment
  for why a lock-free bounded MPMC would have put the harness's races next
  to the allocator's measurements), reporting hand-off ns/op with payload
  integrity (a lost block fails the run).
- Same self-contained shape as bench_experiments: --smoke/--quick/--full,
  --json, --only, JSON lines, WORKLOADS-OK marker through
  RequireCleanExit.

## The harness bug the smoke run caught

The first version's ring used `mask = depth` (256) - not one less than a
power of two - so `index & mask` wrapped at the wrong period and aliased
slots: the same block was handed to the consumer repeatedly. The
allocator's invariant guard caught it (a free rejected as "not live") and
the payload check failed the run before WORKLOADS-OK - the campaign's own
defences working as designed. The fix: the slot array is a power of two
(>= depth+1) and mask = capacity-1.

## Measurements

Quick scale on the review host (2 vCPU): burst p99 allocation ~2.4-7.3
us (page-cache miss tail), fragmentation ratio ~78x at smoke scale (32
anchors: the resident set is dominated by slab granularity - the ratio is
scale-dependent, meaningful as a comparison between configurations, not as
an absolute), p1c1 hand-off ~330 ns/op (deep) to ~3.2 us/op (shallow, the
ring lock plus the allocator), p4c4 ~480 ns/op. The CI job stores the
JSON for comparison.

## Rollback

Build without benchmarks, or skip the family: `--only` selects families
individually. Nothing in the library changed.
