# ADR-015: The section-6 soak campaign

## Status

Implemented: `tools/soak_runner` (the long-run gate) and
`tools/soak_campaign.py` (the configuration sweep + report). The full
campaign is 200M verified operations per configuration; CI runs the 20M
scale and the 200M command is documented for local runs.

## Question

Section 6 had a 20-second fuzz smoke per configuration, not a long-run
stability campaign: no gate that watches RSS over tens of millions of
operations and fails on growth.

## What was built

- `soak_runner --ops N --threads T [--round-ops K] [--max-rss-growth-kb
  KB] [--json F]`: verified alloc/free traffic (payload fill + check per
  op, a rolling live window, span churn), rounds closed by a full state
  sample (RSS, live bytes, page cache, TLS, span bins - the same JSONL
  shape as live_view, so the dashboard and capacity planner consume it).
  The gate: no payload failure, exact live accounting at the end, and
  per-round RSS growth under the budget after the warm-up round.
- `soak_campaign.py --configs default,all-on,...`: builds each
  configuration, runs the soak, and writes docs/soak_report.md.
- Measured on the review host: 20M ops take ~3 s (default) to ~8 s
  (all-on); the full 200M campaign is well under two minutes per
  configuration. Zero RSS growth across rounds at both scales.

## Verdict semantics

A soak verdict is STABLE only when all three gates pass; the default
budget (4096 KB/round) is deliberately generous for shared CI runners -
tighten it (e.g. 256 KB/round) for a leak hunt. The report carries the
first-to-last RSS series so a slow drift is visible even under budget.

## Rollback

The runner is a tool target; the campaign is a script. Drop the CI job
or run smaller `--ops`. Nothing in the library changed.
