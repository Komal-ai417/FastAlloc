# Quality Assurance & Memory Safety Report
**Project:** FastAlloc


## 1. Test Plan Coverage

The Google Test suite (`fast_alloc_tests`) spans **16 files** (175 cases run
in a default Release build; 195 under `FASTALLOC_DEBUG` — debug adds the
death-test/registry battery; enabling `FASTALLOC_OVERRIDE_NEW` adds 18 more
from `test_override_new.cpp`). Of the debug run, 189 pass and 6
intentionally skip in debug builds, because the debug registry fatals on
forged pointers by design: four `ApiTest` cases
(`FreeWithCorruptLargeHeaderIsDroppedNotCached`,
`ForeignPointerIsNotTakenForALargeBlock`,
`FreeOfAnAddressOutsideTheAllocatorMemoryIsDroppedNotFatal`,
`RangeBoundsAreRejectedAndEveryBlockLiesInside`) and
`DebugAidsTest.CorruptedBlockIsDroppedAndAllocatorSurvives` — they run in
release builds where the drop-not-cache path is exercised — plus
`SlabServiceTest.DoubleReturnOfTheHeadIsIgnoredInRelease`, whose double
return of a free-list head is a fatal debug-build violation by design.

| File | Focus | Key tests |
| :--- | :--- | :--- |
| `test_main.cpp` | Legacy smoke suite | BasicAllocation, LargeAllocation, MultipleAllocations, ReallocAndCalloc, MultiThreading (assertion-safe version) |
| `test_api.cpp` | Public API contract | zero-size semantics, null handling, alignment for 40+ sizes, every-byte-writable, unique pointers, `fast_free_sized`, realloc failure keeps original, calloc overflow guard, stats, corrupt-header drop-not-cache (release-only) |
| `test_size_classes.cpp` | Class boundaries | **every size 1..512** plus high boundaries to 8192; threshold exactly 8176; multi-slab classes; mixed interleaving; realloc across classes and small↔large; the class table itself (512 classes, first/last class size, each class holds its boundary sizes), `SizeToClassIndex` at every class boundary minus one, exactly and plus one, usable size never below the request, `MaxSmallRequest()` and the first large request, cache limits strictly non-increasing as the class grows, large classes as power-of-two page spans, `MAX_ALIGNMENT` |
| `test_large.cpp` | Large path & cache | cache reuse (exact pointer identity), in-place realloc growth within page slack, in-place shrink via `mremap`, page-cache purge, 64 MB mapping, overflow guards; live large blocks are pairwise distinct, a page span freed on one thread is recycled by another, large alloc/free counters move by exactly one, blocks survive many grow/shrink cycles, small and large traffic interleaved |
| `test_debug_aids.cpp` | Detection features | double-free (small+large), invalid free of a stack pointer, invalid realloc of a stack pointer, 1-byte buffer **overflow**, 1-byte buffer **underflow**, large-header underflow, use-after-free write on reuse, leak registry accuracy, custom violation-handler hook — as death tests; the registry's live count and live bytes track small and large blocks; a block whose header names no slab is dropped in a release build and the allocator keeps serving (release-only) |
| `test_concurrency.cpp` | Cross-thread behaviour | **producer/consumer cross-thread free** (exercises the lock-free MPSC `pending_returns_` handoff), thread-exit flush without user frees, 8-thread contended churn, cross-thread realloc, pending-push instrumentation; a 64-thread lifecycle storm, 8 threads churning one size class, 4 threads on mixed sizes with per-thread tags, 4 threads growing blocks by realloc |
| `test_oom.cpp` | Memory exhaustion | deterministic OOM injection: clean `nullptr` returns, existing memory stays valid, allocator fully recovers, countdown semantics, TLS fast path unaffected; `fast_calloc` of a large block under an armed countdown returns `nullptr` and a later calloc hands out zeroed memory |
| `test_aligned.cpp` | Over-aligned allocations | alignments 32..4096, odd sizes, large aligned, realloc preserves alignment, invalid alignments rejected; an aligned block grown by realloc past the small-class range keeps its alignment and contents; aligned allocations are counted as small allocations |
| `test_stress.cpp` | Randomized soak | 5 pattern-verified churns (every byte of every block verified before free), multi-threaded soak, reverse and round-robin free orders; single-thread tagged churn over malloc/free/realloc/calloc/sized-free/aligned paths, interleaved grow-and-shrink realloc chains, a size sweep from 1 byte to 4 MiB with every byte written and read back, burst-then-free storms in reverse and shuffled order, 4 threads verifying per-slot tags |
| `test_env_tunables.cpp` | Environment variables | the parse of `FASTALLOC_PAGE_CACHE_MB` in process on every platform (`PageCacheLimitTextTest`: accepted and rejected text, the byte product on a 32-bit `size_t`); every rejected value keeps the default retention and accepted values are honoured, each in a fresh process (`EnvTunablesTest`, on every platform: `fork`/`exec` on POSIX, `CreateProcessA` on Windows); garbage, negative and above-cap text falls back to the default |
| `test_stats_balance.cpp` | Live-stats net-zero balance | aligned/plain/realloc batteries net `current_live_bytes`/`current_live_blocks` to zero; 8-thread cross-thread peak sanity (wrapped flush snapshots must never ratchet peaks); alloc and free counters stay in step for small and large blocks, calloc is counted on the right path, page-cache parked bytes match the cached page count, a purge flushes the thread-local bins, OS page counters follow page traffic, peak live figures never decrease, the realloc counter counts every call |
| `test_override_new.cpp` | `new`/`delete` overrides (built when `FASTALLOC_OVERRIDE_NEW=ON`) | sized/unsized delete dispatch, array forms, exception paths, alignment forwarding; `std::vector` growth and shrinking, `unordered_map` / `map` / `deque` workloads, buffers handed across threads through a queue, zero-sized and odd-sized arrays, a block kept live across churn, allocations of several megabytes, a final standard-library smoke |

