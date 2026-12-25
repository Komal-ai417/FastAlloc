# Soak campaign (section 6)

200,000,000 verified operations per configuration, 4 threads, 10 rounds; the verdict is soak_runner's own gate (payload integrity, exact live accounting, per-round RSS growth budget).

| configuration | verdict | rounds | RSS (round 2 -> last) | growth | seconds |
| --- | --- | --- | --- | --- | --- |
| default | **STABLE** | 10 | 90 MB -> 90 MB | 0.0 MB | 8 |
| all-on | **STABLE** | 10 | 49 MB -> 48 MB | 0.0 MB | 53 |

Reproduce:

```bash
python3 tools/soak_campaign.py --report docs/soak_report.md   # the 200M campaign
python3 tools/soak_campaign.py --ops 20000000                # the CI scale
```
