# ADR-016: AOSP trace ingestion (scaffolding)

## Status

Scaffolding implemented and self-tested: the trace format, the parser +
validator, the conversion to the section-15 byte-program replay, and the
oracle. Ready for a real capture from an AOSP device; the bundled
`sample_trace.txt` (600 events) is synthetic and exercises the whole
pipeline.

## What was built

- `tools/aosp/README.md`: the format (`PAGESIZE`, `A id tid ts size ptr`,
  `F id tid ts ptr`), a starter LD_PRELOAD/malloc-debug capture shim for
  the device, and the honest limits (the capture shim must stay minimal;
  realloc/calloc are logged as their resulting A events).
- `tools/aosp/parse_aosp_trace.py --trace F`:
  - validation: increasing op ids, pointers unique while live, every F
    frees a live pointer exactly once, positive sizes;
  - `--byte-program F`: converts the logical sequence to the fuzz-core
    ISA. The ISA cannot name arbitrary sizes, so sizes are approximated
    to the ISA grid and the per-alloc rounding error is reported;
  - `--oracle BIN [--report F]`: replays the converted program through
    `replay_debugger --run` - every fuzz-core invariant runs on the
    captured size/lifetime sequence.
- ctest: `tool_aosp_parser_self_test` runs the parser on the sample.

## Design decisions

- The oracle replays the LOGICAL sequence (sizes and lifetimes), not the
  addresses: FastAlloc's addresses differ from AOSP's, so pointer-level
  comparison is meaningless. Peak-live carryability and lifetime
  discipline are what a capture can honestly pin.
- The trace format has no separate realloc/calloc opcodes ON PURPOSE: the
  capture shim must stay a few lines; anything richer belongs in the
  replay layer, not on the device.
- A leaked-at-end pointer set is reported, not rejected: real captures
  leak (finalization order); the replay drains it deterministically.

## Rollback

The scaffolding is two files plus a fixture; remove the ctest entry and
the directory. Nothing in the library changed.