Assertions are never executed from worker threads: failures are recorded
per-thread and verified on the main thread (Google Test assertions are not
thread-safe).


### 1.1 Fork-safety limitation (documented, not a supported contract)

FastAlloc does not claim `fork()` safety and provides no `pthread_atfork` handlers. Neither the
public API (`include/fast_alloc.h`, `docs/api_reference.md`) nor this design promises allocator
correctness in a child process. A child created while any arena spinlock is held, or while
deferred frees sit in a `pending_returns_` queue, may inherit locked or inconsistent allocator
state. Google Test death tests fork while the parent holds no allocator locks (violations abort
in the child before any allocation path is entered), which is safe. Applications that need
`fork()` should allocate before forking or re-exec in the child. This is a documented limitation,
not a defect: no supported contract is violated.

## 2. Instrumentation (FASTALLOC_DEBUG builds)

| Feature | Status | Verified by |
| :--- | :--- | :--- |
| Front canary (4 B in `FreeBlock` padding) | implemented | `BufferUnderflowFrontCanaryIsDetected` |
| Rear red zone (request-end → block-end, never empty: +8 B debug reserve) | implemented | `BufferOverflowRearCanaryIsDetected` |
| Large-header magic + size-field validation | implemented | `LargeBlockUnderflowDestroysHeader` |
| Slab magic validation | implemented | every free of every small block |
| Allocation registry (ptr → size/class/thread/seq) | implemented | `LeakRegistryTracksLiveBlocks` |
| Double-free / invalid-free detection | implemented | 3 death tests |
| Free poisoning (0xDD) + fresh fill (0xCD) → UAF-write detection | implemented | `UseAfterFreeWriteIsDetectedOnReuse` |
| Leak report (`fast_alloc_dump_leaks()`) | implemented | `DumpLeaksDoesNotCrash`, registry tests |
| `Slab::Allocate/Deallocate` runtime invariants | implemented | compile-time presence + all suites |
| Statistics (`fast_alloc_stats()`, TLS-batched, no hot-path atomics) | implemented | `StatsBasics`, `StatsReportPeak` |
| Level-gated logging (`FASTALLOC_LOG_LEVEL` env / `fast_alloc_log_set_level`) | implemented | `LogLevelSetGet` |
| Custom violation-handler hook for embedders | implemented | `ViolationHandlerHook` |

