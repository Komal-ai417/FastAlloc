#!/usr/bin/env python3
"""Mutation-testing campaign for the FastAlloc review (section 10, R08).

Every mutant is a single textual change (find -> replace, the find text must
be unique in its file) at a reviewed decision point of the allocator or one
of its experiments. For every mutant the runner:

  1. copies the pristine file's text,
  2. applies the mutation,
  3. rebuilds the configured test target incrementally in build-mutation/,
  4. runs the mutant's KILLING TEST (a build target + a ctest regex),
  5. restores the file byte for byte (try/finally).

A mutant is KILLED when its killing test FAILS (the suite detected the
injected defect; a mutant the compiler rejects counts as killed by the
build). It SURVIVES when the tests still pass - a coverage gap, reported
as such. The campaign's verdict is the kill score.

    python3 scripts/mutation/run_mutation.py                    # every mutant
    python3 scripts/mutation/run_mutation.py --only M01,M03     # a subset
    python3 scripts/mutation/run_mutation.py --list             # the catalogue
    python3 scripts/mutation/run_mutation.py --report docs/mutation_report.md

The build directory is configured ONCE with every experiment enabled so the
experiment tests exist; every mutant then rebuilds only what its change
touches. Files are restored byte-for-byte even when a build or test crashes.
"""
import argparse
import subprocess
import sys
import time
from pathlib import Path

REPO = Path(__file__).resolve().parents[2]
BUILD = REPO / "build-mutation"

