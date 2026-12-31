# FastAlloc Review Ledger

Working ledger for the audit/test/improve master assignment.
Status values: pending, running, passed, failed, skipped, blocked.

## Environment

| Item | Value |
| --- | --- |
| Repository | https://github.com/Komal-ai417/FastAlloc (local clone, read-only remote) |
| Base SHA (working base) | 820cfcd4138d157084114fae8a8cc98b1b34abb8 (default branch `main`) |
| Reference revisions from prompt | ab5c97fa7bd0a64a03bc13712a6113bb59d65081 (first audit), 122c459b736d24fc44b6f4869ac046cce4eb50fc (second review) |
| Local changes at start | none (clean clone; no user checkout was provided) |
| OS | Linux 5.10.134 x86-64 (container) |
| CPU | Intel Xeon, 2 vCPU, 1 socket, 1 NUMA node |
| RAM | 4 GB |
| Page size | 4096 |
| Compiler | GCC 14.2.0 (Debian 14.2.0-19) |
| CMake | 3.27+ required by project; using 4.5.1 (pip) |
| Python | 3.12.16 |
| Clang | not installed as a compiler (clang/MSVC build matrix blocked); clang-format 18.1.8 and clang-tidy 23.1.7 (the CI-pinned wheels) installed via pip for the static-analysis gates |
| Valgrind | not installed in the sandbox (apt unavailable); CI `valgrind` job covers it |
| git | 2.47.3 |

## Notes on scope decisions

- No user checkout was provided; the default branch is the working base as instructed.
- All work is local: no push, no issue filing, no published results.
- Rust port out of scope. C++ project only.

## Task ledger

| ID | Task | Status | Proof | Next action |
| --- | --- | --- | --- | --- |
| L1 | Baseline: inspect tracked files | passed | 78 files inventoried | done |
| L2 | Baseline: build Release (base) | passed | build/base, 0 warnings | done |
| L3 | Baseline: build Debug/FASTALLOC_DEBUG | passed | build/instrumented | done |
| L4 | Baseline: run existing tests | passed | Release 21/21, Debug 20/20 | done |
| L5 | Reproduce findings A1-A3 | passed | all already fixed at HEAD; coverage verified | done |
| L6 | Reproduce findings B4-B7 (fuzz) | passed | all fixed; new property tests added | done |
| L7 | Reproduce findings C8-C11, B1-B4 | passed | B1b/B4b live -> fixed; rest already fixed | done |
| L8 | Fix verified defects + regressions | passed | ADR-005; patch verified in clean checkout | done |
| L9 | Missing contract tests | passed | fuzz-core property tests (7); contract table mapped, gaps recorded | done |
| L10 | Reference-project research (R01-R13) | passed | 13-row table + 5 ADRs | done |
| L11 | Sanitizer builds | passed | ASan+UBSan/TSan/LSan 22/22 each | done |
| L12 | Benchmarks base vs candidate | passed | before/after harness evidence + 12-cell matrix smoke | done |
| L13 | Deliverables: ZIP, patch, report | passed | apply-check + clean-dir builds green | done |
| L14 | Section 9 R01: batched cross-thread returns + byte budget (ADR-001) | passed | `FASTALLOC_EXPERIMENT_R01`: PublishPending batches, per-queue byte budget, pressure drain; 3 R01Test cases; Release 26/26, TSan 23/23 | ADR-001 decision recorded |
| L15 | Section 9 R02: transfer cache + adaptive refill (ADR-006) | passed | `FASTALLOC_EXPERIMENT_R02`: 128-slot per-(arena,class) cache for hot classes, refill halving; 5 R02Test cases; Release 26/26, TSan 23/23 | ADR-006 decision recorded |
| L16 | Section 9 R05: span-cache decay behind a clock seam (ADR-003) | passed | `FASTALLOC_EXPERIMENT_R05`: proportional oldest-first sweep, manual clock, regression rollback, real-clock smoke; 8 R05Test cases; Release 26/26 | ADR-003 decision |
| L17 | Section 9 R10: coalesced release + dry-run hook (ADR-004) | passed | `FASTALLOC_EXPERIMENT_R10`: same-chunk run merge, dry-run counters, merge-off control; 5 R10Test cases; Release 26/26 | ADR-004 decision |
| L18 | Section 9 R12: bounded quarantine, diagnostic (ADR-002) | passed | `FASTALLOC_QUARANTINE`: per-thread FIFO, poison, UAF report, double-free rejection; 9 QuarantineTest cases; 8 existing tests adapted to delayed reuse; Release 26/26 | ADR-002 decision |
| L19 | Section 9 R04: thread-exit recycling 31/32/33 | passed | 4 `ConcurrencyTest` cases (every build, pool event hook) | done |
| L20 | Section 9 R09: boundary measurement | passed | `bench_experiments` `boundary_sweep` (cost, class waste, pool backing, spans, RSS per size) | done |
| L21 | Experiment benchmark + CI reproduction | passed | `bench_experiments` (7 scenarios, JSON, integrity gate), `run_experiments.py` (build/run/report), ci.yml `experiments` (11 rows) + `experiments-report` jobs, README commands | numbers in performance_report.md |
| L22 | Experiment builds under sanitizers / Debug / all-on | passed | R01+R02 TSan 23/23 each; R05, R10, quarantine ASan+UBSan 23/23 each; R01+Debug 22/22, quarantine+Debug 22/22 (quarantine inactive in Debug); all five in one Release tree 26/26 (30 experiment cases + 182 regular) | done |

