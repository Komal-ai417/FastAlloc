#!/usr/bin/env python3
"""Architecture-experiment benchmark driver.

Builds the baseline and every enabled experiment configuration of FastAlloc,
runs `bench_experiments` in each (same scenarios, same operation counts,
one process per configuration), and writes a side-by-side Markdown report.

    python3 benchmarks/experiments/run_experiments.py                 # build + run + report
    python3 benchmarks/experiments/run_experiments.py --scale smoke   # tiny, for CI
    python3 benchmarks/experiments/run_experiments.py --no-build      # reuse the binaries
    python3 benchmarks/experiments/run_experiments.py --from-json baseline=a.jsonl r01=b.jsonl

The baseline is the default build (no FASTALLOC_EXPERIMENT_* option); each
experiment build enables exactly one. Every run must exit 0 and print
EXPERIMENTS-OK; a crash, a corrupted payload or malformed JSON fails the run.

Environment:
    FASTALLOC_BENCH_REPS   repetitions per configuration (median reported), default 1
"""
import argparse
import json
import os
import statistics
import subprocess
import sys
from pathlib import Path

REPO = Path(__file__).resolve().parents[2]

CONFIGS = {
    # name: (label, cmake options, build sub-directory)
    "baseline": ("default", [], "full-baseline"),
    "r01": ("R01 batched returns", ["-DFASTALLOC_EXPERIMENT_R01=ON"], "full-r01"),
    "r02": ("R02 transfer cache", ["-DFASTALLOC_EXPERIMENT_R02=ON"], "full-r02"),
    "r05": ("R05 span decay", ["-DFASTALLOC_EXPERIMENT_R05=ON"], "full-r05"),
    "r10": ("R10 coalesced release", ["-DFASTALLOC_EXPERIMENT_R10=ON"], "full-r10"),
    "r12": ("R12 quarantine", ["-DFASTALLOC_QUARANTINE=ON"], "full-r12"),
    "r01b": ("R01B slab-grouped flush", ["-DFASTALLOC_EXPERIMENT_R01B=ON"], "full-r01b"),
    "r03": ("R03 page-bin sharding", ["-DFASTALLOC_EXPERIMENT_R03=ON"], "full-r03"),
    "r02b": ("R02B per-CPU arenas", ["-DFASTALLOC_EXPERIMENT_R02B=ON"], "full-r02b"),
}
ORDER = ["baseline", "r01", "r02", "r05", "r10", "r12", "r01b", "r03", "r02b"]

# Metrics shown as a ratio against the baseline (lower is better).
RATIO_METRICS = {
    ("cross_thread", "handoff"),
    ("thread_churn", "lifecycle"),
    ("hot_class", "overflow_cycle"),
    ("decay_retention", "next_burst"),
    ("purge_syscalls", "release_calls"),
    ("quarantine_cost", "alloc_free"),
    ("flush_locality", "flush_cycle"),
    ("page_bin_contention", "span_cycle"),
    ("cpu_arena_locality", "churn_op"),
}
SCENARIO_TITLE = {
    "config": "Build",
    "cross_thread": "Cross-thread hand-off (R01)",
    "thread_churn": "Thread churn / deferred hand-off (R01, R04)",
    "hot_class": "Hot-class TLS overflow (R02)",
    "decay_retention": "Span-cache decay retention (R05)",
    "purge_syscalls": "Purge release calls (R10)",
    "quarantine_cost": "Quarantine per-free cost (R12)",
    "boundary_sweep": "Size-class / page / span / chunk boundaries (R09)",
    "flush_locality": "TLS overflow flush, slab-grouped (R01B)",
    "page_bin_contention": "Large-span page-bin traffic (R03)",
    "cpu_arena_locality": "Pinned-CPU arena locality (R02B)",
}


def build_config(name: str) -> Path:
    _, options, sub = CONFIGS[name]
    build_dir = Path(os.environ.get("FASTALLOC_BUILD_ROOT", "/tmp")) / sub
    build_dir.mkdir(parents=True, exist_ok=True)
    subprocess.run(["cmake", "-S", str(REPO), "-B", str(build_dir),
                    "-DCMAKE_BUILD_TYPE=Release", "-DFASTALLOC_BUILD_TESTS=OFF",
                    "-DFASTALLOC_BUILD_BENCHMARKS=ON"] + options, check=True)
    subprocess.run(["cmake", "--build", str(build_dir), "--target", "bench_experiments", "-j"],
                   check=True)
    return build_dir / "bench_experiments"


def run_binary(binary: Path, scale: str, json_path: Path, reps: int) -> list:
    per_rep = []
    for rep in range(reps):
        # Every repetition writes its own file; the merged medians replace them
        # in json_path afterwards, so only per-configuration files remain.
        out = json_path.with_name(f"{json_path.stem}.{rep}.jsonl")
        proc = subprocess.run([str(binary), f"--{scale}", "--json", str(out)],
                              capture_output=True, text=True)
        if proc.returncode != 0 or "EXPERIMENTS-OK" not in proc.stdout:
            sys.stderr.write(proc.stdout[-2000:] + proc.stderr[-2000:])
            raise SystemExit(f"{binary} failed (exit {proc.returncode}) or printed no marker")
        rows = load_jsonl(out)
        if not rows:
            raise SystemExit(f"{out}: no JSON rows")
        per_rep.append(rows)
        out.unlink()
    # Median per (scenario, metric) over the repetitions.
    merged = []
    for key in sorted({(r["scenario"], r["metric"]) for r in per_rep[0]}):
        values = [next(r["value"] for r in rep if (r["scenario"], r["metric"]) == key)
                  for rep in per_rep]
        unit = next(r["unit"] for r in per_rep[0] if (r["scenario"], r["metric"]) == key)
        merged.append({"scenario": key[0], "metric": key[1], "unit": unit,
                       "value": statistics.median(values)})
    with open(json_path, "w", encoding="utf-8") as fh:
        for r in merged:
            fh.write(json.dumps(r) + "\n")
    return merged


