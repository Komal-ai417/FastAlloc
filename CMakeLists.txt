cmake_minimum_required(VERSION 3.15)
project(FastAlloc VERSION 2.0.0 LANGUAGES CXX)

# Enforce C++17 or higher
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED True)

# Project options
option(FASTALLOC_BUILD_TESTS "Build unit tests" ON)
option(FASTALLOC_BUILD_BENCHMARKS "Build performance benchmarks" ON)
option(FASTALLOC_BUILD_FUZZ "Build entropy-driven fuzz harnesses (standalone; no libFuzzer dependency)" OFF)
option(FASTALLOC_OVERRIDE_NEW "Override standard new/delete operators" OFF)
option(FASTALLOC_DEBUG "Enable debug instrumentation (canaries, red zones, poison, registry, leak dump)" OFF)
option(FASTALLOC_SANITIZE "Sanitizer preset: address|thread|leak|undefined|address,undefined (empty = off)" "")

# Baseline instruction set for Release builds. "native" is the default; the
# performance CI leg overrides it with x86-64-v3 because Valgrind's
# Cachegrind/Callgrind (3.22/3.24) cannot decode the AVX-512 (EVEX)
# instructions -march=native emits on runners that expose them (SIGILL,
# exit 132), and the microarchitecture job runs exactly those tools on the
# Release build.
set(FASTALLOC_MARCH "native" CACHE STRING
    "-march baseline for Release builds (native | x86-64-v2 | x86-64-v3 | ...)")

# ---------------------------------------------------------------------------
# Threads (the library itself uses pthreads on POSIX: pthread_key_create etc.)
# ---------------------------------------------------------------------------
set(THREADS_PREFER_PTHREAD_FLAG ON)
find_package(Threads REQUIRED)

# ---------------------------------------------------------------------------
# Debug instrumentation
# ---------------------------------------------------------------------------
if(FASTALLOC_DEBUG)
    add_definitions(-DFASTALLOC_DEBUG)
endif()

# ---------------------------------------------------------------------------
# Sanitizers
# ---------------------------------------------------------------------------
if(FASTALLOC_SANITIZE AND NOT MSVC)
    add_compile_options(-fsanitize=${FASTALLOC_SANITIZE} -fno-omit-frame-pointer -g)
    add_link_options(-fsanitize=${FASTALLOC_SANITIZE})
elseif(FASTALLOC_SANITIZE AND MSVC)
    add_compile_options(/fsanitize=address /Zi)
    add_link_options(/INCREMENTAL:NO /DEBUG)
endif()

# ---------------------------------------------------------------------------
# MSVC ASan runtime staging
#
# /fsanitize=address + dynamic CRT (/MD) requires clang_rt.asan_dynamic-x86_64.dll
# at runtime. The DLL resides within the MSVC toolset directory. Copying the DLL
# next to each executable makes the test executables self-contained and runnable
# regardless of whether the MSVC toolset directory is on the system PATH.
# ---------------------------------------------------------------------------
set(FASTALLOC_ASAN_DLL "")
if(MSVC AND FASTALLOC_SANITIZE)
    get_filename_component(FASTALLOC_MSVC_BIN_DIR "${CMAKE_CXX_COMPILER}" DIRECTORY)
    set(FASTALLOC_ASAN_DLL_CANDIDATE
        "${FASTALLOC_MSVC_BIN_DIR}/clang_rt.asan_dynamic-x86_64.dll")
    if(EXISTS "${FASTALLOC_ASAN_DLL_CANDIDATE}")
        set(FASTALLOC_ASAN_DLL "${FASTALLOC_ASAN_DLL_CANDIDATE}")
    else()
        message(STATUS "FastAlloc: clang_rt.asan_dynamic-x86_64.dll not "
                       "found at ${FASTALLOC_ASAN_DLL_CANDIDATE} - runtime "
                       "staging skipped (the CI job stages it / PATH)")
    endif()
endif()

# Copies the ASan runtime DLL into the target's output directory when
# building with MSVC + sanitizers; a no-op everywhere else (including the
# static-runtime / cross-compile cases, where the import does not exist).
macro(fastalloc_stage_asan_runtime target)
    if(FASTALLOC_ASAN_DLL)
        add_custom_command(TARGET ${target} POST_BUILD
            COMMAND ${CMAKE_COMMAND} -E copy_if_different
                    "${FASTALLOC_ASAN_DLL}" $<TARGET_FILE_DIR:${target}>
            COMMENT "Staging clang_rt.asan_dynamic-x86_64.dll for ${target}")
    endif()