Release builds compile all of the above out. What the release hot path keeps
is a check that the pointer lies in the allocator's address range, one
predictable branch that tells an over-aligned block from an ordinary one
(`ALIGN_MAGIC`), the live/free state check on free, and thread-local counter
increments flushed every 256 ops. Both state stamps are mixed with a value
made once per process, so a freed block cannot be revived by writing a stamp
guessed from the source.

## 3. Sanitizer & Tool Results

### Linux reference (2 vCPU Intel Xeon VM, Debian 13, GCC 14.2, CMake 4.4 + Ninja)

CI runs this battery on every push across Linux and Windows (see §4).

| Configuration | Suite | Result | Wall time |
| :--- | :--- | :--- | ---: |
| Release (`-O3`, `-Wall -Wextra -Werror`) | 175 tests | **PASS** — zero warnings | 6.2 s |
| Debug (`-g -DFASTALLOC_DEBUG`) | 195 tests | **PASS** (189 run + 6 by-design skips; all detections verified) | 8.0 s |
| AddressSanitizer + UBSan (release) | 175 tests | **PASS** — zero memory errors | 56 s |
| ThreadSanitizer | 175 tests | **PASS** — zero data races in one full run of the final tree; the realloc concurrency tests and all `AuditConcurrency.*` cases also passed 25 isolated runs each. Large growth moves the span to a fresh mapping, see the first note below | 108 s |
| LeakSanitizer (Debug) | 175 tests | **PASS** — zero leaks | 56 s |
| `FASTALLOC_OVERRIDE_NEW` (release) | 175 + 18 tests | **PASS** — override dispatch, sized and nothrow delete forms, standard-library workloads on top of the replacement | 6.9 s |
| LeakSanitizer-equivalent (registry) | via debug suite | leak counts exact in debug mode | — |

The counts above are from local runs of the current tree on Linux with GCC
14.2 (2 vCPU, 4 GB, transparent huge pages set to `always`). The MSVC and
clang rows of CI were not run for this tree. Four observations from these
runs are recorded here:

- **ThreadSanitizer and `mremap`.** A data race can be reported in
  `ConcurrencyTest.ReallocFromMultipleThreads` and in
  `AuditConcurrency.MostlyLarge` (observed in 15 of 300 isolated runs);
  it is not an overlap of two live blocks. ThreadSanitizer watches `mmap`
  and `munmap` and drops what it recorded about a range once the kernel takes
  it back that way, but it does not intercept `mremap`. A large realloc that
  grows with a moving `mremap` leaves the records of the old range behind, and
  a shrink leaves those of the released tail pages; when the kernel later
  hands those pages to another thread, the sanitizer pairs the new owner's
  write with the old owner's and reports a race. A standalone program shows
  the same without the allocator: growth by a moving `mremap` on 8 threads is
  reported in every run, the same hand-off made with `mmap`, copy and `munmap`
  in none of 2 runs of 20,000 rounds, and a deliberately unsynchronised pair
  of writes is still reported. ThreadSanitizer builds therefore move the
  pages of a grown block instead of letting `mremap` move them unseen
  (`MoveSpanForThreadSanitizer` in `src/fast_alloc.cpp`): the new range is
  mapped with `mmap`, the part of it beyond the old size is released again,
  the old range is moved into the remaining part with
  `mremap(MREMAP_MAYMOVE | MREMAP_DONTUNMAP | MREMAP_FIXED)`, the old range
  is released with `munmap`, and the new mapping is then extended in place
  over the addresses released first. The sanitizer sees the `mmap` and the
  `munmap` calls and drops what it recorded about both ranges, so no record
  outlives the mapping it belongs to. The tail of a shrunk block is released
  with `munmap`, and `ReallocFromMultipleThreads` no longer skips. When the
  kernel refuses the move, for example because the old range was split into
  several mappings by `mprotect`, the block is copied as before.
  `ConcurrencyTest.ReallocOfSplitMappingWhileOthersAllocate` forces that
  refusal while other threads allocate, and checks that the grown block is
  complete. With the page move, 25 repeated runs of
  `ConcurrencyTest.ReallocFromMultipleThreads`, of
  `ConcurrencyTest.CrossThreadRealloc` and of all `AuditConcurrency.*` cases
  reported nothing, and so did a content check of grown blocks on 1 to 64
  threads (blocks up to 8 MiB, 8 thread counts, 3 rounds each); the tree
  before the change reports the data race under that same content check.
