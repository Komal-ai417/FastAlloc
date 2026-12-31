#!/usr/bin/env python3
"""Offline HTML dashboard for the FastAlloc section-15 tooling.

Renders one self-contained HTML page (inline SVG, no external assets, no
JavaScript dependencies) from the JSONL outputs of the other tools:

    live_view --json FILE      time series: rss, live_bytes, page_cache_bytes,
                               tls_blocks, span_blocks (one line per sample)
    layout_viz --json FILE     final occupancy: tls classes and page bins
    soak_runner --json FILE    per-round stability samples (same shape as
                               live_view plus round markers)
    replay_debugger           a checkpoint file renders as a summary card

    python3 tools/dashboard.py --live view.jsonl --layout layout.jsonl \
        --checkpoint cp.json --title "FastAlloc live view" --out dashboard.html

The page has: summary cards (peak RSS, final live bytes, page-cache bytes),
two line charts (RSS + live bytes over time; page cache + TLS + spans over
time) and the layout bar chart, when the inputs exist.
"""
import argparse
import json
import math
from pathlib import Path


def read_jsonl(path):
    rows = []
    with open(path) as f:
        for line in f:
            line = line.strip()
            if line:
                try:
                    rows.append(json.loads(line))
                except json.JSONDecodeError:
                    continue
    return rows


def line_chart(series, title, unit, width=860, height=260):
    """series: list of (label, color, points) with points = [(x, y)]."""
    pad = {"l": 64, "r": 16, "t": 30, "b": 34}
    w, h = width - pad["l"] - pad["r"], height - pad["t"] - pad["b"]
    all_pts = [p for _, _, pts in series for p in pts]
    if not all_pts:
        return ""
    xmax = max(p[0] for p in all_pts) or 1
    ymin = min(0, min(p[1] for p in all_pts))
    ymax = max(p[1] for p in all_pts) or 1
    if ymax == ymin:
        ymax = ymin + 1

    def sx(x):
        return pad["l"] + (x / xmax) * w

    def sy(y):
        return pad["t"] + h - ((y - ymin) / (ymax - ymin)) * h

    parts = [
        f'<svg xmlns="http://www.w3.org/2000/svg" width="{width}" height="{height}" '
        f'font-family="monospace" font-size="11">',
        f'<text x="{pad["l"]}" y="18">{title} ({unit})</text>',
        # grid lines + y labels
    ]
    for i in range(5):
        y = ymin + (ymax - ymin) * i / 4
        yy = sy(y)
        parts.append(
            f'<line x1="{pad["l"]}" y1="{yy:.1f}" x2="{width - pad["r"]}" '
            f'y2="{yy:.1f}" stroke="#dddddd"/>'
        )
        label = f"{y / (1024 * 1024):.1f}M" if ymax > 4 * 1024 * 1024 else f"{y:.0f}"
        parts.append(
            f'<text x="{pad["l"] - 58}" y="{yy + 4:.1f}" text-anchor="start">{label}</text>'
        )
    for i in range(5):
        x = xmax * i / 4
        parts.append(
            f'<text x="{sx(x):.1f}" y="{height - 10}" text-anchor="middle">'
            f"{x / 1000:.0f}k</text>"
        )
    for label, color, pts in series:
        if len(pts) < 2:
            continue
        d = " ".join(f"{sx(x):.1f},{sy(y):.1f}" for x, y in pts)
        parts.append(f'<polyline fill="none" stroke="{color}" stroke-width="1.6" '
                     f'points="{d}"/>')
    for i, (label, color, _pts) in enumerate(series):
        parts.append(
            f'<rect x="{pad["l"] + i * 130}" y="{height + 6}" width="10" height="10" '
            f'fill="{color}"/>'
        )
        parts.append(
            f'<text x="{pad["l"] + i * 130 + 14}" y="{height + 15}">{label}</text>'
        )
    parts.append("</svg><br/>")
    return "".join(parts)


def card(title, value, sub=""):
    sub_html = f'<div class="sub">{sub}</div>' if sub else ""
    return (f'<div class="card"><div class="card-title">{title}</div>'
            f'<div class="card-value">{value}</div>{sub_html}</div>')


def bars_chart(rows, title, width=860, height_per_row=22):
    """rows: list of (label, value, value_label, color)."""
    if not rows:
        return ""
    maxv = max(r[1] for r in rows) or 1
    height = 40 + len(rows) * height_per_row
    parts = [
        f'<svg xmlns="http://www.w3.org/2000/svg" width="{width}" height="{height}" '
        f'font-family="monospace" font-size="11">',
        f'<text x="10" y="20">{title}</text>',
    ]
    y = 34
    label_w, bar_w = 120, 620
    for label, value, value_label, color in rows:
        w = value * bar_w / maxv
        parts.append(f'<text x="10" y="{y + 12}">{label}</text>')
        parts.append(f'<rect x="{label_w}" y="{y}" width="{w:.1f}" height="12" '
                     f'fill="{color}"/>')
        parts.append(f'<text x="{label_w + bar_w + 8}" y="{y + 12}">{value_label}</text>')
        y += height_per_row
    parts.append("</svg><br/>")
    return "".join(parts)


