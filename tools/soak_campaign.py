#!/usr/bin/env python3
"""The section-6 soak campaign: long-run stability across configurations.

Runs tools/soak_runner (verified traffic, per-round sampling, the RSS
growth gate) for the default build and every experiment configuration,
then writes a Markdown stability report.

    python3 tools/soak_campaign.py                          # 200M ops (full)
    python3 tools/soak_campaign.py --ops 20000000            # CI scale
    python3 tools/soak_campaign.py --configs default,all-on
    python3 tools/soak_campaign.py --report docs/soak_report.md

Configurations: default (no experiment), all-on (every experiment in one
tree), and each experiment alone. The full campaign is 200M ops per
configuration: at the measured ~50-70 ns/op of the mixed workload that is
roughly 10-15 s per configuration on the review host.

The verdict per configuration is soak_runner's own exit code (payload
verification + exact live accounting + the RSS growth budget); the
campaign collects the per-round RSS series into the report.
"""
import argparse
import json
import subprocess
import sys
import time
from pathlib import Path

REPO = Path(__file__).resolve().parents[1]

CONFIGS = {
    "default": [],
    "r01": ["-DFASTALLOC_EXPERIMENT_R01=ON"],
    "r02": ["-DFASTALLOC_EXPERIMENT_R02=ON"],
    "r05": ["-DFASTALLOC_EXPERIMENT_R05=ON"],
    "r10": ["-DFASTALLOC_EXPERIMENT_R10=ON"],
    "r12": ["-DFASTALLOC_QUARANTINE=ON"],
    "r01b": ["-DFASTALLOC_EXPERIMENT_R01B=ON"],
    "r03": ["-DFASTALLOC_EXPERIMENT_R03=ON"],
    "r02b": ["-DFASTALLOC_EXPERIMENT_R02B=ON"],
    "all-on": [
        "-DFASTALLOC_EXPERIMENT_R01=ON", "-DFASTALLOC_EXPERIMENT_R02=ON",
        "-DFASTALLOC_EXPERIMENT_R05=ON", "-DFASTALLOC_EXPERIMENT_R10=ON",
        "-DFASTALLOC_QUARANTINE=ON", "-DFASTALLOC_EXPERIMENT_R01B=ON",
        "-DFASTALLOC_EXPERIMENT_R03=ON", "-DFASTALLOC_EXPERIMENT_R02B=ON",
    ],
}


def sh(cmd, **kw):
    return subprocess.run(cmd, cwd=REPO, capture_output=True, text=True, **kw)


def build_config(name, options, build_root, jobs):
    build = Path(build_root) / f"soak-{name}"
    cmd = ["cmake", "-S", str(REPO), "-B", str(build), "-DCMAKE_BUILD_TYPE=Release",
           "-DFASTALLOC_BUILD_TESTS=OFF", "-DFASTALLOC_BUILD_BENCHMARKS=OFF",
           "-DFASTALLOC_BUILD_FUZZ=OFF", "-DFASTALLOC_BUILD_MODELS=OFF",
           "-DFASTALLOC_BUILD_TOOLS=ON"] + options
    r = sh(cmd)
    if r.returncode != 0:
        return None, r.stderr
    r = sh(["cmake", "--build", str(build), "--target", "fast_alloc_soak_runner", "-j", str(jobs)])
    if r.returncode != 0:
        return None, r.stderr
    return build / "fast_alloc_soak_runner", None


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--ops", type=int, default=200_000_000,
                    help="operations per configuration (default: the 200M campaign)")
    ap.add_argument("--threads", type=int, default=4)
    ap.add_argument("--rounds", type=int, default=10, help="samples per run")
    ap.add_argument("--max-rss-growth-kb", type=int, default=4096)
    ap.add_argument("--configs", default="default,all-on",
                    help="comma-separated subset of: " + ",".join(CONFIGS))
    ap.add_argument("--build-root", default="/tmp")
    ap.add_argument("--results-dir", default=str(REPO / "benchmarks" / "results"))
    ap.add_argument("--report", default=None)
    ap.add_argument("--no-build", action="store_true")
    args = ap.parse_args()

    wanted = [c.strip() for c in args.configs.split(",")]
    for c in wanted:
        if c not in CONFIGS:
            sys.exit(f"unknown configuration {c}")

    results_dir = Path(args.results_dir)
    results_dir.mkdir(parents=True, exist_ok=True)
    round_ops = max(1, args.ops // args.rounds)

    rows = []
    for name in wanted:
        t0 = time.time()
        if args.no_build:
            binary = Path(args.build_root) / f"soak-{name}" / "fast_alloc_soak_runner"
        else:
            binary, err = build_config(name, CONFIGS[name], args.build_root, 4)
            if binary is None:
                sys.exit(f"build of {name} failed:\n{err}")
        json_path = results_dir / f"soak_{name}.jsonl"
        r = sh([str(binary), "--ops", str(args.ops), "--threads", str(args.threads),
                "--round-ops", str(round_ops), "--max-rss-growth-kb",
                str(args.max_rss_growth_kb), "--json", str(json_path)], timeout=1800)
        verdict = "STABLE" if r.returncode == 0 else "FAILED"
        rss_series = []
        if json_path.exists():
            for line in json_path.read_text().splitlines():
                try:
                    rss_series.append(json.loads(line).get("rss", 0))
                except json.JSONDecodeError:
                    pass
        first = rss_series[1] if len(rss_series) > 1 else (rss_series[0] if rss_series else 0)
        last = rss_series[-1] if rss_series else 0
        rows.append({
            "config": name,
            "verdict": verdict,
            "ops": args.ops,
            "rounds": len(rss_series),
            "rss_first_round": first,
            "rss_last_round": last,
            "rss_growth": last - first if last >= first else 0,
            "seconds": time.time() - t0,
        })
        print(f"[soak] {name}: {verdict} ({rows[-1]['seconds']:.0f}s, "
              f"RSS {first/1024/1024:.0f}MB -> {last/1024/1024:.0f}MB)")

    if args.report:
        lines = [
            "# Soak campaign (section 6)",
            "",
            f"{args.ops:,} verified operations per configuration, {args.threads} threads,"
            f" {args.rounds} rounds; the verdict is soak_runner's own gate "
            "(payload integrity, exact live accounting, per-round RSS growth budget).",
            "",
            "| configuration | verdict | rounds | RSS (round 2 -> last) | growth | seconds |",
            "| --- | --- | --- | --- | --- | --- |",
        ]
        for r in rows:
            lines.append(
                f"| {r['config']} | {'**STABLE**' if r['verdict'] == 'STABLE' else r['verdict']} "
                f"| {r['rounds']} | {r['rss_first_round']/1024/1024:.0f} MB -> "
                f"{r['rss_last_round']/1024/1024:.0f} MB | "
                f"{r['rss_growth']/1024/1024:.1f} MB | {r['seconds']:.0f} |")
        lines += [
            "",
            "Reproduce:",
            "",
            "```bash",
            "python3 tools/soak_campaign.py --report docs/soak_report.md   # the 200M campaign",
            "python3 tools/soak_campaign.py --ops 20000000                # the CI scale",
            "```",
            "",
        ]
        Path(args.report).write_text("\n".join(lines))
        print(f"[soak] report written to {args.report}")
    return 0 if all(r["verdict"] == "STABLE" for r in rows) else 1


if __name__ == "__main__":
    raise SystemExit(main())
