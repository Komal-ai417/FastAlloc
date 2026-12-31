# Capacity planning (section 14)

Model fitted on `/tmp/cap_live.jsonl` (15 samples):

```
samples: 15  (live 0 B .. 1.0 MiB)
overhead (RSS floor): 4.6 MiB
marginal cost of live bytes (slope): 253.757x
peak RSS observed: 261.3 MiB
capacity at a 2048 MB limit: 8.1 MiB of live data

target live set   predicted RSS   headroom to the limit
         2.0 MiB        515.4 MiB             1.50 GiB
         4.0 MiB         1.00 GiB           1021.7 MiB
         6.0 MiB         1.50 GiB            510.9 MiB
         8.1 MiB         2.00 GiB                  0 B
        10.1 MiB         2.50 GiB                  0 B
        12.1 MiB         3.00 GiB                  0 B
```

The model is `RSS = overhead + slope * live`; the slope bundles slab
interior fragmentation, page-cache retention and TLS-bin slack.
Extrapolations beyond the observed live set are linear guesses -
re-measure with a bigger workload before trusting them.

## The two fits, and what each is good for

* **The soak series** (flat live set): the model reports the process floor
  (90 MiB RSS with 4 worker threads at 200M ops) and flags the degenerate
  slope honestly - a constant live set cannot pin the marginal cost, so the
  page-cache retention is quoted as the bound instead. Use this fit to size
  the steady-state footprint of a service.
* **The live-view series** (mixed workload with span churn): the slope is
  steep (hundreds of resident bytes per live byte at this scale) because the
  96-KiB span churn of the `mixed` workload faults far more than the live
  set itself - the number is real for THAT workload and is exactly the
  measurement a capacity planner needs before trusting extrapolations.

Re-measure with the workload you actually run:

```bash
./build/fast_alloc_live_view --duration-ms 5000 --threads 8 --json live.jsonl
python3 tools/capacity_plan.py --live live.jsonl --limit-mb 2048 --report plan.md
```