endmacro()

# Compiler-specific optimizations
# Export the compile database for clang-tidy / clangd / CodeQL (must be set
# before the targets below are created for the Makefile generator to emit
# compile_commands.json).
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)
if(MSVC)
    # fopen/fscanf/getenv trigger C4996 deprecation on MSVC; under /W4 /WX
    # they become hard errors, so silence the CRT deprecation noise globally.
    add_definitions(-D_CRT_SECURE_NO_WARNINGS)
    set(WARNING_FLAGS /W4 /WX)
    if(NOT FASTALLOC_SANITIZE)
        add_compile_options("$<$<CONFIG:Release>:/Ot>" "$<$<CONFIG:Release>:/Ox>")
        # /GL whole-program optimization goes to the library and the
        # benchmark binaries ONLY — the same LTO policy the GCC/Clang side
        # implements with INTERPROCEDURAL_OPTIMIZATION further below (the
        # test binaries are deliberately excluded there). Test code must
        # not be whole-program-optimized: MSVC /GL+/LTCG WPO across the
        # allocator and the test TU changes observable behaviour (the
        # instrumented/observability-heavy tests are exactly the code that
        # must stay free of it). /LTCG stays on the LINK of every binary
        # because every Release binary links the /GL-compiled library
        # archive, which cannot be consumed without it.
        set(FASTALLOC_MSVC_GL "$<$<CONFIG:Release>:/GL>")
        add_link_options("$<$<CONFIG:Release>:/LTCG>")
    endif()
else()
    # Aggressive optimizations for GCC/Clang
    set(WARNING_FLAGS -Wall -Wextra -Werror)
    if(NOT FASTALLOC_SANITIZE)
        add_compile_options("$<$<CONFIG:Release>:-O3>" "$<$<CONFIG:Release>:-march=${FASTALLOC_MARCH}>")
        # -fno-plt is an ELF-target optimization; PE/COFF (MinGW) targets
        # should not use it.
        if(NOT WIN32)
            add_compile_options("$<$<CONFIG:Release>:-fno-plt>")
        endif()
        # Clang >= 19 diagnoses -march=native feature combinations that implicitly
        # promote (e.g. +avx10.1-256 promoted to avx10.1-512) via -Winvalid-feature-combination.
        # Demote this diagnostic from an error to a warning when -Werror is enabled.
        if(CMAKE_CXX_COMPILER_ID MATCHES "Clang" AND
           CMAKE_CXX_COMPILER_VERSION VERSION_GREATER_EQUAL 19)
            add_compile_options(-Wno-error=invalid-feature-combination)
        endif()
    endif()
endif()

if(FASTALLOC_OVERRIDE_NEW)
    add_definitions(-DFAST_ALLOC_OVERRIDE_NEW)
endif()

# ---------------------------------------------------------------------------
# Core Library
# ---------------------------------------------------------------------------
add_library(fast_alloc STATIC
    src/fast_alloc.cpp
    src/slab.cpp
    src/tls_cache.cpp
    src/global_heap.cpp
    src/os_memory.cpp
    src/debug_aid.cpp
)
target_compile_options(fast_alloc PRIVATE ${WARNING_FLAGS} ${FASTALLOC_MSVC_GL})
target_link_libraries(fast_alloc PUBLIC Threads::Threads)

target_include_directories(fast_alloc PUBLIC include src)

# ---------------------------------------------------------------------------
# Dependencies (GTest and GBenchmark)
# ---------------------------------------------------------------------------
include(FetchContent)

