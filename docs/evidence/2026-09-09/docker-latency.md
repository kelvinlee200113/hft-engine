# Tick-to-book tail latency — paced-ladder driver

- Timer: ARM `cntvct_el0` virtual count register — not a CPU cycle counter; raw ticks converted via ticks_to_ns.
- `cntfrq_el0`: 24000000 Hz — 41.67 ns/tick period, 208.3 ns resolution floor (5x).
- Every sample is tick-quantized: a multiple of the 41.67 ns period.
- Span: intended send time (T1, coordinated-omission-aware stamp) -> book-apply complete (T2). Cold path (T3) excluded by design.
- Event stream deterministic per seed (seed=42, 4000000 events/run); timing values are physical and vary run to run.
- Platform: Linux 6.12.68-linuxkit aarch64
- Compiler: 11.4.0
- Record VM/host details separately; no absolute HFT latency claims.
- CPU affinity: each run requires successful pinning to CPUs 0/1/2.

## Calibration — median sustained throughput

- free-run (recording off) pass 1: 4000000 events in 0.131 s -> 30538275 events/s
- free-run (recording off) pass 2: 4000000 events in 0.125 s -> 31977520 events/s
- free-run (recording off) pass 3: 4000000 events in 0.131 s -> 30532215 events/s
- free-run (recording off) pass 4: 4000000 events in 0.131 s -> 30553680 events/s
- free-run (recording off) pass 5: 4000000 events in 0.130 s -> 30763946 events/s
- saturated (recording on) pass 1: 4000000 events in 0.220 s -> 18199604 events/s
- saturated (recording on) pass 2: 4000000 events in 0.217 s -> 18452344 events/s
- saturated (recording on) pass 3: 4000000 events in 0.218 s -> 18340148 events/s
- saturated (recording on) pass 4: 4000000 events in 0.218 s -> 18323782 events/s
- saturated (recording on) pass 5: 4000000 events in 0.219 s -> 18233656 events/s

- Free-run median (uninstrumented): 30553680 events/s
- Median sustained throughput of the measured system (recording on; ladder base): 18323782 events/s
- Disclosed probe effect (isb + counter read per event): 60% of free-run throughput retained

## Paced ladder — median tick-to-book percentiles by offered load

Each reported percentile is the median of 3 lossless runs at the same rate; max is the worst observed sample across those runs.

| Offered load | Rate (events/s) | Runs | Samples/run | p50 (ns) | p99 (ns) | p99.9 (ns) | max (ns) |
|---|---|---|---|---|---|---|---|
| 25% | 4580945 | 3 | 4000000 | 125 | 816542 | 5237542 | 26225458 |
| 50% | 9161891 | 3 | 4000000 | 125 | 3792 | 10458 | 719667 |
| 80% | 14659025 | 3 | 4000000 | 125 | 8667 | 45583 | 510708 |

Note: 25% rung p50 (125 ns) is below the 208.3 ns resolution floor — read it as "<= a few ticks", not a resolved value.

Note: 50% rung p50 (125 ns) is below the 208.3 ns resolution floor — read it as "<= a few ticks", not a resolved value.

Note: 80% rung p50 (125 ns) is below the 208.3 ns resolution floor — read it as "<= a few ticks", not a resolved value.

## Shape — tail-to-median ratios

- 25% load (4580945 events/s): p99 = 6532.3x p50, p99.9 = 41900.3x p50, max = 209804x p50
- 50% load (9161891 events/s): p99 = 30.3x p50, p99.9 = 83.7x p50, max = 5757x p50
- 80% load (14659025 events/s): p99 = 69.3x p50, p99.9 = 364.7x p50, max = 4086x p50
- p99.9 trend across 25% -> 50% -> 80% load: 5237542 -> 10458 -> 45583 ns
