# AOSP malloc/free trace ingestion (scaffolding)

Ready for a capture you provide: the parser validates a trace, the oracle
replays its size/lifetime sequence against the real allocator through the
section-15 byte-program replay, and reports divergence.

## The trace format

One text event per line (whitespace-separated, `#` starts a comment):

```
# header line: page size and (optionally) the capture's max size class
PAGESIZE 4096

# an allocation: op id, thread id, timestamp (ns, monotonic), size, pointer
A 1 1042 96 0x7f8a1c000000
# a free: op id, thread id, timestamp, pointer (size unknown on AOSP)
F 2 1101 0x7f8a1c000000
```

* `A id tid ts size ptr` - a `malloc(size)` (or `calloc`) that returned `ptr`.
* `F id tid ts ptr` - a `free(ptr)`. AOSP's public hooks do not see the size
  on free; the oracle matches frees to allocations by pointer identity.
* Op ids are unique and increasing (the capture order). Pointers are unique
  while live: a second `A` with a live pointer, or an `F` of a pointer that
  is not live, is an invalid trace (the parser rejects it, as it would
  reject a real allocator bug in the trace).

## How to capture on AOSP (what this scaffolding expects)

Any AOSP build that can link a small library exposing `malloc`/`free` hooks
(MallocDebug plugins, `libc.debug.malloc`, or your own `LD_PRELOAD`) can
write this format: log `(id, tid, ts, size, ptr)` on every `malloc` and
`(id, tid, ts, ptr)` on every `free`, then pull the file with `adb pull`.
A starter shim (NOT part of the build - it lives in your device image):

```c
// aosp_trace_hook.c - LD_PRELOAD it, or build it as a malloc debug plugin.
#include <dlfcn.h>
#include <stdio.h>
#include <stdint.h>
static FILE* g_log;
static uint64_t g_op;
__attribute__((constructor)) static void open_log(void) {
    g_log = fopen("/data/local/tmp/fastalloc_trace.txt", "w");
    fprintf(g_log, "PAGESIZE 4096\n");
}
static void* (*real_malloc)(size_t);
void* malloc(size_t n) {
    if (!real_malloc) real_malloc = dlsym(RTLD_NEXT, "malloc");
    void* p = real_malloc(n);
    if (g_log) fprintf(g_log, "A %llu %u %lld %zu %p\n",
                       (unsigned long long)++g_op, gettid(),
                       (long long)now_ns(), n, p);
    return p;
}
void free(void* p) {
    if (g_log) fprintf(g_log, "F %llu %u %lld %p\n",
                       (unsigned long long)++g_op, gettid(),
                       (long long)now_ns(), p);
    ((void(*)(void*))dlsym(RTLD_NEXT, "free"))(p);
}
```

## Parse, validate, convert, replay

```bash
# 1. Validate the trace (sequence discipline, live-set bookkeeping, stats).
python3 tools/aosp/parse_aosp_trace.py --trace trace.txt

# 2. Convert it to a byte-program for the replay pipeline (section 15):
#    every A(size) becomes an alloc op, every F frees the handle.
python3 tools/aosp/parse_aosp_trace.py --trace trace.txt --byte-program trace.fpp

# 3. Oracle: replay the program against the real allocator; every invariant
#    of the fuzz core (aliasing, markers, realloc prefixes) runs on your
#    capture's size/lifetime sequence. --against is the replay_debugger.
python3 tools/aosp/parse_aosp_trace.py --trace trace.txt \
    --oracle build/tools/replay_debugger --report trace_oracle.md
```

The oracle replays the LOGICAL sequence (sizes and lifetimes), not the
addresses: FastAlloc's addresses differ from AOSP's, so pointer-level
comparison is meaningless. What is compared:

* every trace allocation must succeed (an allocator weaker than the traced
  one fails the capture);
* the live-set curve must be carryable: the peak live bytes of the replay
  must not exceed the trace's peak live bytes by more than the class
  rounding slack (reported per size class);
* the frees must respect the trace's lifetimes exactly (a double free in
  the replay is a defect; a double free in the TRACE is rejected by the
  parser before the replay).

## Limits (honest ones)

* Multi-threaded captures: the parser preserves the per-thread order and
  interleaves events by trace order; the replay is single-threaded, so it
  exercises the allocator's single-thread behaviour on the captured mix.
* `realloc`/`calloc`/aligned calls: log them as A (their result size) plus
  F (the old pointer, for realloc's move) if you want them modelled; the
  format has no separate opcodes on purpose (the capture shim must stay
  minimal).
* The sample trace (`sample_trace.txt`) is synthetic, for wiring tests and
  the CI smoke; a real capture replaces it 1:1.
