#!/usr/bin/env python3
"""
analyze.py — analyzer for the FastAlloc cross-allocator benchmark matrix.

Usage: python3 analyze.py [bench_results.jsonl]

Reads the JSONL emitted by bench_suite (via run_matrix.sh), aggregates each
(allocator, workload, thread-count) cell as the median of its reps, and prints
markdown tables: throughput per thread count, FastAlloc speedups, latency
percentiles, memory overhead/retention, and thread scaling.

Record acceptance (same policy as bench_compare.py):
  The producer writes the checksum verdict at RECORD level
  ({"checksum_ok": true|false, ...}); the per-rep objects carry no such field.
  A record counts toward the tables ONLY when it is fully formed AND its
  record-level checksum_ok is explicitly true. A missing or false verdict, a
  malformed line, a record without required fields, or a record without
  repetitions is a rejection: it is listed in the "Rejected records" section
  and never averaged into a cell. A failed run's bogus rep next to a valid
  rep used to land in the same median (a 1 ns failed sample beside a valid
  100 ns sample reported 50.5 ns, flipping a genuine 0.75x loss into an
  apparent 1.49x win).

Exit status:
  0  every record in the JSONL was accepted
  1  at least one record was rejected (the tables are still printed, minus
     the rejected data, so the log shows exactly which cells are missing)
"""
import json
import statistics as st
import sys
from pathlib import Path

JSONL = Path(sys.argv[1] if len(sys.argv) > 1 else "bench_results.jsonl")
ALLOC_ORDER = ["glibc", "jemalloc", "mimalloc", "FastAlloc"]
FAST = "FastAlloc"
WLS = ["tiny", "small-mixed", "random-1-4096", "ramp", "churn", "cache-thrash",
       "cross-thread", "thread-churn", "large", "realloc-grow", "overhead"]
REQUIRED = ("workload", "threads", "label", "reps")


def load(path=None):
    """Parse the JSONL into cells; returns (cells, rejected).

    cells: {(workload, threads, label): [rep, ...]} from accepted records only.
    rejected: one human-readable line per record that must not count.
    """
    path = Path(path if path is not None else JSONL)
    cells, rejected = {}, []
    for line in path.read_text().splitlines():
        line = line.strip()
        if not line:
            continue
        try:
            rec = json.loads(line)
        except Exception as exc:
            rejected.append(f"malformed JSONL record: {line[:96]} ({exc})")
            continue
        if not isinstance(rec, dict):
            rejected.append(f"JSONL record is not an object: {line[:96]}")
            continue
        missing = [k for k in REQUIRED if k not in rec]
        if missing:
            rejected.append(f"JSONL record missing field(s) {missing}: {line[:96]}")
            continue
        if not isinstance(rec["reps"], list) or not rec["reps"]:
            rejected.append(f"JSONL record has no repetitions: {line[:96]}")
            continue
        if not isinstance(rec["workload"], str) or not isinstance(rec["label"], str) \
                or not isinstance(rec["threads"], int) or isinstance(rec["threads"], bool):
            rejected.append(f"JSONL record has unusable key field(s): {line[:96]}")
            continue
        if rec.get("checksum_ok") is not True:
            rejected.append(f"checksum_ok is not true for {rec['label']} {rec['workload']}"
                            f" T={rec['threads']}: record rejected")
            continue
        key = (rec["workload"], rec["threads"], rec["label"])
        cells.setdefault(key, []).extend(rec["reps"])
    return cells, rejected


def median_or_none(xs):
    """Median of the usable values: non-numeric, None and < 0 never count."""
    xs = [x for x in xs
          if isinstance(x, (int, float)) and not isinstance(x, bool) and x >= 0]
    return st.median(xs) if xs else None


def med(cells, wl, t, a):
    v = cells.get((wl, t, a))
    return median_or_none([r.get("ns_per_op") for r in v]) if v else None


def speed_table(cells, t):
    rows = [f"| workload (ns/op, T={t}) | " + " | ".join(f"{a:>10}" for a in ALLOC_ORDER) + " |",
            "|" + "---|" * (len(ALLOC_ORDER) + 1)]
    for wl in WLS:
        vals = [med(cells, wl, t, a) for a in ALLOC_ORDER]
        cells_ = [f"{v:>10.2f}" if v else f"{'-':>10}" for v in vals]
        rows.append(f"| {wl:<26} | " + " | ".join(cells_) + " |")
    return "\n".join(rows)