if(FASTALLOC_BUILD_TESTS)
    FetchContent_Declare(
        googletest
        GIT_REPOSITORY https://github.com/google/googletest.git
        GIT_TAG v1.14.0
    )
    set(gtest_force_shared_crt ON CACHE BOOL "" FORCE)
    FetchContent_MakeAvailable(googletest)

    add_executable(fast_alloc_tests
        tests/test_main.cpp
        tests/test_api.cpp
        tests/test_size_classes.cpp
        tests/test_large.cpp
        tests/test_debug_aids.cpp
        tests/test_concurrency.cpp
        tests/test_oom.cpp
        tests/test_aligned.cpp
        tests/test_aligned_hardening.cpp
        tests/test_stress.cpp
        tests/test_env_tunables.cpp
        tests/test_stats_balance.cpp
        tests/test_override_new.cpp
        tests/test_unit_internals.cpp
        tests/test_slab_unit.cpp
        tests/test_audit_diagnostics.cpp
        tests/test_correctness_gaps.cpp
        tests/test_perf_semantics.cpp
    )
    target_compile_options(fast_alloc_tests PRIVATE ${WARNING_FLAGS})
    target_link_libraries(fast_alloc_tests PRIVATE fast_alloc GTest::gtest_main)
    fastalloc_stage_asan_runtime(fast_alloc_tests)

    include(CTest)
    add_test(NAME fast_alloc_validate_tests COMMAND fast_alloc_tests)

    # Audit test suite (functional, property, differential, concurrency and
    # slab/OOM/fragmentation cases). Requires GTest, so it lives inside the
    # FASTALLOC_BUILD_TESTS block.
    add_subdirectory(tests/audit)

    # What the library asks the operating system for (tests/test_file_access.cpp):
    # the library's sources are linked with --wrap on the file entry calls, so
    # the tests can count the files the library opens and answer any request
    # for /proc/cpuinfo with a text of their own (what a host reports about
    # its paging capability must not change where a wild pointer is judged).
    # That needs a GNU-style linker, so the target exists on Linux only; it
    # links the sources directly, and the options of the moment (debug
    # instrumentation, the Windows VA emulation, sanitizers, the new/delete
    # override) apply to it unchanged.
    set(FASTALLOC_LINK_WRAPPED_TEST_TARGETS "")
    if(CMAKE_SYSTEM_NAME STREQUAL "Linux" AND NOT MSVC)
        add_executable(fast_alloc_file_access_tests
            tests/test_file_access.cpp
            src/fast_alloc.cpp
            src/slab.cpp
            src/tls_cache.cpp
            src/global_heap.cpp
            src/os_memory.cpp
            src/debug_aid.cpp
        )
        target_compile_options(fast_alloc_file_access_tests PRIVATE ${WARNING_FLAGS})
        target_include_directories(fast_alloc_file_access_tests PRIVATE include src)
        target_link_libraries(fast_alloc_file_access_tests
            PRIVATE GTest::gtest Threads::Threads)
        target_link_options(fast_alloc_file_access_tests PRIVATE
            "LINKER:--wrap=fopen,--wrap=open,--wrap=openat")
        fastalloc_stage_asan_runtime(fast_alloc_file_access_tests)
        add_test(NAME fast_alloc_file_access_tests COMMAND fast_alloc_file_access_tests)
        list(APPEND FASTALLOC_LINK_WRAPPED_TEST_TARGETS fast_alloc_file_access_tests)
    endif()

    # ---------------------------------------------------------------------------
    # Probe programs (scripts/): standalone executables, one narrow question
    # each, that end with exit code 0 when the answer is as contracted and
    # 2 when it is not. Each is registered as its own ctest entry, so every
    # CI job that runs ctest executes them; a few run more than once, with
    # command-line arguments that change the conditions under test.
    # They cover what a unit test inside one process cannot: sizes at the
    # edge of what an allocation can represent, statistics that balance
    # under threads, and page-cache limits read from the environment in a
    # fresh process.
    # POSIX only (the environment probes set the variable with setenv and
    # read it back in a fresh process). On Windows none of them is built or
    # registered, and the two environment tests of the gtest suite report a
    # justified skip there; the page cache itself is exercised on every
    # platform by LargeAllocTest.PageCachePurgeReleasesMemory.
    # ---------------------------------------------------------------------------
    set(FASTALLOC_PROBE_SOURCES
        scripts/probe_realloc_overflow.cpp
        scripts/probe_boundary.cpp
        scripts/probe_sibling_sizes.cpp
        scripts/probe_calloc.cpp
        scripts/probe_aligned.cpp
        scripts/probe_env_overflow.cpp
        scripts/probe_stats.cpp
        scripts/probe_stats4.cpp
        scripts/probe_remaining.cpp
        scripts/probe_split_cap.cpp
    )
    set(FASTALLOC_PROBE_TARGETS "")
    if(NOT WIN32)
        foreach(probe_src IN LISTS FASTALLOC_PROBE_SOURCES)
            get_filename_component(probe_name "${probe_src}" NAME_WE)
            set(probe_target "fast_alloc_probe_${probe_name}")
            add_executable("${probe_target}" "${probe_src}")
            target_compile_options("${probe_target}" PRIVATE ${WARNING_FLAGS})
            target_link_libraries("${probe_target}" PRIVATE fast_alloc Threads::Threads)
            if(probe_name STREQUAL "probe_env_overflow")
                # FASTALLOC_PAGE_CACHE_MB is read once per process, so each
                # value needs its own: the control run without the variable,
                # then four values the parser must reject: 2^44 and 2^48,
                # whose byte products wrap to zero; 2^44 + 1, whose byte
                # product wraps to a small number; and one above the accepted
                # range.
                add_test(NAME "${probe_target}" COMMAND "${probe_target}")
                add_test(NAME "${probe_target}_wrap2p44"
                         COMMAND "${probe_target}" "17592186044416")
                add_test(NAME "${probe_target}_wrap2p44p1"
                         COMMAND "${probe_target}" "17592186044417")
                add_test(NAME "${probe_target}_wrap2p48"
                         COMMAND "${probe_target}" "281474976710656")
                add_test(NAME "${probe_target}_above2p40"
                         COMMAND "${probe_target}" "1099511627777")
            elseif(probe_name STREQUAL "probe_split_cap")
                # The limit is read once per process. 4 MB is small enough
                # for the probe's splits to reach it; 256 MB is never
                # reached and shows that a large accepted value leaves the
                # cache and the purge working.
                add_test(NAME "${probe_target}" COMMAND "${probe_target}")
                add_test(NAME "${probe_target}_mb4"
                         COMMAND "${probe_target}" "4")
                add_test(NAME "${probe_target}_mb256"
                         COMMAND "${probe_target}" "256")
            else()
                add_test(NAME "${probe_target}" COMMAND "${probe_target}")
            endif()
            list(APPEND FASTALLOC_PROBE_TARGETS "${probe_target}")
        endforeach()
    endif()

    # Umbrella for every binary ctest may invoke (the gtest suites, the probes
    # and, on Linux, the file-access tests). CI jobs that build explicit
    # targets instead of `all` MUST build this: ctest runs every registered
    # test, and a registered test whose binary was not built shows up as
    # "Not Run" and fails the job.
    add_custom_target(fast_alloc_test_binaries
        DEPENDS fast_alloc_tests fast_alloc_audit_tests ${FASTALLOC_PROBE_TARGETS}
                ${FASTALLOC_LINK_WRAPPED_TEST_TARGETS}
        COMMENT "Building every ctest-invoked binary"
    )

    # Convenience targets for the common verification matrix
    add_custom_target(check
        COMMAND ${CMAKE_CTEST_COMMAND} --output-on-failure
        DEPENDS fast_alloc_test_binaries
        COMMENT "Running FastAlloc test suite"
    )