def human(n):
    if n > 4 * 1024 * 1024:
        return f"{n / (1024 * 1024):.1f} MB"
    if n > 4096:
        return f"{n / 1024:.1f} KB"
    return f"{n} B"


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--live", default=None, help="live_view/soak JSONL (time series)")
    ap.add_argument("--layout", default=None, help="layout_viz JSONL (occupancy)")
    ap.add_argument("--checkpoint", default=None, help="replay_debugger checkpoint JSON")
    ap.add_argument("--title", default="FastAlloc dashboard")
    ap.add_argument("--out", default="dashboard.html")
    args = ap.parse_args()

    sections = []
    cards = []
    ts = read_jsonl(args.live) if args.live else []
    if ts:
        peak_rss = max((r.get("rss", 0) for r in ts), default=0)
        final = ts[-1] if ts else {}
        cards += [
            card("samples", str(len(ts)), f"{ts[0].get('t_ms', 0)}-"
                 f"{final.get('t_ms', 0)} ms"),
            card("peak RSS", human(peak_rss)),
            card("final live bytes", human(final.get("live_bytes", 0)),
                 f"{final.get('live_blocks', 0)} blocks"),
            card("final page cache", human(final.get("page_cache_bytes", 0))),
        ]
        tcol = [(r.get("t_ms", 0), r.get("rss", 0)) for r in ts]
        lcol = [(r.get("t_ms", 0), r.get("live_bytes", 0)) for r in ts]
        ccol = [(r.get("t_ms", 0), r.get("page_cache_bytes", 0)) for r in ts]
        tls = [(r.get("t_ms", 0), r.get("tls_blocks", 0)) for r in ts]
        spans = [(r.get("t_ms", 0), r.get("span_blocks", 0)) for r in ts]
        sections.append(line_chart(
            [("RSS", "#2a6f97", tcol), ("live bytes", "#bc4749", lcol)],
            "Resident set and live bytes", "bytes"))
        sections.append(line_chart(
            [("page cache", "#2a6f97", ccol), ("TLS blocks", "#f4a261", tls),
             ("span bins", "#bc4749", spans)],
            "Cache occupancy", "bytes / blocks"))
    lay = read_jsonl(args.layout) if args.layout else []
    if lay:
        tls_rows = [(f"class {r['class_bytes']}B", r["blocks"], str(r["blocks"]), "#2a6f97")
                    for r in lay if r.get("kind") == "tls_class"]
        bin_rows = [(f"bin {r['pages']}p", r["spans"], str(r["spans"]), "#bc4749")
                    for r in lay if r.get("kind") == "page_bin"]
        cards.append(card("tls classes parked", str(len(tls_rows))))
        cards.append(card("page bins parked", str(len(bin_rows))))
        sections.append(bars_chart(tls_rows, "TLS blocks per size class"))
        sections.append(bars_chart(bin_rows, "Page-cache spans per bin"))
    if args.checkpoint and Path(args.checkpoint).exists():
        cp = json.load(open(args.checkpoint))
        cards.append(card("replay checkpoint",
                          f"op {cp.get('op_cursor', 0)}",
                          f"{cp.get('live_handles', 0)} handles, "
                          f"{human(cp.get('live_bytes', 0))}"))

    html = f"""<!DOCTYPE html>
<html><head><meta charset="utf-8"><title>{args.title}</title>
<style>
 body {{ font-family: ui-monospace, monospace; margin: 24px; background: #fafafa; }}
 h1 {{ font-size: 20px; }}
 .cards {{ display: flex; flex-wrap: wrap; gap: 12px; margin: 16px 0; }}
 .card {{ background: #fff; border: 1px solid #e0e0e0; border-radius: 8px;
          padding: 12px 16px; min-width: 150px; }}
 .card-title {{ color: #666; font-size: 12px; }}
 .card-value {{ font-size: 20px; font-weight: bold; margin-top: 4px; }}
 .sub {{ color: #888; font-size: 11px; margin-top: 2px; }}
 .section {{ background: #fff; border: 1px solid #e0e0e0; border-radius: 8px;
             padding: 12px; margin: 12px 0; }}
 footer {{ color: #888; font-size: 11px; margin-top: 20px; }}
</style></head><body>
<h1>{args.title}</h1>
<div class="cards">{''.join(cards)}</div>
{''.join(f'<div class="section">{s}</div>' for s in sections)}
<footer>generated by tools/dashboard.py from the section-15 tooling JSONL</footer>
</body></html>
"""
    Path(args.out).write_text(html)
    print(f"dashboard written to {args.out} ({len(ts)} samples, {len(lay)} layout rows)")


if __name__ == "__main__":
    main()