## Findings register (my own runs, HEAD 820cfcd)

Legend: each row records what I observed executing the current checkout, not
what the brief claimed. Historical findings were reported at ab5c97fa/122c459.

| ID | Area | Status at 820cfcd | My evidence | Regression coverage |
| --- | --- | --- | --- | --- |
| A1 | slab exhaustion abort | already fixed | both named tests pass alone in Release AND instrumented Debug (exit 0); slab.h `Allocate()` doc + debug assert now allow full-slab call | tests/test_slab_unit.cpp asserts nullptr on exhaustion |
| A2 | OOM test isolation | already fixed | `OomTest.SmallAllocationFailsCleanly` passes alone and after `ThreadExitFlushesCaches` in both modes; test now uses `OomCountdownGuard`, pre-established live block, cold/warm loop, errno, recovery | tests/test_oom.cpp + guard in test_hooks.h |
| A3 | thread-exit leak | already fixed | `ThreadExitFlushesCaches` keeps all 160,000 pointers, verifies after join, frees once, checks live-block delta returns to baseline | tests/test_concurrency.cpp:176 |
| B4 | fuzz shadow/handle lifetimes | already fixed | fuzz_core.h documents and implements persistent shadow + handle order + bounded drain | NO dedicated test -> adding tests/test_fuzz_core.cpp |
| B5 | cross_frees mislabel | already fixed | no `cross_frees` symbol anywhere; sized frees reported as `sized_frees` | fuzz_differential summary line |
| B6 | realloc prefix overwrite | already fixed | old-marker verified BEFORE new store; full calloc zero check; full-payload untimed replay | fuzz_core.h checks + realloc_grow selftest |
| B7 | zero budget "success" | already fixed | `0 42` -> exit 2 + usage for both standalone and differential | arg parsing in both drivers |
| C8/B1a | ramp units | already fixed | run_ramp counts `actual_pairs`, divides by actual work, note records requested vs actual | bench_suite.cpp:486 |
| C9/B2 | batch normalization | already fixed | PairsBatch stores per-batch duration AND length; each divided by own n; note labels batch means | bench_suite.cpp:408 |
| C10/B3a | realloc-grow tag | already fixed | old tag checked before write + untimed full-payload replay + negative selftest (exit 42) | realloc_grow_selftest |
| C11/B4py | python checksum | already fixed | record-level strict `is not True` rejection; fixtures for passing/failing/missing/malformed/mixed | test_bench_compare.py:97-185 |
| B3b | cross-thread roles | already fixed | note reports "P producers + 1 consumer (N blocks)"; roles comment documents T>=2 topology | bench_suite.cpp:806 |
| **B1b** | **realloc-grow worker labeling** | **STILL PRESENT (verified)** | `run_realloc_grow(rep_ops)` ignores `g_cfg.threads`; run_matrix.sh runs realloc-grow at T=1,2,4 producing identical work under three labels; JSON records requested threads | **fixing** |
| **B4b** | **cross-thread start gate** | **STILL PRESENT (verified)** | timer `t0` taken after producers are constructed (bench_suite.cpp:~770); producer 0 can complete work before t0 (excluded from interval) | **fixing + first-push guard** |
| **N1 (new)** | **CTest exit-code gating** | **defect reproduced** | experiment: binary printing `FUZZ-CLEAN` then `exit 3` PASSES a test whose only gate is `PASS_REGULAR_EXPRESSION "FUZZ-CLEAN"`; the two fuzz smoke tests use exactly that pattern | **fixing with RequireCleanExit.cmake wrapper** |