endif()

if(FASTALLOC_BUILD_BENCHMARKS)
    FetchContent_Declare(
        googlebenchmark
        GIT_REPOSITORY https://github.com/google/benchmark.git
        GIT_TAG v1.9.4
    )
    set(BENCHMARK_ENABLE_TESTING OFF CACHE BOOL "" FORCE)
    set(BENCHMARK_ENABLE_WERROR OFF CACHE BOOL "" FORCE)
    FetchContent_MakeAvailable(googlebenchmark)

    if(TARGET benchmark AND NOT MSVC)
        target_compile_options(benchmark PRIVATE -Wno-switch)
    endif()

    add_executable(fast_alloc_bench benchmarks/bench_main.cpp)
    target_compile_options(fast_alloc_bench PRIVATE ${WARNING_FLAGS} ${FASTALLOC_MSVC_GL})
    target_link_libraries(fast_alloc_bench PRIVATE fast_alloc benchmark::benchmark)
    fastalloc_stage_asan_runtime(fast_alloc_bench)

    add_executable(fast_alloc_bench_extended benchmarks/bench_extended.cpp)
    target_compile_options(fast_alloc_bench_extended PRIVATE ${WARNING_FLAGS} ${FASTALLOC_MSVC_GL})
    target_link_libraries(fast_alloc_bench_extended PRIVATE fast_alloc benchmark::benchmark)
    fastalloc_stage_asan_runtime(fast_alloc_bench_extended)

    add_executable(fast_alloc_bench_memory benchmarks/bench_memory.cpp)
    target_compile_options(fast_alloc_bench_memory PRIVATE ${WARNING_FLAGS} ${FASTALLOC_MSVC_GL})
    target_link_libraries(fast_alloc_bench_memory PRIVATE fast_alloc)
    fastalloc_stage_asan_runtime(fast_alloc_bench_memory)
    if(WIN32)
        # GetProcessMemoryInfo (psapi.h) resolves to Psapi.lib on some
        # MinGW/MSVC SDK configurations; harmless when already in kernel32.
        target_link_libraries(fast_alloc_bench_memory PRIVATE psapi)
    endif()

    # Rigorous cross-allocator benchmark suite (Larsson/mimalloc-bench style
    # workloads, per-allocator process isolation, JSONL output). No google
    # benchmark dependency on this one: deterministic op counts + explicit
    # rep/warmup control are the methodology here.
    add_executable(bench_suite benchmarks/benchsuite/bench_suite.cpp)
    target_compile_options(bench_suite PRIVATE ${WARNING_FLAGS} ${FASTALLOC_MSVC_GL})
    fastalloc_stage_asan_runtime(bench_suite)
    if(NOT WIN32)
        target_link_libraries(bench_suite PRIVATE fast_alloc ${CMAKE_DL_LIBS})
    else()
        # GetProcessMemoryInfo (psapi.h) resolves to Psapi.lib on some
        # MinGW/MSVC SDK configurations; harmless when already in kernel32.
        target_link_libraries(bench_suite PRIVATE fast_alloc psapi)
    endif()
    target_link_libraries(bench_suite PRIVATE Threads::Threads)

    # Latency/percentile + throughput-scaling + realistic-workload benchmark
    # (20 reps with CoV and 95% CI per case). Build a second comparison
    # variant with -DUSE_GLIBC manually (see benchmarks/bench_audit.cpp
    # header) for local std-allocator contrast; CI runs the FastAlloc
    # variant (cross-allocator contrast comes from bench_suite preloads).
    add_executable(fast_alloc_bench_audit benchmarks/bench_audit.cpp)
    target_compile_options(fast_alloc_bench_audit PRIVATE ${WARNING_FLAGS} ${FASTALLOC_MSVC_GL})
    target_link_libraries(fast_alloc_bench_audit PRIVATE fast_alloc)
    fastalloc_stage_asan_runtime(fast_alloc_bench_audit)

    # Standalone cycle-accurate latency harness (RDTSCP percentiles, no
    # Google Benchmark dependency). Powers the microarchitecture leg of the
    # performance CI job: p50/p90/p99/p99.9/max per-op CPU cycles, ns/op and
    # M ops/sec across every public entry point and container path.
    add_executable(fast_alloc_rdtsc_bench benchmarks/rdtsc_bench.cpp)
    target_compile_options(fast_alloc_rdtsc_bench PRIVATE ${WARNING_FLAGS} ${FASTALLOC_MSVC_GL})
    target_link_libraries(fast_alloc_rdtsc_bench PRIVATE fast_alloc)
    fastalloc_stage_asan_runtime(fast_alloc_rdtsc_bench)

    # The benchmark evidence chain (bench_suite JSONL writer -> Python
    # reader -> report) is guarded by parser fixture tests: a failed,
    # missing or malformed checksum verdict must never count as a pass.
    # Registered when a Python interpreter is available; otherwise the
    # fixture tests are still runnable by hand.
    include(CTest)
    find_package(Python3 COMPONENTS Interpreter QUIET)
    if(Python3_FOUND)
        add_test(NAME bench_compare_parser_tests
                 COMMAND ${Python3_EXECUTABLE}
                         ${CMAKE_CURRENT_SOURCE_DIR}/benchmarks/benchsuite/test_bench_compare.py)
        set_tests_properties(bench_compare_parser_tests PROPERTIES
            TIMEOUT 300
            ENVIRONMENT "BENCH_SUITE_BIN=$<TARGET_FILE:bench_suite>")
    endif()

    target_link_libraries(fast_alloc_bench PRIVATE Threads::Threads)
    target_link_libraries(fast_alloc_bench_extended PRIVATE Threads::Threads)
    target_link_libraries(fast_alloc_bench_memory PRIVATE Threads::Threads)
    target_link_libraries(fast_alloc_bench_audit PRIVATE Threads::Threads)
