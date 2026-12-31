# Assembly analysis of the hot paths (section 14)

Measured on the review host (2 vCPU sandbox, GCC 14.2, `-O3`, release
build) with `scripts/asm_hot_paths.sh` - every number below is generated
by that script, not hand-counted:

```bash
./scripts/asm_hot_paths.sh                     # the table
./scripts/asm_hot_paths.sh build/libfast_alloc.a --disasm
```

## The two layers of the hot path

FastAlloc's per-operation cost is two layers:

1. **The inline layer** (`src/tls_cache.h`, compiled into every caller): a
   TLS bin pop (load head, load next, store head, decrement count, stamp
   the canary) on alloc; the mirror image on free. This layer has no call,
   no lock, no branch outside the null and state checks - it is what the
   single-thread benchmarks measure at ~26-36 ns/op (which at ~3 GHz is
   roughly 80-100 cycles including the load/store misses).
2. **The out-of-line layer**: the slow paths the inline layer routes to.
   These are the symbols the script can count:

| symbol (release build, -O3) | instructions | data moves | stores (approx) | branches+calls |
| --- | --- | --- | --- | --- |
| `fast_malloc` | 169 | 53 | 64 | 39 |
| `fast_free` | 264 | 73 | 84 | 60 |
| `fast_free_sized` | 156 | 37 | 46 | 30 |
| `fast_calloc` | 31 | 9 | 14 | 9 |
| `fast_realloc` | 435 | 118 | 130 | 115 |
| `fast_aligned_alloc` | 59 | 13 | 25 | 12 |
| `TLSCache::AllocateBlockSlow` | 167 | 50 | 53 | 35 |
| `TLSCache::DeallocateBlockSlow` | 104 | 33 | 24 | 22 |
| `TLSCache::AllocateLargeCached` | 89 | 24 | 35 | 16 |
| `TLSCache::DeallocateLargeCached` | 52 | 17 | 31 | 5 |

(`AllocateBatch` is a template-split symbol; the script's table covers the
symbols `nm` keeps intact - regenerate locally for your build.)

## How to read the counts

* `fast_malloc` (169 instructions): the full public entry - class
  rounding, the debug hooks, the zero-size contract, the large-boundary
  branch and the call into the inline TLS layer. The steady-state
  allocation executes a small PREFIX of this: the class computation
  (~6 instructions) plus the inline bin pop. The rest is boundary and
  slow-path code the steady state never enters.
* `fast_free` (264): dominated by the plausibility guards - the pointer
  validation, the canary state check, the quarantine branch (compiled out
  in the default build; the count above is the default build) and the
  cross-class routing. This is the reviewed hardening: freed on purpose,
  measurable in the listing.
* `fast_realloc` (435): the most expensive entry - it must decide between
  in-place tail extension, class move, and the large path, each with its
  copy loop. The benchmarks show it is not a hot path for server mixes;
  the instruction count explains why.
* The instruction counts are static; the per-operation cost in the
  benchmark reports (`bench_experiments`) is the dynamic truth - a
  169-instruction function whose steady path is ~20 instructions costs
  what those 20 cost.

## Per-operation instruction estimates

Combining the listings with the benchmark timings (quick scale, medians of
5, `bench_experiments hot_class` ~36 ns/op, `boundary_sweep` ~25-40
ns/op): the steady small alloc/free cycle executes on the order of 30-60
instructions per operation including both layers - consistent with the
inline layer (6-10) plus the class computation and the guards of the
out-of-line prefixes. For comparison, the same benchmarks measured glibc
at 21-25 ns/op on this host (`benchmarks/benchsuite/run_matrix.sh`), i.e.
FastAlloc pays a measurable but small hardening premium (the canary state
machine and the plausibility guards) for its double-free and wild-pointer
defences.

## What this analysis is for

Section 14 asks where the cycles go. The answer for this allocator: not
into instructions - the steady path is short and dominated by memory
accesses - but into (a) the TLS cache-line misses the inline layer takes
on a cold thread, (b) the canary stamp/check pair on every handoff, and
(c) the refill batches every `CACHE_LIMITS[class]/2` misses. Each is
quantified by the experiments of round 1 (R01, R02, R01B) rather than by
instruction counts alone.