## Reference-project research table (R01-R13)

Revisions actually read (research agents fetched and read the named key
files; GitHub API pins resolved via git ls-remote where rate-limited):

| ID | Reference (revision read) | Transferable ideas (file -> mechanism) | FastAlloc mapping | Decision |
| --- | --- | --- | --- | --- |
| R01 | snmalloc `28004f0` | byte-budget remote cache (`reserve_space`, int64 capacity per thread, reset to REMOTE_CACHE on flush); same-slab message batching (hashed ring-set + assoc ways, evict-largest); whole-segment MPSC enqueue; msgpass.cc producer/consumer/proxy topology with N_MAX_OUTSTANDING backpressure and debug_check_empty at exit | pending queues per arena+class: count cutoff (63/64/65) covered, byte cap missing; per-slab batching missing; MPSC covered | **implemented**: `FASTALLOC_EXPERIMENT_R01` batches publications (FASTALLOC_R01_BATCH) under a per-queue byte budget (FASTALLOC_R01_PENDING_KB) with a pressure drain; 3 R01Test cases; decision in ADR-001 |
| R02 | tcmalloc `cdbb11ce` | partial fetch from central freelist recorded as shortfall; coprime batch sizes force ring wraparound; low-water shrink; concurrent release test (churn threads + background release + stride-4096 fill verification); realloc NextSize 2^k +/-1 pairs | 63/64/65 cutoff boundary math partially covered; concurrent purge while others verify payloads missing; realloc boundary pairs covered by test_size_classes + audit | concurrent-purge-with-verification test idea recorded |
| R03 | mimalloc `2ee7ccf` | local vs cross-thread free lists per page; cross-thread free batching per page with MI_FREE_BATCH_BYTES byte budget; MI_SECURE_REUSE_DELAY reuse delay; page retire with MI_RETIRE_CYCLES; bounded 8-page sweeps with budget extension | local bins vs pending queues covered; byte cap missing; decay-before-drop missing | **prototyped as a diagnostic build**: `FASTALLOC_QUARANTINE` bounded per-thread FIFO (ADR-002); rejected for the default path, selectable at build time |
| R04 | rpmalloc `c886ad5d` | released heaps join global queue with release_ms time delay + orphan batch adoption; packed (offset,count) CAS tokens; heap_has_live_blocks gate before reuse (in-flight pending accounting); finalize.c zero-mappings assertion; keyorder.c destructor ordering | TLS cache recycling covered (32-cache limit); in-flight pending accounting before reuse missing; finalize/teardown ordering tests missing | teardown-ordering + zero-outstanding-span checks recorded as future tests |
| R05 | jemalloc dev `b6e0ca32` | deterministic decay tests with injected nstime_t: half-interval => new_pages/2 purged, full => all, zero => 0; clock regression guarded in decay_maybe_update_time; timer_scale atomic emulates slow clocks; rallocx validate_fill (old region keeps fill, grown tail zeroed) | FastAlloc span cache is occupancy-driven, no clock seam: time-based decay missing (incompatible as-is); deterministic-clock pattern transfers | **implemented**: `FASTALLOC_EXPERIMENT_R05` proportional oldest-first decay behind a manual/steady clock seam; zero/half/full-interval, regression, empty-period and real-clock cases (ADR-003) |
| R06 | AOSP memory_replay main `1e6049b4` | text trace format `tid: malloc ptr size`; MakeAllocationResident touches only recorded-live bytes (timing measures allocator, not page-touch); per-tid hand-shaked one-entry-at-a-time replay preserving per-thread order; mmap'd 4:1 open-addressing pointer table; VerifyTrace offline linter | trace replay: missing entirely in FastAlloc (recorded as blocked: no recorded captures downloadable in this environment; synthetic fixture format designed) | portable replay executable designed, not implemented in this pass (scope) |
| R07 | mimalloc-bench `79054440` | GNU time -f uniform columns (time rss user sys page-faults page-reclaims) over every allocator; VoidAllocatorForTest subtraction of workload cost; MEM_ACCESS_TYPE check mode separate from perf; cache-scratch false-sharing test | kernel-side RSS/faults accounting partially covered (bench_suite reads /proc RSS); cache-scratch locality test missing | cache-scratch A/B recorded as future benchmark |
| R08 | relacy `8fa4178` | bounded exhaustive schedule exploration (rl::simulate); rl::var tracks non-atomic accesses; end-state invariants asserted on EVERY explored execution; fakestd header aliases std::atomic for unmodified code | bounded model checking of pending-queue publication: missing (compatible with effort by templating queue internals) | recorded as future work (requires code restructuring; not adopted this pass) |
| R09 | Mesh master `23371f04` | fragmentation.py: 700k keys 240B + 170k keys 492B, maxmemory 100mb allkeys-lru, cgroup v2 memory.current sampling (README warns RSS double-counts aliased pages); --check gate requires feature engaged AND median >= 15% reduction vs disabled baseline | external fragmentation A/B at FASTALLOC_PAGE_CACHE_MB cap: missing | recorded as future benchmark (needs local Redis/Valkey; not available in this sandbox) |
| R10 | libpas main `1460d1a5` | adjacent-range coalescing of decommits (address-keyed min-heap, merge where next.begin == range.end); pretend_to_decommit dry-run hook asserting syscall counts; scavenger pacing 100ms tick + 300ms min empty-age; try_lock everywhere post-first commit | purge/decommit: no adjacent-span coalescing, no dry-run hook, no age gating | **implemented**: `FASTALLOC_EXPERIMENT_R10` same-chunk run merge (one madvise per run) + dry-run counters (ADR-004) |
| R11 | rpmalloc-benchmark `cada56dc` | cross_rate knob (every n iterations route a free through another thread via CAS Treiber list with ABA tagging); alignment sweep {0,8,16}; ops/CPU-second scoring (sum per-thread busy time) so results comparable across thread counts; prime-scatter alloc/free indices | remote-free-frequency sweep missing; ops/CPU-second metric missing (bench reports wall-based ops/s) | --cross-rate style knob recorded; ops/CPU-second metric recorded |
| R12 | hardened_malloc `d84693b1` | isolated-subprocess corruption tests asserting exact signal AND exact stderr diagnostic string; OPTNONE anti-optimization attribute; delayed double-free (free p, free q, free p) testing delayed detection; randomized FIFO quarantine per class | RequireCleanExit covers exit+marker; exact-stderr assertions, OPTNONE, delayed-detection tests missing; heavy quarantine incompatible with perf arena | quarantine implemented as the diagnostic `FASTALLOC_QUARANTINE` build (ADR-002); subprocess contract-test pattern recorded |
| R13 | alloc-perf-runner `54e325db` | atomic publication (temp dir, rename only after every iteration passes; failed runs never touch published dir, no retries); build_provenance.json refusal to run without suite commit; crash-marker scanning of stdout/stderr (segfault, assertion failed, double free...); env sanitization (MALLOCSTATS etc. stripped, LANG=C); Setpgid group kill with orphan-polling test | JSONL + checksum_ok: integrity covered; atomic rename publication, provenance stamp, crash-marker scan, env sanitization missing | provenance stamp + crash-marker scan proposed for bench_compare.py (future work) |