endif()

# ---------------------------------------------------------------------------
# Fuzz harnesses (standalone entropy-driven; no libFuzzer dependency)
# ---------------------------------------------------------------------------
if(FASTALLOC_BUILD_FUZZ AND NOT MSVC)
    add_executable(fast_alloc_fuzz_standalone
        fuzz/fuzz_standalone.cpp
        src/fast_alloc.cpp
        src/slab.cpp
        src/tls_cache.cpp
        src/global_heap.cpp
        src/os_memory.cpp
        src/debug_aid.cpp
    )
    target_compile_options(fast_alloc_fuzz_standalone PRIVATE ${WARNING_FLAGS})
    target_include_directories(fast_alloc_fuzz_standalone PRIVATE include src)
    target_link_libraries(fast_alloc_fuzz_standalone PRIVATE Threads::Threads)

    include(CTest)
    # Smoke test: 20-second deterministic campaign; must print FUZZ-CLEAN.
    add_test(NAME fast_alloc_fuzz_smoke
        COMMAND fast_alloc_fuzz_standalone 20 42)
    set_tests_properties(fast_alloc_fuzz_smoke PROPERTIES
        PASS_REGULAR_EXPRESSION "FUZZ-CLEAN"
        TIMEOUT 60)

    # Keep this under the existing fast_alloc_fuzz_smoke CI filter.
    find_package(Python3 COMPONENTS Interpreter QUIET)
    if(Python3_FOUND)
        add_test(NAME fast_alloc_fuzz_smoke_arguments
            COMMAND ${Python3_EXECUTABLE}
                    ${CMAKE_CURRENT_SOURCE_DIR}/tests/test_standalone_args.py
                    $<TARGET_FILE:fast_alloc_fuzz_standalone>)
        set_tests_properties(fast_alloc_fuzz_smoke_arguments PROPERTIES TIMEOUT 30)
    endif()

    # Randomized differential campaign vs the C library allocator: the
    # same deterministic op stream drives FastAlloc and std::malloc in
    # lockstep; content, liveness, zero-semantics, realloc-prefix and
    # alignment parity are verified every op. Short CI smoke leg; the CI's
    # differential-fuzz job runs the long campaigns and seed sweeps.
    add_executable(fast_alloc_fuzz_differential
        fuzz/fuzz_differential.cpp
        src/fast_alloc.cpp
        src/slab.cpp
        src/tls_cache.cpp
        src/global_heap.cpp
        src/os_memory.cpp
        src/debug_aid.cpp
    )
    target_compile_options(fast_alloc_fuzz_differential PRIVATE ${WARNING_FLAGS})
    target_include_directories(fast_alloc_fuzz_differential PRIVATE include src)
    target_link_libraries(fast_alloc_fuzz_differential PRIVATE Threads::Threads)
    add_test(NAME fast_alloc_fuzz_differential_smoke
        COMMAND fast_alloc_fuzz_differential 12 42)
    set_tests_properties(fast_alloc_fuzz_differential_smoke PROPERTIES
        PASS_REGULAR_EXPRESSION "DIFF-CLEAN"
        TIMEOUT 60)
