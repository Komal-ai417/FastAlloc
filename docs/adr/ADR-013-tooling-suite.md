# ADR-013: The section-15 tooling suite

## Status

Implemented behind `FASTALLOC_BUILD_TOOLS` (default ON): the interactive
replay debugger (with logical checkpoints and recovery verification), the
live allocator view, the memory-layout visualizer (text + SVG), the
offline HTML dashboard, and the soak runner. All link the library sources
directly so the introspection hooks see inside the real allocator.

## Question

Section 15 wanted the deterministic byte-program replay (which round 1
already had as the fuzz core) extended into: an interactive replay
debugger, logical checkpoints/recovery, a live allocator view,
memory-layout visualization, and an offline HTML dashboard.

## What was built

- `tools/replay_debugger` - drives the fuzz core one op at a time.
  Commands: step/continue/break/info/layout/checkpoint/recover/quit;
  batch modes `--run`, `--checkpoint F --at N [--verify-recovery]`,
  `--recover F`. A checkpoint is the LOGICAL state (op cursor, live
  handles, live bytes, the counter set); recovery replays the prefix into
  a fresh shadow and requires the state to be reproduced exactly
  (physical addresses may differ - the logical state may not).
- `tools/live_view` - a workload driver with fixed-interval sampling:
  RSS, live bytes/blocks, page-cache bytes, TLS blocks, span bins as one
  JSONL line per sample.
- `tools/layout_viz` - after a deterministic mixed workload: per-class TLS
  occupancy and per-page-bin span counts, as text bars, SVG and JSONL.
- `tools/dashboard.py` - offline, self-contained HTML (inline SVG, no
  JS/CSS dependencies): summary cards, the RSS/live chart, the cache
  occupancy chart and the layout bar chart from the tools' JSONL.
- Two always-on introspection hooks back the tools (read-only,
  out-of-line, zero cost when nothing calls them):
  `FastAllocTestPageBinCounts` and `FastAllocTestTlsBinCounts`.
- ctest smokes for every tool through RequireCleanExit (marker + exit 0).

## Boundaries (honest ones)

- The live view samples the SAMPLING thread's TLS (a thread cache is
  per-thread by definition); the dashboard labels it accordingly.
- The replay debugger is single-threaded: it replays the byte-program ISA,
  so concurrency protocols are covered by the R08 models, not here.
- Checkpoints are logical, not physical: FastAlloc cannot snapshot raw
  memory and stay honest about it. Recovery = deterministic re-execution
  of the prefix with invariant checking at every op.

## Rollback

`-DFASTALLOC_BUILD_TOOLS=OFF`. Nothing in the default library changed
beyond the two out-of-line read-only hooks.
