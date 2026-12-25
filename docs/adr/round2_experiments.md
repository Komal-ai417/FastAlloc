# Architecture experiments - benchmark comparison

One process per configuration, identical scenarios and operation counts (`bench_experiments`); medians over the repetitions (`FASTALLOC_BENCH_REPS`, default 1). The baseline is the default build; every other column enables exactly one experiment. `(x0.87)` is the ratio to the baseline for a lower-is-better metric.

| Scenario | Metric | default | R01 batched returns | R02 transfer cache | R05 span decay | R10 coalesced release | R12 quarantine | R01B slab-grouped flush | R03 page-bin sharding | R02B per-CPU arenas |
|:---|:---|---:||---:||---:||---:||---:||---:||---:||---:||---:|
| Build | `build` | 0.000 mask | 1.000 mask | 2.000 mask | 4.000 mask | 8.000 mask | 16.000 mask | 32.000 mask | 64.000 mask | 128.000 mask |
| Cross-thread hand-off (R01) | `handoff` | 166.519 ns/op | 211.834 ns/op (x1.27) | 151.807 ns/op (x0.91) | 86.840 ns/op (x0.52) | 189.200 ns/op (x1.14) | 259.696 ns/op (x1.56) | 160.379 ns/op (x0.96) | 160.563 ns/op (x0.96) | 198.084 ns/op (x1.19) |
| Cross-thread hand-off (R01) | `pending_bytes_high_water` | - | 655,360.000 bytes | - | - | - | - | - | - | - |
| Cross-thread hand-off (R01) | `pending_pushes` | 18.000 count | 2,816.000 count | 18.000 count | 17.000 count | 17.000 count | 8.000 count | 21.000 count | 19.000 count | 19.000 count |
| Cross-thread hand-off (R01) | `producers` | 1.000 threads | 1.000 threads | 1.000 threads | 1.000 threads | 1.000 threads | 1.000 threads | 1.000 threads | 1.000 threads | 1.000 threads |
| Thread churn / deferred hand-off (R01, R04) | `lifecycle` | 24,531.385 ns/op | 26,308.270 ns/op (x1.07) | 22,906.735 ns/op (x0.93) | 25,688.300 ns/op (x1.05) | 25,874.865 ns/op (x1.05) | 24,973.090 ns/op (x1.02) | 24,395.763 ns/op (x0.99) | 26,463.155 ns/op (x1.08) | 29,121.525 ns/op (x1.19) |
| Thread churn / deferred hand-off (R01, R04) | `pending_pushes` | 799.000 count | 800.000 count | 799.000 count | 799.000 count | 799.000 count | 799.000 count | 799.000 count | 799.000 count | 793.000 count |
| Hot-class TLS overflow (R02) | `overflow_cycle` | 26.901 ns/op | 26.893 ns/op (x1.00) | 26.666 ns/op (x0.99) | 26.903 ns/op (x1.00) | 27.148 ns/op (x1.01) | 45.213 ns/op (x1.68) | 28.110 ns/op (x1.04) | 26.883 ns/op (x1.00) | 26.820 ns/op (x1.00) |
| Hot-class TLS overflow (R02) | `transfer_parked` | - | - | 128.000 blocks | - | - | - | - | - | - |
| Span-cache decay retention (R05) | `cached_after_burst` | 2,617,344 bytes | 2,617,344 bytes | 2,486,272 bytes | 2,617,344 bytes | 2,617,344 bytes | 2,617,344 bytes | 2,617,344 bytes | 8,699,904 bytes | 2,617,344 bytes |
| Span-cache decay retention (R05) | `cached_at_0` | - | - | - | 2,617,344 bytes | - | - | - | - | - |
| Span-cache decay retention (R05) | `cached_at_full` | 2,617,344 bytes | 2,617,344 bytes | 2,486,272 bytes | 872,448.000 bytes | 2,617,344 bytes | 2,617,344 bytes | 2,617,344 bytes | 8,699,904 bytes | 2,617,344 bytes |
| Span-cache decay retention (R05) | `cached_at_half` | - | - | - | 1,609,728 bytes | - | - | - | - | - |
| Span-cache decay retention (R05) | `cached_at_quarter` | - | - | - | 2,080,768 bytes | - | - | - | - | - |
| Span-cache decay retention (R05) | `next_burst` | 11,773.453 ns/op | 10,899.094 ns/op (x0.93) | 8,696.828 ns/op (x0.74) | 10,977.703 ns/op (x0.93) | 11,776.547 ns/op (x1.00) | 10,706.141 ns/op (x0.91) | 10,045.453 ns/op (x0.85) | 11,636.828 ns/op (x0.99) | 12,546.906 ns/op (x1.07) |
| Span-cache decay retention (R05) | `next_burst_minor_faults` | 4.000 faults | 4.000 faults | 4.000 faults | 4.000 faults | 4.000 faults | 4.000 faults | 4.000 faults | 4.000 faults | 4.000 faults |
| Span-cache decay retention (R05) | `released_by_decay` | - | - | - | 1,744,896 bytes | - | - | - | - | - |
| Purge release calls (R10) | `cached_spans` | 15.000 spans | 15.000 spans | 15.000 spans | 15.000 spans | 15.000 spans | 15.000 spans | 15.000 spans | 15.000 spans | 15.000 spans |
| Purge release calls (R10) | `release_calls` | - | - | - | - | 2.000 calls | - | - | - | - |
| Purge release calls (R10) | `released_bytes` | 983,040.000 bytes | 983,040.000 bytes | 983,040.000 bytes | 983,040.000 bytes | - | 983,040.000 bytes | 983,040.000 bytes | 983,040.000 bytes | 983,040.000 bytes |
| Purge release calls (R10) | `spans_per_call` | - | - | - | - | 7.500 spans/call | - | - | - | - |
| Purge release calls (R10) | `spans_released` | - | - | - | - | 15.000 spans | - | - | - | - |
| Quarantine per-free cost (R12) | `alloc_free` | 20.220 ns/op | 20.131 ns/op (x1.00) | 19.948 ns/op (x0.99) | 19.711 ns/op (x0.97) | 20.338 ns/op (x1.01) | 38.158 ns/op (x1.89) | 19.881 ns/op (x0.98) | 20.134 ns/op (x1.00) | 20.278 ns/op (x1.00) |
| Quarantine per-free cost (R12) | `quarantine_slots` | - | - | - | - | - | 256.000 entries | - | - | - |
| Size-class / page / span / chunk boundaries (R09) | `16-class` | 17.217 ns/op | 17.266 ns/op | 17.236 ns/op | 17.190 ns/op | 17.389 ns/op | 30.738 ns/op | 17.196 ns/op | 17.258 ns/op | 17.340 ns/op |
| Size-class / page / span / chunk boundaries (R09) | `16-class-minus-1` | 17.454 ns/op | 17.228 ns/op | 17.359 ns/op | 17.354 ns/op | 17.340 ns/op | 29.698 ns/op | 17.316 ns/op | 17.378 ns/op | 17.301 ns/op |
| Size-class / page / span / chunk boundaries (R09) | `16-class-plus-1` | 17.275 ns/op | 17.239 ns/op | 17.300 ns/op | 17.000 ns/op | 17.241 ns/op | 36.970 ns/op | 17.271 ns/op | 17.256 ns/op | 17.315 ns/op |
| Size-class / page / span / chunk boundaries (R09) | `8k-class` | 52.958 ns/op | 53.958 ns/op | 55.125 ns/op | 80.625 ns/op | 53.917 ns/op | 57.833 ns/op | 54.458 ns/op | 69.083 ns/op | 54.583 ns/op |
| Size-class / page / span / chunk boundaries (R09) | `8k-class-minus-1` | 63.625 ns/op | 62.333 ns/op | 65.875 ns/op | 95.917 ns/op | 64.875 ns/op | 123.750 ns/op | 67.208 ns/op | 78.875 ns/op | 66.042 ns/op |
| Size-class / page / span / chunk boundaries (R09) | `8k-class-plus-1` | 52.458 ns/op | 51.792 ns/op | 52.958 ns/op | 79.125 ns/op | 53.000 ns/op | 55.042 ns/op | 52.917 ns/op | 66.083 ns/op | 51.875 ns/op |
| Size-class / page / span / chunk boundaries (R09) | `chunk` | 6,504.333 ns/op | 6,749.667 ns/op | 6,413.500 ns/op | 6,946.167 ns/op | 6,394.750 ns/op | 6,653.958 ns/op | 6,508.458 ns/op | 6,438.417 ns/op | 6,483.125 ns/op |
| Size-class / page / span / chunk boundaries (R09) | `chunk-minus-1` | 6,410.583 ns/op | 6,274.042 ns/op | 6,180.167 ns/op | 6,663.583 ns/op | 6,856.083 ns/op | 6,385.125 ns/op | 6,244.750 ns/op | 6,383.333 ns/op | 6,320.833 ns/op |
| Size-class / page / span / chunk boundaries (R09) | `chunk-plus-1` | 6,264.625 ns/op | 6,416.208 ns/op | 6,433.333 ns/op | 6,488.417 ns/op | 6,473.417 ns/op | 6,481.458 ns/op | 6,346.583 ns/op | 6,440.708 ns/op | 6,339.542 ns/op |
| Size-class / page / span / chunk boundaries (R09) | `max-small` | 19.266 ns/op | 22.523 ns/op | 18.770 ns/op | 19.198 ns/op | 21.024 ns/op | 2,433.963 ns/op | 18.615 ns/op | 21.914 ns/op | 19.206 ns/op |
| Size-class / page / span / chunk boundaries (R09) | `max-small-minus-1` | 24.256 ns/op | 24.337 ns/op | 22.599 ns/op | 22.734 ns/op | 24.307 ns/op | 2,445.612 ns/op | 23.432 ns/op | 28.978 ns/op | 24.637 ns/op |
| Size-class / page / span / chunk boundaries (R09) | `max-small-plus-1` | 417.958 ns/op | 421.958 ns/op | 356.500 ns/op | 457.750 ns/op | 454.458 ns/op | 156.542 ns/op | 413.750 ns/op | 458.792 ns/op | 476.500 ns/op |
| Size-class / page / span / chunk boundaries (R09) | `page` | 18.028 ns/op | 18.245 ns/op | 18.141 ns/op | 18.221 ns/op | 18.118 ns/op | 1,227.857 ns/op | 17.942 ns/op | 18.293 ns/op | 18.141 ns/op |
| Size-class / page / span / chunk boundaries (R09) | `page-minus-1` | 19.090 ns/op | 19.230 ns/op | 19.041 ns/op | 19.200 ns/op | 19.486 ns/op | 1,226.873 ns/op | 19.053 ns/op | 19.071 ns/op | 19.063 ns/op |
| Size-class / page / span / chunk boundaries (R09) | `page-plus-1` | 18.072 ns/op | 18.130 ns/op | 18.008 ns/op | 18.122 ns/op | 18.136 ns/op | 1,229.392 ns/op | 18.162 ns/op | 18.129 ns/op | 18.208 ns/op |
| Size-class / page / span / chunk boundaries (R09) | `pooled_16-class` | 1.000 bool | 1.000 bool | 1.000 bool | 1.000 bool | 1.000 bool | 1.000 bool | 1.000 bool | 1.000 bool | 1.000 bool |
| Size-class / page / span / chunk boundaries (R09) | `pooled_16-class-minus-1` | 1.000 bool | 1.000 bool | 1.000 bool | 1.000 bool | 1.000 bool | 1.000 bool | 1.000 bool | 1.000 bool | 1.000 bool |
| Size-class / page / span / chunk boundaries (R09) | `pooled_16-class-plus-1` | 1.000 bool | 1.000 bool | 1.000 bool | 1.000 bool | 1.000 bool | 1.000 bool | 1.000 bool | 1.000 bool | 1.000 bool |
| Size-class / page / span / chunk boundaries (R09) | `pooled_8k-class` | 1.000 bool | 1.000 bool | 1.000 bool | 1.000 bool | 1.000 bool | 1.000 bool | 1.000 bool | 1.000 bool | 1.000 bool |
| Size-class / page / span / chunk boundaries (R09) | `pooled_8k-class-minus-1` | 1.000 bool | 1.000 bool | 1.000 bool | 1.000 bool | 1.000 bool | 1.000 bool | 1.000 bool | 1.000 bool | 1.000 bool |
| Size-class / page / span / chunk boundaries (R09) | `pooled_8k-class-plus-1` | 1.000 bool | 1.000 bool | 1.000 bool | 1.000 bool | 1.000 bool | 1.000 bool | 1.000 bool | 1.000 bool | 1.000 bool |
| Size-class / page / span / chunk boundaries (R09) | `pooled_chunk` | 0.000 bool | 0.000 bool | 0.000 bool | 0.000 bool | 0.000 bool | 0.000 bool | 0.000 bool | 0.000 bool | 0.000 bool |
| Size-class / page / span / chunk boundaries (R09) | `pooled_chunk-minus-1` | 0.000 bool | 0.000 bool | 0.000 bool | 0.000 bool | 0.000 bool | 0.000 bool | 0.000 bool | 0.000 bool | 0.000 bool |
| Size-class / page / span / chunk boundaries (R09) | `pooled_chunk-plus-1` | 0.000 bool | 0.000 bool | 0.000 bool | 0.000 bool | 0.000 bool | 0.000 bool | 0.000 bool | 0.000 bool | 0.000 bool |
| Size-class / page / span / chunk boundaries (R09) | `pooled_max-small` | 1.000 bool | 1.000 bool | 1.000 bool | 1.000 bool | 1.000 bool | 1.000 bool | 1.000 bool | 1.000 bool | 1.000 bool |
| Size-class / page / span / chunk boundaries (R09) | `pooled_max-small-minus-1` | 1.000 bool | 1.000 bool | 1.000 bool | 1.000 bool | 1.000 bool | 1.000 bool | 1.000 bool | 1.000 bool | 1.000 bool |
| Size-class / page / span / chunk boundaries (R09) | `pooled_max-small-plus-1` | 1.000 bool | 1.000 bool | 1.000 bool | 1.000 bool | 1.000 bool | 1.000 bool | 1.000 bool | 1.000 bool | 1.000 bool |
| Size-class / page / span / chunk boundaries (R09) | `pooled_page` | 1.000 bool | 1.000 bool | 1.000 bool | 1.000 bool | 1.000 bool | 1.000 bool | 1.000 bool | 1.000 bool | 1.000 bool |
| Size-class / page / span / chunk boundaries (R09) | `pooled_page-minus-1` | 1.000 bool | 1.000 bool | 1.000 bool | 1.000 bool | 1.000 bool | 1.000 bool | 1.000 bool | 1.000 bool | 1.000 bool |
| Size-class / page / span / chunk boundaries (R09) | `pooled_page-plus-1` | 1.000 bool | 1.000 bool | 1.000 bool | 1.000 bool | 1.000 bool | 1.000 bool | 1.000 bool | 1.000 bool | 1.000 bool |
| Size-class / page / span / chunk boundaries (R09) | `pooled_span` | 0.000 bool | 0.000 bool | 0.000 bool | 0.000 bool | 0.000 bool | 0.000 bool | 0.000 bool | 0.000 bool | 0.000 bool |
| Size-class / page / span / chunk boundaries (R09) | `pooled_span-minus-1` | 0.000 bool | 0.000 bool | 0.000 bool | 0.000 bool | 0.000 bool | 0.000 bool | 0.000 bool | 0.000 bool | 0.000 bool |
| Size-class / page / span / chunk boundaries (R09) | `pooled_span-plus-1` | 0.000 bool | 0.000 bool | 0.000 bool | 0.000 bool | 0.000 bool | 0.000 bool | 0.000 bool | 0.000 bool | 0.000 bool |
| Size-class / page / span / chunk boundaries (R09) | `rss_16-class` | 0.000 bytes | 0.000 bytes | 0.000 bytes | 0.000 bytes | 0.000 bytes | 0.000 bytes | 0.000 bytes | 0.000 bytes | 0.000 bytes |
| Size-class / page / span / chunk boundaries (R09) | `rss_16-class-minus-1` | 0.000 bytes | 0.000 bytes | 0.000 bytes | 0.000 bytes | 0.000 bytes | 0.000 bytes | 0.000 bytes | 0.000 bytes | 0.000 bytes |
| Size-class / page / span / chunk boundaries (R09) | `rss_16-class-plus-1` | 0.000 bytes | 0.000 bytes | 0.000 bytes | 0.000 bytes | 0.000 bytes | 0.000 bytes | 0.000 bytes | 0.000 bytes | 0.000 bytes |
| Size-class / page / span / chunk boundaries (R09) | `rss_8k-class` | 0.000 bytes | 0.000 bytes | 0.000 bytes | 0.000 bytes | 0.000 bytes | 0.000 bytes | 0.000 bytes | 0.000 bytes | 0.000 bytes |
| Size-class / page / span / chunk boundaries (R09) | `rss_8k-class-minus-1` | 0.000 bytes | 0.000 bytes | 0.000 bytes | 0.000 bytes | 0.000 bytes | 0.000 bytes | 0.000 bytes | 0.000 bytes | 0.000 bytes |
| Size-class / page / span / chunk boundaries (R09) | `rss_8k-class-plus-1` | 0.000 bytes | 0.000 bytes | 0.000 bytes | 0.000 bytes | 0.000 bytes | 0.000 bytes | 0.000 bytes | 0.000 bytes | 0.000 bytes |
| Size-class / page / span / chunk boundaries (R09) | `rss_chunk` | 32,768.000 bytes | 32,768.000 bytes | 32,768.000 bytes | 32,768.000 bytes | 32,768.000 bytes | 32,768.000 bytes | 32,768.000 bytes | 32,768.000 bytes | 32,768.000 bytes |
| Size-class / page / span / chunk boundaries (R09) | `rss_chunk-minus-1` | 32,768.000 bytes | 32,768.000 bytes | 32,768.000 bytes | 32,768.000 bytes | 32,768.000 bytes | 32,768.000 bytes | 32,768.000 bytes | 32,768.000 bytes | 32,768.000 bytes |
| Size-class / page / span / chunk boundaries (R09) | `rss_chunk-plus-1` | 32,768.000 bytes | 32,768.000 bytes | 32,768.000 bytes | 32,768.000 bytes | 32,768.000 bytes | 32,768.000 bytes | 32,768.000 bytes | 32,768.000 bytes | 32,768.000 bytes |
| Size-class / page / span / chunk boundaries (R09) | `rss_max-small` | 0.000 bytes | 0.000 bytes | 0.000 bytes | 0.000 bytes | 0.000 bytes | 0.000 bytes | 0.000 bytes | 0.000 bytes | 0.000 bytes |
| Size-class / page / span / chunk boundaries (R09) | `rss_max-small-minus-1` | 2,097,152 bytes | 2,097,152 bytes | 2,097,152 bytes | 2,097,152 bytes | 2,097,152 bytes | 2,097,152 bytes | 2,097,152 bytes | 2,097,152 bytes | 2,097,152 bytes |
| Size-class / page / span / chunk boundaries (R09) | `rss_max-small-plus-1` | 0.000 bytes | 0.000 bytes | 0.000 bytes | 0.000 bytes | 0.000 bytes | 0.000 bytes | 0.000 bytes | 0.000 bytes | 0.000 bytes |
| Size-class / page / span / chunk boundaries (R09) | `rss_page` | 0.000 bytes | 0.000 bytes | 0.000 bytes | 0.000 bytes | 0.000 bytes | 0.000 bytes | 0.000 bytes | 0.000 bytes | 0.000 bytes |
| Size-class / page / span / chunk boundaries (R09) | `rss_page-minus-1` | 0.000 bytes | 0.000 bytes | 0.000 bytes | 0.000 bytes | 0.000 bytes | 0.000 bytes | 0.000 bytes | 0.000 bytes | 0.000 bytes |
| Size-class / page / span / chunk boundaries (R09) | `rss_page-plus-1` | 0.000 bytes | 0.000 bytes | 0.000 bytes | 0.000 bytes | 0.000 bytes | 0.000 bytes | 0.000 bytes | 0.000 bytes | 0.000 bytes |
| Size-class / page / span / chunk boundaries (R09) | `rss_span` | 32,768.000 bytes | 32,768.000 bytes | 32,768.000 bytes | 32,768.000 bytes | 32,768.000 bytes | 32,768.000 bytes | 32,768.000 bytes | 32,768.000 bytes | 32,768.000 bytes |
| Size-class / page / span / chunk boundaries (R09) | `rss_span-minus-1` | 2,125,824 bytes | 2,125,824 bytes | 2,125,824 bytes | 2,125,824 bytes | 2,125,824 bytes | 2,125,824 bytes | 2,125,824 bytes | 2,125,824 bytes | 2,125,824 bytes |
| Size-class / page / span / chunk boundaries (R09) | `rss_span-plus-1` | 32,768.000 bytes | 32,768.000 bytes | 32,768.000 bytes | 32,768.000 bytes | 32,768.000 bytes | 32,768.000 bytes | 32,768.000 bytes | 32,768.000 bytes | 32,768.000 bytes |
| Size-class / page / span / chunk boundaries (R09) | `span` | 6,886.083 ns/op | 7,107.208 ns/op | 6,467.958 ns/op | 6,664.292 ns/op | 6,826.375 ns/op | 6,910.375 ns/op | 6,974.292 ns/op | 7,476.708 ns/op | 6,965.000 ns/op |
| Size-class / page / span / chunk boundaries (R09) | `span-minus-1` | 24,864.000 ns/op | 20,811.208 ns/op | 13,983.083 ns/op | 17,322.292 ns/op | 16,348.042 ns/op | 18,243.667 ns/op | 22,556.875 ns/op | 16,466.042 ns/op | 16,982.958 ns/op |
| Size-class / page / span / chunk boundaries (R09) | `span-plus-1` | 6,475.333 ns/op | 6,408.875 ns/op | 6,314.000 ns/op | 6,602.083 ns/op | 6,388.875 ns/op | 6,490.542 ns/op | 6,508.042 ns/op | 6,531.417 ns/op | 6,473.875 ns/op |
| Size-class / page / span / chunk boundaries (R09) | `spans_16-class` | 0.000 spans | 0.000 spans | 0.000 spans | 0.000 spans | 0.000 spans | 0.000 spans | 0.000 spans | 0.000 spans | 0.000 spans |
| Size-class / page / span / chunk boundaries (R09) | `spans_16-class-minus-1` | 0.000 spans | 0.000 spans | 0.000 spans | 0.000 spans | 0.000 spans | 0.000 spans | 0.000 spans | 0.000 spans | 0.000 spans |
| Size-class / page / span / chunk boundaries (R09) | `spans_16-class-plus-1` | 0.000 spans | 0.000 spans | 0.000 spans | 0.000 spans | 0.000 spans | 0.000 spans | 0.000 spans | 0.000 spans | 0.000 spans |
| Size-class / page / span / chunk boundaries (R09) | `spans_8k-class` | 24.000 spans | 24.000 spans | 24.000 spans | 24.000 spans | 24.000 spans | 24.000 spans | 24.000 spans | 24.000 spans | 24.000 spans |
| Size-class / page / span / chunk boundaries (R09) | `spans_8k-class-minus-1` | 24.000 spans | 24.000 spans | 24.000 spans | 24.000 spans | 24.000 spans | 24.000 spans | 24.000 spans | 24.000 spans | 24.000 spans |
| Size-class / page / span / chunk boundaries (R09) | `spans_8k-class-plus-1` | 24.000 spans | 24.000 spans | 24.000 spans | 24.000 spans | 24.000 spans | 24.000 spans | 24.000 spans | 24.000 spans | 24.000 spans |
| Size-class / page / span / chunk boundaries (R09) | `spans_chunk` | 24.000 spans | 24.000 spans | 24.000 spans | 24.000 spans | 24.000 spans | 24.000 spans | 24.000 spans | 24.000 spans | 24.000 spans |
| Size-class / page / span / chunk boundaries (R09) | `spans_chunk-minus-1` | 24.000 spans | 24.000 spans | 24.000 spans | 24.000 spans | 24.000 spans | 24.000 spans | 24.000 spans | 24.000 spans | 24.000 spans |
| Size-class / page / span / chunk boundaries (R09) | `spans_chunk-plus-1` | 24.000 spans | 24.000 spans | 24.000 spans | 24.000 spans | 24.000 spans | 24.000 spans | 24.000 spans | 24.000 spans | 24.000 spans |
| Size-class / page / span / chunk boundaries (R09) | `spans_max-small` | 8.000 spans | 9.000 spans | 8.000 spans | 8.000 spans | 8.000 spans | 8.000 spans | 8.000 spans | 8.000 spans | 8.000 spans |
| Size-class / page / span / chunk boundaries (R09) | `spans_max-small-minus-1` | 8.000 spans | 9.000 spans | 8.000 spans | 8.000 spans | 8.000 spans | 8.000 spans | 8.000 spans | 8.000 spans | 8.000 spans |
| Size-class / page / span / chunk boundaries (R09) | `spans_max-small-plus-1` | 24.000 spans | 24.000 spans | 24.000 spans | 24.000 spans | 24.000 spans | 24.000 spans | 24.000 spans | 24.000 spans | 24.000 spans |
| Size-class / page / span / chunk boundaries (R09) | `spans_page` | 7.000 spans | 8.000 spans | 7.000 spans | 7.000 spans | 7.000 spans | 8.000 spans | 7.000 spans | 7.000 spans | 7.000 spans |
| Size-class / page / span / chunk boundaries (R09) | `spans_page-minus-1` | 7.000 spans | 8.000 spans | 7.000 spans | 7.000 spans | 7.000 spans | 8.000 spans | 7.000 spans | 7.000 spans | 7.000 spans |
| Size-class / page / span / chunk boundaries (R09) | `spans_page-plus-1` | 7.000 spans | 8.000 spans | 7.000 spans | 7.000 spans | 7.000 spans | 8.000 spans | 7.000 spans | 7.000 spans | 7.000 spans |
| Size-class / page / span / chunk boundaries (R09) | `spans_span` | 24.000 spans | 24.000 spans | 24.000 spans | 24.000 spans | 24.000 spans | 24.000 spans | 24.000 spans | 24.000 spans | 24.000 spans |
| Size-class / page / span / chunk boundaries (R09) | `spans_span-minus-1` | 24.000 spans | 24.000 spans | 24.000 spans | 24.000 spans | 24.000 spans | 24.000 spans | 24.000 spans | 24.000 spans | 24.000 spans |
| Size-class / page / span / chunk boundaries (R09) | `spans_span-plus-1` | 24.000 spans | 24.000 spans | 24.000 spans | 24.000 spans | 24.000 spans | 24.000 spans | 24.000 spans | 24.000 spans | 24.000 spans |
| Size-class / page / span / chunk boundaries (R09) | `waste_16-class` | 0.000 bytes | 0.000 bytes | 0.000 bytes | 0.000 bytes | 0.000 bytes | 0.000 bytes | 0.000 bytes | 0.000 bytes | 0.000 bytes |
| Size-class / page / span / chunk boundaries (R09) | `waste_16-class-minus-1` | 1.000 bytes | 1.000 bytes | 1.000 bytes | 1.000 bytes | 1.000 bytes | 1.000 bytes | 1.000 bytes | 1.000 bytes | 1.000 bytes |
| Size-class / page / span / chunk boundaries (R09) | `waste_16-class-plus-1` | 15.000 bytes | 15.000 bytes | 15.000 bytes | 15.000 bytes | 15.000 bytes | 15.000 bytes | 15.000 bytes | 15.000 bytes | 15.000 bytes |
| Size-class / page / span / chunk boundaries (R09) | `waste_8k-class` | 4,080.000 bytes | 4,080.000 bytes | 4,080.000 bytes | 4,080.000 bytes | 4,080.000 bytes | 4,080.000 bytes | 4,080.000 bytes | 4,080.000 bytes | 4,080.000 bytes |
| Size-class / page / span / chunk boundaries (R09) | `waste_8k-class-minus-1` | 4,081.000 bytes | 4,081.000 bytes | 4,081.000 bytes | 4,081.000 bytes | 4,081.000 bytes | 4,081.000 bytes | 4,081.000 bytes | 4,081.000 bytes | 4,081.000 bytes |
| Size-class / page / span / chunk boundaries (R09) | `waste_8k-class-plus-1` | 4,079.000 bytes | 4,079.000 bytes | 4,079.000 bytes | 4,079.000 bytes | 4,079.000 bytes | 4,079.000 bytes | 4,079.000 bytes | 4,079.000 bytes | 4,079.000 bytes |
| Size-class / page / span / chunk boundaries (R09) | `waste_chunk` | 4,080.000 bytes | 4,080.000 bytes | 4,080.000 bytes | 4,080.000 bytes | 4,080.000 bytes | 4,080.000 bytes | 4,080.000 bytes | 4,080.000 bytes | 4,080.000 bytes |
| Size-class / page / span / chunk boundaries (R09) | `waste_chunk-minus-1` | 4,081.000 bytes | 4,081.000 bytes | 4,081.000 bytes | 4,081.000 bytes | 4,081.000 bytes | 4,081.000 bytes | 4,081.000 bytes | 4,081.000 bytes | 4,081.000 bytes |
| Size-class / page / span / chunk boundaries (R09) | `waste_chunk-plus-1` | 4,079.000 bytes | 4,079.000 bytes | 4,079.000 bytes | 4,079.000 bytes | 4,079.000 bytes | 4,079.000 bytes | 4,079.000 bytes | 4,079.000 bytes | 4,079.000 bytes |
| Size-class / page / span / chunk boundaries (R09) | `waste_max-small` | 0.000 bytes | 0.000 bytes | 0.000 bytes | 0.000 bytes | 0.000 bytes | 0.000 bytes | 0.000 bytes | 0.000 bytes | 0.000 bytes |
| Size-class / page / span / chunk boundaries (R09) | `waste_max-small-minus-1` | 1.000 bytes | 1.000 bytes | 1.000 bytes | 1.000 bytes | 1.000 bytes | 1.000 bytes | 1.000 bytes | 1.000 bytes | 1.000 bytes |
| Size-class / page / span / chunk boundaries (R09) | `waste_max-small-plus-1` | 4,095.000 bytes | 4,095.000 bytes | 4,095.000 bytes | 4,095.000 bytes | 4,095.000 bytes | 4,095.000 bytes | 4,095.000 bytes | 4,095.000 bytes | 4,095.000 bytes |
| Size-class / page / span / chunk boundaries (R09) | `waste_page` | 0.000 bytes | 0.000 bytes | 0.000 bytes | 0.000 bytes | 0.000 bytes | 0.000 bytes | 0.000 bytes | 0.000 bytes | 0.000 bytes |
| Size-class / page / span / chunk boundaries (R09) | `waste_page-minus-1` | 1.000 bytes | 1.000 bytes | 1.000 bytes | 1.000 bytes | 1.000 bytes | 1.000 bytes | 1.000 bytes | 1.000 bytes | 1.000 bytes |
| Size-class / page / span / chunk boundaries (R09) | `waste_page-plus-1` | 15.000 bytes | 15.000 bytes | 15.000 bytes | 15.000 bytes | 15.000 bytes | 15.000 bytes | 15.000 bytes | 15.000 bytes | 15.000 bytes |
| Size-class / page / span / chunk boundaries (R09) | `waste_span` | 4,080.000 bytes | 4,080.000 bytes | 4,080.000 bytes | 4,080.000 bytes | 4,080.000 bytes | 4,080.000 bytes | 4,080.000 bytes | 4,080.000 bytes | 4,080.000 bytes |
| Size-class / page / span / chunk boundaries (R09) | `waste_span-minus-1` | 4,081.000 bytes | 4,081.000 bytes | 4,081.000 bytes | 4,081.000 bytes | 4,081.000 bytes | 4,081.000 bytes | 4,081.000 bytes | 4,081.000 bytes | 4,081.000 bytes |
| Size-class / page / span / chunk boundaries (R09) | `waste_span-plus-1` | 4,079.000 bytes | 4,079.000 bytes | 4,079.000 bytes | 4,079.000 bytes | 4,079.000 bytes | 4,079.000 bytes | 4,079.000 bytes | 4,079.000 bytes | 4,079.000 bytes |
| TLS overflow flush, slab-grouped (R01B) | `blocks_per_group` | - | - | - | - | - | - | 384.688 blocks | - | - |
| TLS overflow flush, slab-grouped (R01B) | `flush_cycle` | 30.775 ns/op | 30.658 ns/op (x1.00) | 29.907 ns/op (x0.97) | 30.378 ns/op (x0.99) | 33.908 ns/op (x1.10) | 55.835 ns/op (x1.81) | 31.495 ns/op (x1.02) | 33.632 ns/op (x1.09) | 30.391 ns/op (x0.99) |
| TLS overflow flush, slab-grouped (R01B) | `grouped_blocks` | - | - | - | - | - | - | 92,325.000 blocks | - | - |
| Large-span page-bin traffic (R03) | `shards_used` | - | - | - | - | - | - | - | 2.000 shards | - |
| Large-span page-bin traffic (R03) | `span_cycle` | 1,323.021 ns/op | 1,285.245 ns/op (x0.97) | 1,246.901 ns/op (x0.94) | 1,276.802 ns/op (x0.97) | 1,403.542 ns/op (x1.06) | 1,455.380 ns/op (x1.10) | 1,274.560 ns/op (x0.96) | 1,386.047 ns/op (x1.05) | 1,352.091 ns/op (x1.02) |
| Pinned-CPU arena locality (R02B) | `arena_selection` | - | - | - | - | - | - | - | - | 1.000 bool |
| Pinned-CPU arena locality (R02B) | `churn_op` | 29.894 ns/op | 30.677 ns/op (x1.03) | 29.683 ns/op (x0.99) | 29.846 ns/op (x1.00) | 29.470 ns/op (x0.99) | 49.671 ns/op (x1.66) | 31.007 ns/op (x1.04) | 29.888 ns/op (x1.00) | 31.920 ns/op (x1.07) |
| Pinned-CPU arena locality (R02B) | `pinned_workers` | 2.000 threads | 2.000 threads | 2.000 threads | 2.000 threads | 2.000 threads | 2.000 threads | 2.000 threads | 2.000 threads | 2.000 threads |

Notes: `pending_pushes` counts pending-queue publications (R01: one per batch); `pending_bytes_high_water` is the largest byte count parked on any one (arena, class) queue; `transfer_parked` the blocks in the arena transfer caches (R02); `cached_at_*` the page-cache bytes at fractions of the decay interval (R05, manual clock); `release_calls` the OS release calls of one purge and `spans_per_call` how many spans each covered (R10); `quarantine_slots` the entries waiting in the thread quarantine (R12); the `boundary_sweep` rows report ns/op, class rounding waste, pool backing, OS span allocations and RSS delta per size (R09).