def load_jsonl(path: Path) -> list:
    with open(path, encoding="utf-8") as fh:
        return [json.loads(line) for line in fh if line.strip()]


def fmt(value: float, unit: str) -> str:
    if abs(value) < 1e6:
        return f"{value:,.3f} {unit}"
    return f"{value:,.0f} {unit}"


def write_report(results: dict, path: Path) -> None:
    configs = [c for c in ORDER if c in results]
    units = {}
    for rows in results.values():
        for r in rows:
            units[(r["scenario"], r["metric"])] = r["unit"]
    keys = sorted(units, key=lambda k: (list(SCENARIO_TITLE).index(k[0])
                                        if k[0] in SCENARIO_TITLE else 99, k[1]))
    lines = ["# Architecture experiments - benchmark comparison", "",
             "One process per configuration, identical scenarios and operation counts "
             "(`bench_experiments`); medians over the repetitions (`FASTALLOC_BENCH_REPS`, "
             "default 1). The baseline is the default build; every other column enables "
             "exactly one experiment. `(x0.87)` is the ratio to the baseline for a "
             "lower-is-better metric.", "",
             "| Scenario | Metric | " + " | ".join(CONFIGS[c][0] for c in configs) + " |",
             "|:---|:---" + "|---:|" * len(configs)]
    for key in keys:
        scenario, metric = key
        base = next((r["value"] for r in results[configs[0]]
                     if (r["scenario"], r["metric"]) == key), None)
        cells = []
        for c in configs:
            value = next((r["value"] for r in results[c]
                          if (r["scenario"], r["metric"]) == key), None)
            if value is None:
                cells.append("-")
                continue
            text = fmt(value, units[key])
            if key in RATIO_METRICS and c != configs[0] and base:
                text += f" (x{value / base:.2f})"
            cells.append(text)
        lines.append(f"| {SCENARIO_TITLE.get(scenario, scenario)} | `{metric}` | " +
                     " | ".join(cells) + " |")
    lines += ["", "Notes: `pending_pushes` counts pending-queue publications (R01: one per "
              "batch); `pending_bytes_high_water` is the largest byte count parked on any one "
              "(arena, class) queue; `transfer_parked` the blocks in the arena transfer "
              "caches (R02); `cached_at_*` the page-cache bytes at fractions of the decay "
              "interval (R05, manual clock); `release_calls` the OS release calls of one "
              "purge and `spans_per_call` how many spans each covered (R10); "
              "`quarantine_slots` the entries waiting in the thread quarantine (R12); the "
              "`boundary_sweep` rows report ns/op, class rounding waste, pool backing, OS "
              "span allocations and RSS delta per size (R09)."]
    path.write_text("\n".join(lines) + "\n", encoding="utf-8")


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__,
                                  formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--scale", choices=["smoke", "quick", "full"], default="quick")
    ap.add_argument("--configs", default=",".join(ORDER),
                    help="subset of: " + ",".join(ORDER))
    ap.add_argument("--no-build", action="store_true", help="reuse binaries under the build root")
    ap.add_argument("--build-root", default="/tmp",
                    help="where the per-configuration build trees live")
    ap.add_argument("--results-dir", default=str(REPO / "benchmarks" / "results"))
    ap.add_argument("--report", default=None, help="Markdown report path")
    ap.add_argument("--from-json", nargs="+", default=None,
                    help="write the report from existing JSONL files (<config>=<path>)")
    args = ap.parse_args()

    results_dir = Path(args.results_dir)
    results_dir.mkdir(parents=True, exist_ok=True)
    report = Path(args.report) if args.report else results_dir / "experiments_report.md"

    if args.from_json:
        results = {}
        for item in args.from_json:
            name, _, path = item.partition("=")
            if not path:
                raise SystemExit("--from-json items are <config>=<path.jsonl>")
            results[name] = load_jsonl(Path(path))
        write_report(results, report)
        print(report)
        return 0

    os.environ["FASTALLOC_BUILD_ROOT"] = args.build_root
    reps = int(os.environ.get("FASTALLOC_BENCH_REPS", "1"))
    results = {}
    for name in args.configs.split(","):
        if name not in CONFIGS:
            raise SystemExit(f"unknown configuration {name}")
        binary = Path(args.build_root) / CONFIGS[name][2] / "bench_experiments"
        if not args.no_build or not binary.exists():
            binary = build_config(name)
        rows = run_binary(binary, args.scale,
                          results_dir / f"experiments_{name}_{args.scale}.jsonl", reps)
        results[name] = rows
        print(f"{name}: {len(rows)} metrics", file=sys.stderr)
    write_report(results, report)
    with open(results_dir / f"experiments_{args.scale}.jsonl", "w", encoding="utf-8") as fh:
        for name in ORDER:
            for r in results.get(name, []):
                fh.write(json.dumps({"config": name, **r}) + "\n")
    print(report)
    return 0


if __name__ == "__main__":
    sys.exit(main())