endif()

include(CheckIPOSupported)
check_ipo_supported(RESULT lto_supported)
# LTO is incompatible with sanitizers in many toolchains. The library and
# the benchmark binaries get it; the test binaries do not, so that the
# instrumented paths stay easy to debug. The benchmark binaries are listed
# one by one and the list has to be complete: under Clang the library is
# stored as bitcode, and a non-LTO link of that archive fails with
# "file format not recognized". Every binary that links fast_alloc —
# fast_alloc_rdtsc_bench included — must be on this list.
if(lto_supported AND NOT FASTALLOC_SANITIZE)
    set_property(TARGET fast_alloc PROPERTY INTERPROCEDURAL_OPTIMIZATION TRUE)
    if(FASTALLOC_BUILD_BENCHMARKS)
        set_property(TARGET fast_alloc_bench PROPERTY INTERPROCEDURAL_OPTIMIZATION TRUE)
        set_property(TARGET fast_alloc_bench_extended PROPERTY INTERPROCEDURAL_OPTIMIZATION TRUE)
        set_property(TARGET fast_alloc_bench_memory PROPERTY INTERPROCEDURAL_OPTIMIZATION TRUE)
        set_property(TARGET bench_suite PROPERTY INTERPROCEDURAL_OPTIMIZATION TRUE)
        set_property(TARGET fast_alloc_bench_audit PROPERTY INTERPROCEDURAL_OPTIMIZATION TRUE)
        set_property(TARGET fast_alloc_rdtsc_bench PROPERTY INTERPROCEDURAL_OPTIMIZATION TRUE)
    endif()
endif()