def speedup_table(cells, t):
    rows = [f"| workload (T={t}) | vs glibc | vs jemalloc | vs mimalloc | verdict |",
            "|---|---|---|---|---|"]
    for wl in WLS:
        f = med(cells, wl, t, FAST)
        if not f:
            continue
        su = {}
        for a in ("glibc", "jemalloc", "mimalloc"):
            b = med(cells, wl, t, a)
            su[a] = b / f if b else None
        vals = [v for v in su.values() if v]
        verdict = ("WIN" if all(v > 1 for v in vals)
                   else "PARTIAL" if any(v > 1 for v in vals) else "LOSS") if vals else "?"
        def cell(a):
            return f"{su[a]:>6.2f}x" if su[a] else "   -  "
        rows.append(f"| {wl:<26} | {cell('glibc')} | {cell('jemalloc')} | {cell('mimalloc')} | {verdict} |")
    return "\n".join(rows)


def main():
    cells, rejected = load()
    print(f"# FastAlloc benchmark matrix ({JSONL.name})\n")
    for t in (1, 2, 4):
        print(f"\n## Throughput (T={t})\n")
        print(speed_table(cells, t))
        print(f"\n### FastAlloc speedup (T={t}) — >1.00x = FastAlloc faster\n")
        print(speedup_table(cells, t))
    print("\n## Latency percentiles (1 thread)\n")
    print("| workload | allocator | p50 | p99 | p99.9 |")
    print("|---|---|---|---|---|")
    for wl in ("tiny", "small-mixed", "random-1-4096"):
        for a in ALLOC_ORDER:
            v = cells.get((wl, 1, a))
            if not v:
                continue
            # The producer writes p50/p99/p999 as a set (all > 0 for the
            # latency workloads, all -1 otherwise); a row shows up only
            # when every percentile is usable, never as a sentinel or a
            # crash on a half-populated one.
            p50 = median_or_none([r.get("p50") for r in v])
            p99 = median_or_none([r.get("p99") for r in v])
            p999 = median_or_none([r.get("p999") for r in v])
            if p50 is None or p99 is None or p999 is None:
                continue
            print(f"| {wl} | {a} | {p50:.1f} | {p99:.1f} | {p999:.1f} |")
    print("\n## Memory (overhead workload, 1M objects)\n")
    print("| metric | " + " | ".join(ALLOC_ORDER) + " |")
    print("|" + "---|" * (len(ALLOC_ORDER) + 1))
    for field, name in [("overhead_ratio", "RSS/live ratio"),
                        ("retained_after_free_mb", "retained after free (MB)"),
                        ("retained_after_purge_mb", "retained after purge (MB)"),
                        ("alloc_phase_ms", "alloc phase (ms)"),
                        ("free_phase_ms", "free phase (ms)")]:
        vals = []
        for a in ALLOC_ORDER:
            v = cells.get(("overhead", 1, a))
            x = v[0].get(field) if v else None
            vals.append(f"{x:.2f}" if isinstance(x, (int, float)) and x >= 0 else "-")
        print(f"| {name} | " + " | ".join(vals) + " |")
    print("\n## Thread scaling (churn)\n")
    print("| threads | " + " | ".join(f"{a} M ops/s" for a in ALLOC_ORDER) + " |")
    print("|" + "---|" * (len(ALLOC_ORDER) + 1))
    for t in (1, 2, 4):
        row = []
        for a in ALLOC_ORDER:
            v = med(cells, "churn", t, a)
            row.append(f"{1e9 / v / 1e6:>10.2f}" if v else f"{'-':>10}")
        print(f"| T={t} | " + " | ".join(row) + " |")

    if rejected:
        print("\n## Rejected records\n")
        print("These records are EXCLUDED from every table above; cells that "
              "relied on them show '-'. A rejected record is a failed run "
              "(checksum/structure), never a result to average in.\n")
        for reason in rejected:
            print(f"- {reason}")
        print(f"\n{len(rejected)} record(s) rejected.")
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