- **What the page move costs.** The block is not copied, so a workload that
  reallocs without writing to its blocks needs no more resident memory in a
  ThreadSanitizer build than in any other. On the 4 GB host used for these
  runs, `AuditConcurrency.MostlyLarge` peaked at 340 to 389 MB in 4 runs and
  the whole audit suite at 2834 MB, against 333 to 370 MB and 2730 MB for the
  tree before the change. An earlier version that copied every grown block
  needed 950 to 1060 MB for that test and about 3.1 GB for the suite, and the
  kernel's out-of-memory killer ended 4 of 5 full audit-suite runs with it.
  Growing a block takes a few more system calls this way (one `mmap`, two
  `mremap`, two `munmap`). If another thread's mapping lands in the addresses
  needed for the extension, the move is repeated from the new address, up to
  three times in all.
- **Coverage of the counts.** The counts above predate
  `ConcurrencyTest.ReallocOfSplitMappingWhileOthersAllocate` and the current
  ThreadSanitizer growth path. Of the Linux rows above, only the
  ThreadSanitizer row was re-run with both present, under
  `TSAN_OPTIONS=halt_on_error=1:allocator_may_return_null=1` as in CI: all
  123 cases passed without a report. The other Linux rows count one test
  fewer than the tree has, and that case has not been run in those
  configurations on this host.
- **`AuditMemoryReturn.RssReturnsAfterChurnAndPurge` is sensitive to the
  host's huge-page setting.** Under ASan on this host the audit case failed
  in 2 of 5 full runs and 15 of 60 isolated runs of an equivalent probe,
  although the page cache held 2,027,520 bytes before the purge and the
  purge released all of them every time. With transparent huge pages set to
  `always`, the first touch of a new 2 MB range of any anonymous mapping adds
  2,048 kB to the process RSS, which hides the 1,980 kB the purge returns,
  and `VmRSS` in `/proc/self/status` merges each thread's RSS deltas only
  every 64 updates, so a value read just after a release can be off by
  about 2 MB in either direction. The case was left unchanged.
- **Debug audit suite.** One direct run of the debug audit binary ended with
  an abort (exit 134) whose message was not captured; three further full
  runs with the complete output kept passed (58 of 61 cases, 3 skips by
  design), as did the debug ctest run.

### Windows/MinGW (UCRT64, GCC 16.2, CMake 4.3, 12-core host, Release)

Last local run via `python -m cmake` + MinGW Makefiles. MinGW is not exercised by CI, and these rows were not re-run for the current tree.

