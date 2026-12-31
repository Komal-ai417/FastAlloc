#!/usr/bin/env python3
"""Capacity planning: the RSS -> capacity model (section 14).

Input: the JSONL of a live_view or soak_runner run (t_ms, rss, live_bytes,
page_cache_bytes, tls_blocks). The model:

    RSS(live) = overhead + slope * live

fit on the observed samples: 'overhead' is the RSS at the lowest observed
live set (the process floor: code, stacks, the allocator's pools at rest),
and 'slope' is (peak_rss - overhead) / (peak_live - min_live) - the marginal
resident cost of one live byte, which includes slab interior fragmentation,
the retention of the page cache and the TLS bins.

Output: a capacity table - for a series of target live sets, the predicted
RSS, and the headroom against a memory limit (default 1 GiB). Also the
inverse: the live set this process could carry within the limit.

    python3 tools/capacity_plan.py --live view.jsonl
    python3 tools/capacity_plan.py --live soak.jsonl --limit-mb 2048 \
        --report docs/capacity_plan.md

The fit is only as good as the input: a workload with a nearly constant
live set cannot pin the slope (the tool says so and uses the page-cache
retention as the upper bound of the slope instead).
"""
import argparse
import json
from pathlib import Path


def read_jsonl(path):
    rows = []
    for line in open(path):
        line = line.strip()
        if line:
            try:
                rows.append(json.loads(line))
            except json.JSONDecodeError:
                continue
    return rows


def fit(rows):
    pts = [(r.get("live_bytes", 0), r.get("rss", 0)) for r in rows]
    if not pts:
        return None
    min_live = min(p[0] for p in pts)
    max_live = max(p[0] for p in pts)
    at_min = [rss for live, rss in pts if live == min_live]
    overhead = min(at_min)
    peak_rss = max(rss for _, rss in pts)
    if max_live > min_live:
        slope = (peak_rss - overhead) / (max_live - min_live)
        degenerate = False
    else:
        # A flat live set cannot pin the slope; the retention of the page
        # cache is the honest upper bound of the marginal cost.
        page_cache = max(r.get("page_cache_bytes", 0) for r in rows)
        slope = page_cache / max(1, min_live)
        degenerate = True
    return {
        "overhead": overhead,
        "slope": slope,
        "min_live": min_live,
        "max_live": max_live,
        "peak_rss": peak_rss,
        "degenerate": degenerate,
        "samples": len(rows),
    }


def human(n):
    if n >= 1024 * 1024 * 1024:
        return f"{n / (1024 * 1024 * 1024):.2f} GiB"
    if n >= 1024 * 1024:
        return f"{n / (1024 * 1024):.1f} MiB"
    if n >= 1024:
        return f"{n / 1024:.1f} KiB"
    return f"{n} B"


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--live", required=True, help="live_view/soak JSONL")
    ap.add_argument("--limit-mb", type=int, default=1024, help="memory limit (default 1024)")
    ap.add_argument("--report", default=None, help="write a markdown report")
    args = ap.parse_args()

    rows = read_jsonl(args.live)
    m = fit(rows)
    if not m:
        raise SystemExit("no samples")
    limit = args.limit_mb * 1024 * 1024
    capacity = max(0, (limit - m["overhead"]) / m["slope"]) if m["slope"] else limit

    out = []
    out.append(f"samples: {m['samples']}  (live {human(m['min_live'])} .. {human(m['max_live'])})")
    out.append(f"overhead (RSS floor): {human(m['overhead'])}")
    out.append(f"marginal cost of live bytes (slope): {m['slope']:.3f}x"
               + ("  [upper-bound estimate: the live set was flat]" if m["degenerate"] else ""))
    out.append(f"peak RSS observed: {human(m['peak_rss'])}")
    out.append(f"capacity at a {args.limit_mb} MB limit: {human(capacity)} of live data")
    out.append("")
    out.append("target live set   predicted RSS   headroom to the limit")
    for frac in (0.25, 0.5, 0.75, 1.0, 1.25, 1.5):
        target = capacity * frac if capacity else limit * frac
        rss = m["overhead"] + m["slope"] * target
        headroom = human(max(0, limit - rss))
        out.append(f"{human(target):>16}   {human(rss):>14}   {headroom:>18}")
    text = "\n".join(out)
    print(text)

    if args.report:
        md = [
            "# Capacity planning (section 14)",
            "",
            f"Model fitted on `{args.live}` ({m['samples']} samples):",
            "",
            "```",
            text,
            "```",
            "",
            "The model is `RSS = overhead + slope * live`; the slope bundles slab",
            "interior fragmentation, page-cache retention and TLS-bin slack.",
            "Extrapolations beyond the observed live set are linear guesses -",
            "re-measure with a bigger workload before trusting them.",
            "",
        ]
        Path(args.report).write_text("\n".join(md))
        print(f"report written to {args.report}")


if __name__ == "__main__":
    main()