Research note: the earlier source-map files (mimalloc test-api.c, jemalloc
free_sized.c, gperftools realloc_unittest, mimalloc/rpmalloc stress tests,
snmalloc freelist_mpscq, tcmalloc cpu_cache_test, jemalloc thread_tcache,
snmalloc multi_threadatexit, zig FailingAllocator, oneTBB test_malloc_new_handler,
talc/linked-list-allocator/foonathan/Phobos allocator tests, SwiftNIO/Arrow/Netty/Go
allocator tests, CPython test_mem, .NET ArrayPool tests, Hoard threadtest,
mimalloc-bench allocator_tester, rpmalloc-benchmark main.c) were consulted via
the pinned source-map links in the brief; the ideas they contributed
(alignment/zero-size/sized-free matrices, cross-thread payload verification
with synchronized handoff, deterministic failure injection, ownership chains,
independent call counters) are the ones FastAlloc's existing suite already
implements at HEAD (tests/test_aligned*, test_concurrency, test_oom,
test_hooks.h, audit suites).



Release (build/base, GCC 14.2, -O3): 21/21 CTest entries pass; 33 suites /
178 cases in fast_alloc_tests; 12 suites / 74 cases in fast_alloc_audit_tests.
Debug+FASTALLOC_DEBUG (build/instrumented): 20/20 CTest entries pass
(audit suite excluded by documented Debug registration policy).