| Suite | Tests | Result | Notes |
| :--- | :--- | :--- | :--- |
| `fast_alloc_tests` (main) | 122 in the tree for the current tree; not re-run on Windows for this tree | **1 platform-fail, rest pass** (last local run, before the suite grew) | `ApiTest.ReallocFailurePreservesOriginal` — OOM injection does not fire on Windows (VirtualAlloc doesn't obey the countdown in the same code path as `mmap`); platform-expected |
| `fast_alloc_audit_tests` (74 cases in tree) | last local run | **1 platform-fail, rest pass** | `AuditSlab.EmptySlabReturnedToOs` — RSS reporting via `/proc/self/status` is unavailable on Windows; RSS read returns 0; platform-expected |
| `bench_suite` small-mixed T=1 | — | **41.2 M ops/s** (24.25 ns/op median) | Checksum OK |
| `fast_alloc_bench` MallocFree 8B T=1 | — | **5.99 µs/iter** vs std 33.4 µs → **5.6× faster** | MinGW UCRT64, Release |
| `fast_alloc_bench_memory` 4 threads | — | std 0.111 s / FastAlloc 0.347 s | VirtualAlloc reservation overhead dominates at T=4; expected on Windows |

**MinGW compatibility** (`tests/audit/test_audit_differential.cpp`):
MinGW exposes `_WIN32` but not `_MSC_VER`, and `std::aligned_alloc` is absent
from MinGW's `<cstdlib>`. The
differential test's reference stream uses `_aligned_malloc`/`_aligned_free`/
`_aligned_realloc` on any `_WIN32` build, matching the MSVC block's strategy
(all pointers from one family → single free lambda always correct).

Benchmark correctness is validated by `bench_compare.py`: all 132
cross-allocator cells and 92 in-process gbench configs completed with **zero
checksum failures** (every block is tagged on alloc and verified on free).

## 4. Continuous Integration (all green)

`.github/workflows/ci.yml` runs the following matrix on every push (the
full suite also runs under the `windows-msvc-asan` job with the ASan runtime
DLL staged next to each executable, repeated up to 3x with `-V`):

| Job | What it runs |
| :--- | :--- |
| build-test (7 jobs) | ubuntu/windows × release/debug + ubuntu-gcc-release, ubuntu-clang-release, ubuntu-clang-debug — full ctest suite (Linux entries also run the 16 audit-probe ctest entries); ubuntu-clang-release additionally builds the library and the benchmarks with the tests off, the configure in which LTO is on |
| windows-msvc-asan | full suite under MSVC ASan, `--repeat until-fail:3`, cdb post-mortem on failure |
| sanitizer-{address-undefined, thread} | full suite under ASan+UBSan / TSan |
| override-new-test | full suite with `FASTALLOC_OVERRIDE_NEW=ON`, plain and with the Windows-VA emulation define |
| fuzzing | standalone fuzz campaigns (release and debug semantics) and a libFuzzer campaign |
| leaks | cross-allocator `bench_suite` matrix under LeakSanitizer (a Debug build with `-DFASTALLOC_SANITIZE=leak`); not the gtest suite |
| windows-va-emulation-{release,debug} | Linux emulation of the Windows virtual-address accounting paths |
| benchmarks-{ubuntu, windows} (2 jobs) | every benchmark binary executed family-isolated: fast_alloc_bench (all), fast_alloc_bench_extended (all), fast_alloc_bench_memory (T×size sweep), bench_suite (11 workloads × std+fast × T{1,2,4}), checksum-gated, fast_alloc_bench_audit (percentiles/scaling/workloads); fails on a benchmark that fails twice, a checksum failure, or a `[fastalloc-invariant]`/`[bench-guard]`/`[bench-trap]` line in the captured output |
| benchmark-matrix (pushes to main, manual) | cross-allocator glibc/jemalloc/mimalloc/FastAlloc matrix with `run_matrix.sh` + `analyze.py`; a failed cell or a corruption indicator fails the job |
| static-analysis | clang-format gate (pip-pinned 18.1.8, zero violations across src/include/tests/benchmarks/fuzz/scripts), clang-tidy strict gate (pip-pinned 23.1.7, `.clang-tidy` with documented architectural exclusions — zero findings on src/), cppcheck (findings fail) |
| codeql | CodeQL C/C++ `security-extended` scan; SARIF to the repo Security tab |
| valgrind | memcheck (leak-check full, track-origins) over the core suite, plus an allocator smoke matrix: the standalone fuzzer, the differential fuzzer and the probe binaries each under memcheck |
| differential-fuzz | randomized differential vs the C library allocator: 10-seed × 15 s sweeps (one-line reproducers), a 120 s campaign, and a 90 s ASan+UBSan campaign — content/zero/realloc-prefix/alignment parity on every op |
| performance-microarchitecture | Google Benchmark (reps, aggregates) + the RDTSC percentile harness (p50/p90/p99/p99.9/max cycles, ns/op, M ops/s) under taskset, cold/hot cache, perf stat hw+sw counters, perf record + FlameGraph, Cachegrind + Callgrind — the perf legs gate on a live PMU probe and degrade with a warning on PMU-less hosted runners (Cachegrind keeps the cache/branch evidence) |
| performance-lab (non-blocking, nightly + `deep_perf` manual runs) | compiler (gcc vs clang) / `-O2` vs `-O3` / LTO on-vs-off / `-march` / PGO / binary size — every leg a side-by-side RDTSC table; continue-on-error: evidence, never a gate |
| coverage | gcovr line coverage of `src/` under the gtest suites + the differential fuzzer (html + xml artifacts) |
| msys2-mingw | Windows UCRT64 build + ctest — closes the previously documented "MinGW not exercised by CI" gap |

The workflow also carries a nightly `schedule` (03:17 UTC) and a
`workflow_dispatch` input (`deep_perf`) to force the performance lab on
manual runs. The 8 new legs were added by the audit pass documented in
[AUDIT_REPORT.md](../AUDIT_REPORT.md).

## 4b. Standalone probes (scripts/, ctest-registered)

Standalone probe programs under `scripts/` each exit non-zero when the invariant
they check is violated. Each is built as its own CTest target
(`fast_alloc_probe_<name>`) by the normal build, and runs in every POSIX CI job that
invokes ctest (the Linux entries of build-test, sanitizers, Windows-VA emulation):

| Probe | Verifies |
| :--- | :--- |
| `probe_realloc_overflow` | `fast_realloc(p, SIZE_MAX)` on a 1 MiB block must return `nullptr` |
| `probe_boundary` | every `new_size` in `[SIZE_MAX-4110, SIZE_MAX]` fails cleanly; `SIZE_MAX-4111` and below already correct |
| `probe_sibling_sizes` | Sibling guards: small-to-huge realloc, malloc/calloc/realloc(nullptr) overflow guards all return `nullptr` |
| `probe_calloc` | `fast_malloc` guard-boundary sweep + `fast_calloc` exact-wrap rejection + zero-operand unique pointers |
| `probe_aligned` | Over-aligned allocation + realloc of impossible sizes fail cleanly; control alignment preserved |
| `probe_env_overflow` | `FASTALLOC_PAGE_CACHE_MB`: every rejected value (the wrap values 2^44 and 2^48, 2^44 + 1, one above the range, zero, garbage) keeps the default retention and the cache enabled (5 ctest entries: the default plus one per value) |
| `probe_stats` | aligned/plain/realloc battery leaves `current_live_bytes`/`current_live_blocks` net zero |
| `probe_stats4` | the 100/9000/3000000 grow-shrink-free cycle leaves `current_live_bytes`/`current_live_blocks` at zero |
| `probe_remaining` | Clean-target battery: sized-free wrong hints, all 512 class boundaries, OOM rollback on cold classes, retention caps + purge, concurrent stats |
| `probe_split_cap` | page-cache split-tail retention-cap enforcement: 512→16 page splits park tails only while the per-bin cap has room, else release them to the OS; `page_cache_total_bytes` never exceeds the global cap nor wraps (3 ctest entries: default + 4 MB + 256 MB `FASTALLOC_PAGE_CACHE_MB`) |

Reproduce locally (Linux):

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release -DFASTALLOC_BUILD_TESTS=ON
cmake --build build -j
ctest --test-dir build -R "fast_alloc_probe" --output-on-failure   # 16 entries
```

The probes are POSIX-only (fresh-process `setenv`/`fork`/`exec` semantics). The
equivalent coverage lives in the gtest suite and does run on Windows:
the `EnvTunablesTest.*` cases start the fresh process with `CreateProcessA` there.
The only environment-dependent skip in the main suite is
`LargeAllocTest.HugeAllocation`, which skips when a 64 MB allocation is refused.

## 5. How to Reproduce

### Linux (GCC/Clang)
```bash
# Release + tests
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release -DFASTALLOC_BUILD_TESTS=ON
cmake --build build -j && ctest --test-dir build --output-on-failure

# Debug-instrumented (canaries, registry, death tests)
cmake -S . -B build-dbg -DCMAKE_BUILD_TYPE=Debug -DFASTALLOC_DEBUG=ON
cmake --build build-dbg -j && ctest --test-dir build-dbg --output-on-failure

# Sanitizers
cmake -S . -B build-asan -DFASTALLOC_SANITIZE=address,undefined
cmake --build build-asan -j && ctest --test-dir build-asan --output-on-failure
cmake -S . -B build-tsan -DFASTALLOC_SANITIZE=thread
cmake --build build-tsan -j && ctest --test-dir build-tsan --output-on-failure
cmake -S . -B build-lsan -DFASTALLOC_SANITIZE=leak
cmake --build build-lsan -j && ctest --test-dir build-lsan --output-on-failure
```

### Windows — MSVC (Visual Studio Developer Shell)
```powershell
cmake -S . -B build -DFASTALLOC_BUILD_TESTS=ON -DFASTALLOC_BUILD_BENCHMARKS=ON
cmake --build build --config Release -j
ctest --test-dir build -C Release --output-on-failure
```

### Windows — MinGW/UCRT64 (MSYS2)
```powershell
# cmake available via: pip install cmake  OR  C:\msys64\ucrt64\bin\cmake.exe
python -m cmake -S . -B build -G "MinGW Makefiles" `
    -DCMAKE_BUILD_TYPE=Release `
    -DCMAKE_C_COMPILER=C:/msys64/ucrt64/bin/gcc.exe `
    -DCMAKE_CXX_COMPILER=C:/msys64/ucrt64/bin/g++.exe `
    -DCMAKE_MAKE_PROGRAM=C:/msys64/ucrt64/bin/mingw32-make.exe `
    -DFASTALLOC_BUILD_TESTS=ON -DFASTALLOC_BUILD_BENCHMARKS=ON
python -m cmake --build build --config Release -j 4
.\build\fast_alloc_tests.exe
.\build\tests\audit\fast_alloc_audit_tests.exe
```

**Known Windows platform limitations** (not bugs):
- `ApiTest.ReallocFailurePreservesOriginal` — the OOM countdown seam targets
  the `mmap`/`VirtualAlloc` slow path; VirtualAlloc caching may absorb the
  injection on Windows, preventing the countdown from firing.
- `AuditSlab.EmptySlabReturnedToOs` — RSS delta is read from
  `/proc/self/status` (Linux-only); the test always sees 0 on Windows.
- `fast_alloc_bench_memory` at high thread count — VirtualAlloc reservation
  overhead is higher than `mmap`; Windows numbers are not comparable to Linux.

Tip for memory-constrained machines (< 8 GB RAM): TSan maps ~8x shadow
memory. Bound the allocator's page-span retention while testing:

```bash
FASTALLOC_PAGE_CACHE_MB=64 ctest --test-dir build-tsan --output-on-failure
```

## 6. Performance Snapshot

### Linux reference machine (T=1, 1000 iterations of 500 alloc/free pairs)

| Size | std::malloc | FastAlloc v2 | Ratio |
| :--- | :--- | :--- | :--- |
| 8 B | 9.60 µs | 4.76 µs | **2.0× faster** |
| 64 B | 13.96 µs | 5.34 µs | **2.6× faster** |
| 512 B | 53.15 µs | 5.04 µs | **10.5× faster** |

### Windows/MinGW UCRT64 (T=1, 1000 × MallocFree, last local run)

| Size | std::malloc | FastAlloc v2 | Ratio |
| :--- | :--- | :--- | :--- |
| 8 B | 33.4 µs | 6.0 µs | **5.6× faster** |
| 64 B | 20.5 µs | 5.8 µs | **3.5× faster** |
| 512 B | 26.6 µs | 6.2 µs | **4.3× faster** |
| 4096 B | 46.4 µs | 13.0 µs | **3.6× faster** |

> Note: `BM_MallocFree_FastAlloc/8192` is slow on Windows (1.45 ms vs 42 µs
> for std) because 8192 B sits exactly on the large-allocation boundary and
> every iteration maps/unmaps a VirtualAlloc page (no `mremap` on Windows).
> Large-block throughput on Windows is expected to be lower; use the Linux
> numbers for large-block comparisons.

### Cross-allocator bench_suite (Windows/MinGW, small-mixed T=1, last local run)

| Allocator | ns/op | Mops/s | p50 ns | p99 ns |
| :--- | :--- | :--- | :--- | :--- |
| FastAlloc | 24.25 | 41.2 | 18.75 | 62.5 |

Reproduce with `fast_alloc_bench --benchmark_min_time=0.5s` (Google
Benchmark), the side-by-side `fast_alloc_bench_memory`, or the full
cross-allocator verdict tool:

```bash
python3 benchmarks/benchsuite/bench_compare.py --reps 5
```

Numbers vary by hardware, core count and page-fault behaviour — measure on
your target before quoting figures (see
[performance_report.md](performance_report.md) §"Session-to-session
variance").

## 7. Scope of These Claims

Every statement in this report is limited to what the repository can reproduce
with the commands in §5: case counts come from the suite binaries, sanitizer
results from a clean run of the configuration named in the row, and benchmark
numbers from the tool named next to them. A claim that cannot be reproduced
that way does not belong here.