# ---------------------------------------------------------------------------
# The mutant catalogue: 'find' must be unique in 'file'; 'killing_test' is a
# (build target, ctest -R regex) pair run against the mutated build.
# ---------------------------------------------------------------------------
MUTANTS = [
    {
        "id": "M01",
        "name": "off-by-one size-class rounding",
        "file": "src/fast_alloc_config.h",
        "find": """inline std::size_t SizeToClassIndex(std::size_t size) {
    if (size == 0)
        return 0;
    return (size - 1) >> 4;
}""",
        "replace": """inline std::size_t SizeToClassIndex(std::size_t size) {
    if (size == 0)
        return 0;
    return (size - 1) >> 5;
}""",
        "why": "blocks land one class too small: every class-boundary and alignment test must notice",
        "killing_test": ("fast_alloc_tests", "SizeClassTest.*:AlignedTest.*:ApiTest.*"),
    },
    {
        "id": "M02",
        "name": "R01 skipped batch contribution",
        "file": "src/global_heap.cpp",
        "find": "        parked.fetch_add(static_cast<std::uint64_t>(n * block_size), std::memory_order_relaxed);",
        "replace": "        parked.fetch_add(static_cast<std::uint64_t>((n > 1 ? n - 1 : n) * block_size), std::memory_order_relaxed);",
        "why": "the pending byte accounting loses one block per batch: the byte-exact tests must notice",
        "killing_test": ("fast_alloc_experiment_tests", "R01Test.*"),
    },
    {
        "id": "M03",
        "name": "R01 byte budget drift",
        "file": "src/global_heap.cpp",
        "find": """        if (FAST_UNLIKELY(seen >
                          experiments::R01PendingByteBudget().load(std::memory_order_relaxed))) {""",
        "replace": """        if (FAST_UNLIKELY(seen >
                          experiments::R01PendingByteBudget().load(std::memory_order_relaxed) +
                              (64ull << 20))) {""",
        "why": "the pressure drain never fires: a queue may sit past its byte budget",
        "killing_test": ("fast_alloc_experiment_tests", "R01Test.*"),
    },
    {
        "id": "M04",
        "name": "R02 transfer slot count drift",
        "file": "src/global_heap.cpp",
        "find": """        bin.slots[bin.count] = cursor;
        ++bin.count;
        cursor = next;""",
        "replace": """        bin.slots[bin.count] = cursor;
        bin.count += 2;
        cursor = next;""",
        "why": "the transfer cache skips slots and reaches its bound half as fast",
        "killing_test": ("fast_alloc_experiment_tests", "R02Test.*"),
    },
    {
        "id": "M05",
        "name": "R12 quarantine bytes doubled",
        "file": "src/tls_cache.cpp",
        "find": "    quarantine_bytes_ += bytes;",
        "replace": "    quarantine_bytes_ += 2 * bytes;",
        "why": "the quarantine fills twice as fast: the eviction point of the byte-limit test moves",
        "killing_test": ("fast_alloc_experiment_tests", "QuarantineTest.*"),
    },
    {
        "id": "M06",
        "name": "R05 decay fraction halved",
        "file": "src/global_heap.cpp",
        "find": """                const std::uint64_t scaled =
                    (static_cast<std::uint64_t>(count) * elapsed) / interval;""",
        "replace": """                const std::uint64_t scaled =
                    (static_cast<std::uint64_t>(count) * elapsed) / (interval * 2);""",
        "why": "the half-interval sweep releases half as much: the exact byte assertions fail",
        "killing_test": ("fast_alloc_experiment_tests", "R05Test.*"),
    },
    {
        "id": "M07",
        "name": "R10 run detection disabled",
        "file": "src/global_heap.cpp",
        "find": """bool ContinuesPoolRun(void* run_base, std::size_t run_bytes, void* next) {
    return reinterpret_cast<std::uintptr_t>(run_base) + run_bytes ==
               reinterpret_cast<std::uintptr_t>(next) &&
           OSMemory::SamePoolChunk(run_base, next);
}""",
        "replace": """bool ContinuesPoolRun(void* run_base, std::size_t run_bytes, void* next) {
    return false && reinterpret_cast<std::uintptr_t>(run_base) + run_bytes ==
               reinterpret_cast<std::uintptr_t>(next) &&
           OSMemory::SamePoolChunk(run_base, next);
}""",
        "why": "no spans ever merge: the one-call-per-run assertions of R10 fail",
        "killing_test": ("fast_alloc_experiment_tests", "R10Test.*"),
    },
    {
        "id": "M08",
        "name": "R01 publish batch limit off by one",
        "file": "src/global_heap.cpp",
        "find": "        while (n < batch_limit && batch_tail->next) {",
        "replace": "        while (n + 1 < batch_limit && batch_tail->next) {",
        "why": "every published batch carries one block less: the push-count arithmetic of the R01 test fails",
        "killing_test": ("fast_alloc_experiment_tests", "R01Test.*"),
    },
    {
        "id": "M09",
        "name": "R01B group link corruption",
        "file": "src/global_heap.cpp",
        "find": """        // Append to the run, keeping list order.
        curr->next = nullptr;
        run->tail->next = curr;
        run->tail = curr;""",
        "replace": """        // Append to the run, keeping list order.
        curr->next = nullptr;
        run->head->next = curr;
        run->tail = curr;""",
        "why": "every group's second block is linked at its head: run chains corrupt",
        "killing_test": ("fast_alloc_experiment_tests", "R01BTest.*"),
    },
    {
        "id": "M10",
        "name": "R03 shard selection skewed",
        "file": "src/global_heap.cpp",
        "find": "    return (reinterpret_cast<std::uintptr_t>(span) / page_size) % shards;",
        "replace": "    return (reinterpret_cast<std::uintptr_t>(span) / page_size / shards) % shards;",
        "why": "the shard hash collapses: back-to-back spans land on one shard",
        "killing_test": ("fast_alloc_experiment_tests", "R03Test.*"),
    },
    {
        "id": "M11",
        "name": "page-bin pop count drift",
        "file": "src/global_heap.cpp",
        "find": """            node = bin.head;
            bin.head = node->next;
            bin.count--;""",
        "replace": """            node = bin.head;
            bin.head = node->next;
            bin.count -= 2;""",
        "why": "a popped bin undercounts by one: the per-shard and total span assertions fail",
        "killing_test": ("fast_alloc_experiment_tests", "R03Test.*"),
    },
    {
        "id": "M12",
        "name": "R04 retired-cache pool cap drift",
        "file": "src/tls_cache.cpp",
        "find": "constexpr std::size_t kCachePoolCap = 32;",
        "replace": "constexpr std::size_t kCachePoolCap = 64;",
        "why": "the retired-cache pool parks twice as many caches: the 31/32/33 boundary test fails",
        "killing_test": ("fast_alloc_tests", "ConcurrencyTest.PoolLimit*"),
    },
]


def sh(cmd, **kw):
    return subprocess.run(cmd, cwd=REPO, capture_output=True, text=True, **kw)


def configure(build_type="Release"):
    BUILD.mkdir(exist_ok=True)
    cfg = [
        "cmake", "-S", str(REPO), "-B", str(BUILD), f"-DCMAKE_BUILD_TYPE={build_type}",
        "-DFASTALLOC_BUILD_TESTS=ON", "-DFASTALLOC_BUILD_BENCHMARKS=OFF",
        "-DFASTALLOC_BUILD_FUZZ=OFF", "-DFASTALLOC_BUILD_MODELS=OFF",
        "-DFASTALLOC_EXPERIMENT_R01=ON", "-DFASTALLOC_EXPERIMENT_R02=ON",
        "-DFASTALLOC_EXPERIMENT_R05=ON", "-DFASTALLOC_EXPERIMENT_R10=ON",
        "-DFASTALLOC_QUARANTINE=ON", "-DFASTALLOC_EXPERIMENT_R01B=ON",
        "-DFASTALLOC_EXPERIMENT_R03=ON", "-DFASTALLOC_EXPERIMENT_R02B=ON",
    ]
    r = sh(cfg)
    if r.returncode != 0:
        sys.exit(f"configure failed:\n{r.stdout}\n{r.stderr}")