## Baseline test run log

Release (build/base, GCC 14.2, -O3): 21/21 CTest entries pass; 33 suites /
178 cases in fast_alloc_tests; 12 suites / 74 cases in fast_alloc_audit_tests.
Debug+FASTALLOC_DEBUG (build/instrumented): 20/20 CTest entries pass
(audit suite excluded by documented Debug registration policy).

After the change set (candidate): Release 22/22 (new entry:
fast_alloc_fuzz_tests, 7 cases), Debug 21/21, ASan+UBSan 22/22,
TSan 22/22 (406 s), LSan 22/22. `bench_suite --self-test` exit 0
(realloc corruption control: 231 hits detected; interval gate: 8/8 inside,
advanced-t0 flagged).

## Before/after benchmark-harness evidence (same host, seed 42, reps 5)

realloc-grow, ops=5000 — OLD binary built from a git archive of 820cfcd:

| T | OLD reported (identical single-thread work) | NEW (corrected) |
| --- | --- | --- |
| 1 | 689.97 ns/op, note identical for all T | 809.93 ns/op, `1/1 workers, 5000/5000 reallocs` |
| 2 | 609.80 ns/op, same work, different label | `2/2 workers` (chain count real) |
| 4 | 525.26 ns/op, same work, different label | 864.13 ns/op, `4/4 workers, 5000/5000 reallocs` |

The OLD T=2/T=4 numbers are run-to-run noise over one thread's work
presented as parallel scaling. The NEW numbers are real concurrent chains.

cross-thread (T=16, 15 producers + 1 consumer, checksum OK in all runs):

| ops | OLD (ungated) ns/op | NEW (gated) ns/op | old under-report |
| --- | --- | --- | --- |
| 1500 | 2356.58 | 4085.35 | ~42% |
| 150 | 7954.32 | 20499.01 | ~61% |

Cause (verified in source): the old driver took t0 AFTER constructing the
15 producers; producer 0's blocks completed before the interval opened and
escaped the measurement. The gated driver waits for all participants, opens
the interval, releases the gate, and verifies every producer's first push
lies at or after t0 (the guard fails the checksum otherwise).