def run_one(m):
    path = REPO / m["file"]
    original = path.read_text()
    try:
        src = original
        hits = src.count(m["find"])
        if hits != 1:
            return m["id"], "MISCONFIGURED", f"find text not unique ({hits} hits)"
        path.write_text(src.replace(m["find"], m["replace"]))
        target, gtest_filter = m["killing_test"]
        build = ["cmake", "--build", str(BUILD), "--target", target, "-j"]
        r = sh(build)
        if r.returncode != 0:
            # a mutant the compiler rejects is killed by the build
            return m["id"], "KILLED", "killed by the build (the compiler rejected it)"
        # Run the test BINARY with the gtest filter (a ctest -R regex would
        # match ctest entry names, not gtest cases - every mutant would
        # "survive" an empty selection).
        binary = BUILD / target
        t = sh([str(binary), f"--gtest_filter={gtest_filter}"], timeout=900)
        if t.returncode != 0:
            # A crash (signal) or a failed assertion: the mutant is killed.
            how = "crash" if t.returncode < 0 else "failed"
            return m["id"], "KILLED", f"{target} --gtest_filter={gtest_filter} ({how}, exit {t.returncode})"
        import re as _re
        ran = _re.search(r"Running (\d+) test", t.stdout)
        if not ran or ran.group(1) == "0":
            return m["id"], "MISCONFIGURED", f"no test matched {gtest_filter}"
        return m["id"], "SURVIVED", f"{target} --gtest_filter={gtest_filter} (passed)"
    finally:
        path.write_text(original)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--only", default=None, help="comma-separated mutant ids")
    ap.add_argument("--list", action="store_true", help="print the catalogue")
    ap.add_argument("--report", default=None, help="markdown report path")
    ap.add_argument("--reconfigure", action="store_true", help="reconfigure the build dir")
    args = ap.parse_args()

    if args.list:
        for m in MUTANTS:
            print(f"{m['id']}: {m['name']} [{m['file']}] -> {m['killing_test']}")
        return 0

    selected = MUTANTS
    if args.only:
        want = {x.strip() for x in args.only.split(",")}
        selected = [m for m in MUTANTS if m["id"] in want]
        if not selected:
            sys.exit(f"no mutant matches {args.only}")

    if args.reconfigure or not (BUILD / "CMakeCache.txt").exists():
        print("[mutation] configuring the all-experiments build once...")
        configure()

    results = []
    t0 = time.time()
    for m in selected:
        t1 = time.time()
        mid, verdict, detail = run_one(m)
        dt = time.time() - t1
        results.append((mid, m["name"], verdict, detail, dt))
        mark = "x" if verdict == "KILLED" else ("!" if verdict == "SURVIVED" else "?")
        print(f"[mutation] {mark} {mid} {m['name']}: {verdict} ({dt:.1f}s)")

    killed = sum(1 for r in results if r[2] == "KILLED")
    survived = sum(1 for r in results if r[2] == "SURVIVED")
    bad = sum(1 for r in results if r[2] not in ("KILLED", "SURVIVED"))
    score = 100.0 * killed / max(1, killed + survived)
    print(f"[mutation] {killed} killed, {survived} survived, {bad} misconfigured "
          f"({time.time() - t0:.0f}s total)")
    print(f"[mutation] kill score: {score:.1f}%")

    if args.report:
        lines = [
            "# Mutation-testing campaign (section 10)",
            "",
            "Every mutant is one textual change at a reviewed decision point of the",
            "allocator or its experiments; the mutant's killing test runs against the",
            "mutated build. KILLED = the suite detected the defect (a mutant the",
            "compiler rejects counts as killed by the build). SURVIVED = a coverage",
            "gap, worth a test before it is worth an argument.",
            "",
            "| mutant | injected defect | verdict | killed by |",
            "| --- | --- | --- | --- |",
        ]
        for mid, name, verdict, detail, _dt in results:
            v = verdict if verdict != "SURVIVED" else "**SURVIVED**"
            lines.append(f"| {mid} | {name} | {v} | {detail} |")
        lines += [
            "",
            f"**Kill score: {score:.1f}%** ({killed} killed, {survived} survived,"
            f" {bad} misconfigured, {len(results)} mutants).",
            "",
            "What each defect is: " + "; ".join(
                f"{m['id']} {m['why']}" for m in selected),
            "",
            "Reproduce:",
            "",
            "```bash",
            "python3 scripts/mutation/run_mutation.py             # the whole campaign",
            "python3 scripts/mutation/run_mutation.py --only M02  # one mutant",
            "```",
            "",
        ]
        Path(args.report).write_text("\n".join(lines))
        print(f"[mutation] report written to {args.report}")

    return 0 if (survived == 0 and bad == 0) else 1


if __name__ == "__main__":
    raise SystemExit(main())
