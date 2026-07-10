# Benchmark results — hft-engine-mvp

Relative/throughput measurements only — this is a UTM VM; no absolute-latency
claims are made from it (see CONTEXT.md "Relative Benchmark").

## Measurement environment — virtual-counter harness (T25)

- Timer: ARM `cntvct_el0` virtual count register — a virtual *count* register, **not** a CPU cycle counter. Units are nanoseconds; raw ticks are converted via `ticks_to_ns`, never reported as cycles.
- `cntfrq_el0`: 24000000 Hz
- Timer period: 41.6667 ns/tick
- Resolution floor (5× period): 208.333 ns — per-op latencies below this cannot be resolved per-op and are measured in batch-aggregate mode.
- Environment: UTM Ubuntu 26.04 arm64 VM on Apple M4. Relative speedups only; no absolute latency claims. The guest may report a different `cntfrq` than the host.

> Regenerate this block from live hardware: `./build/hft_bench_meta` (prints the header above to stdout; read from the registers, never invented).

### Methodology (timing modes + significance gate)

- **Timing modes.** `per-op` (median per-op latency ≥ the resolution floor): time each op, sort raw ticks, convert to ns, report min / median / p99 / stddev. `batch-aggregate` (median per-op below the floor): time a batch of K ops, per-op = `batch_ns / K`, repeat R ≥ 30 times, report mean per-op ns + run-to-run stddev (no per-op p99).
- **Significance gate.** A speedup is quoted only when **both** hold: (1) the baseline per-op is above the resolution floor, and (2) the bootstrap 95% CI for the baseline/optimized ratio excludes 1.0. A ratio of noisy means is not Gaussian, so the CI is built by nonparametric resampling, not σ-multiples. Otherwise the result is **"no measurable impact in this VM environment"** — a legitimate outcome, not a failure.

## Technique results — virtual-counter harness (T26)

Each row declares its timing mode and either a CI-passing speedup (with bootstrap
95% CI bounds) or the "no measurable impact in this VM environment" wording —
never a bare number. Variants live in one source per technique
(`include/bench_techniques.hpp`), toggled by template parameter; the driver is
`src/bench_techniques.cpp` (target `hft_bench_tech`). Regenerate: `./build/hft_bench_tech`.

| Technique | Mode | Baseline (ns/op) | Optimized (ns/op) | Speedup (bootstrap 95% CI) |
|---|---|---|---|---|
| (a1) false sharing: packed → `alignas(128)` counters | batch-aggregate (2-thread) | 3.51 | 0.928 | **3.78× (95% CI 3.66–3.93)** |
| (a2) false sharing: packed 24 B → 128 B padded slots | batch-aggregate (2-thread) | 0.289 | 0.165 | **1.75× (95% CI 1.69–1.82)** (intermittent — see note) |
| (b) ring wrap: `%N` → `&(N-1)` | batch-aggregate | 0.548 | 0.269 | **2.04× (95% CI 1.90–2.17)** |
| (c) branch hints: none → `[[likely]]/[[unlikely]]` | batch-aggregate | 0.299 | 0.285 | no measurable impact in this VM environment |
| (d) prefetch: none → `__builtin_prefetch` | batch-aggregate | 102 | 95 | no measurable impact in this VM environment (borderline) |
| (e) NEON: scalar → `vcgtq_s32` | batch-aggregate | 82 | 82 | no measurable impact in this VM environment (borderline) |
| (f) cached-position under contention: off → on | batch-aggregate (2-thread) | 42.7 | 3.11 | **13.7× (95% CI 13.4–14.1)** |

All numbers are real output of `./build/hft_bench_tech` on the VM (g++ 15, `-O3
-march=native`, M4 under UTM); regenerate with that binary. The three 2-thread
benchmarks (a1, a2, f) pin producer/consumer to separate cores (`spawn_pinned`,
Linux `pthread_setaffinity_np`) so the contention signal is reproducible rather
than scheduler-dependent.

**Cache-line width (guest-vs-host disclosure).** (a) is measured at
`CACHELINE = 128` — the Apple M4 host effective L1 line (T00). The Ubuntu arm64
guest's own probe reports 64; we pad to the **host** width, never the guest's
report, because the silicon executing the code is the host's. Padding to 64
would leave the counters straddling a single 128-B host line and false-share
anyway. `TechniqueA.PaddingPolicySeparatesLinesAtCacheline` asserts the aligned
layout actually separates the counters/slots by ≥ 128 B; if T00's host width
were ever re-measured ≠ 128, this benchmark's padding policy must be re-derived
before the numbers can be quoted.

Notes:

- **(a1)** Two `std::atomic<uint64_t>` counters, each hammered with relaxed
  `fetch_add` by its own pinned thread. Packed (adjacent) → both on one 128-B
  line, so each RMW steals exclusive ownership from the other core (false
  sharing); `alignas(128)` → a line each, no contention. Robust **3.78×** across
  runs — the cleanest demonstration of why the ring pads `producer_seq_` /
  `consumer_seq_`.
- **(a2)** Two threads each write their own 24-B slot in a 2-slot array. Packed →
  both slots share a line; padded to 128 B → separate lines. **~1.75× when the
  contention materializes, but intermittent:** ~1 run in 3 the packed baseline
  collapses to the padded level (a single-location `volatile` store is cheap
  enough that line ownership can settle). The robust, headline false-sharing
  number is (a1); (a2) is reported as a family member with this honest caveat.
- **(b)** The `%N` baseline sources its modulus `n` through a `volatile` so the
  compiler cannot constant-fold `% 1024` into a mask and erase the difference
  under test; both variants then take the same runtime `n`, isolating divide vs
  bitwise-AND. Per-op latency (~0.3–0.6 ns) is far below the 208 ns resolution
  floor, so this is timed in **batch-aggregate** mode (K = 100 000 ops/batch,
  R = 50 batches); the bootstrap CI is computed on the per-batch totals, which
  clear the floor, and the ratio equals the per-op ratio. CI excludes 1.0 →
  quotable.
- **(c)** Hot/cold stream (~1 in 64 elements take the rare cold path). The hint
  only steers code layout, not the result. CI straddles 1.0 → the honest verdict
  is no measurable impact: the M4 branch predictor already handles a predictable
  branch, so `[[likely]]/[[unlikely]]` buys nothing measurable here. This is a
  legitimate outcome, not a failure.
- **(d)** Best-bid scan over the all-zero 1024-level dense mirror (worst case:
  full traversal, returns `NO_BID`). The spec planned per-op mode, but a single
  full scan measured ~160 ns — *below* the 208 ns floor (the M4 retires >1
  level/cycle), so per-op timing is not resolvable. Measured correction: switched
  to **batch-aggregate** (K = 1000 scans/batch), where the per-scan cost is
  ~95–112 ns and the batch totals clear the floor. **Borderline:** the prefetch
  ratio flips run-to-run between ~0.99 (no impact) and ~1.07–1.11× (CI clears
  1.0); it is not robustly significant, so the conservative honest verdict is no
  measurable impact. A contiguous descending scan is already saturated by the
  hardware prefetcher, so `__builtin_prefetch` adds little beyond instruction
  overhead.
- **(e)** Book-depth count (levels with qty > 0) over a mixed 1024-level mirror,
  `vcgtq_s32` 4 lanes at a time vs a scalar loop. Same sub-floor reasoning as (d)
  → batch-aggregate. **Borderline / within noise:** across repeated runs the
  bootstrap CI straddled 1.0 in the majority, and when it cleared 1.0 the point
  estimate was only ~1.01–1.12×. The conservative honest verdict is no measurable
  impact — g++ `-O3 -march=native` already auto-vectorizes the scalar loop, so
  hand-written NEON intrinsics add nothing reliable on top. (e) is the designated
  cut-lever (drops before (f) if Day 5 slips); this null result is part of why.
- **(f)** **The signature Disruptor result (core, never cut).** A producer and a
  consumer thread are both busy, each spinning until it has transferred K = 2M
  items through a 1024-slot ring, pinned to separate cores; the whole transfer is
  timed (spawn→join) and per-item = total / K, batch-aggregate over R = 30
  transfers, bootstrap on the totals. Cache **off** = a cross-core acquire-load
  of the other side's sequence on every push/pop (~43 ns/item); cache **on** =
  that load paid only on a cache miss (~3 ns/item). **~13.7× (CI 13.4–14.1),
  stable across runs** (the pinned figure; unpinned runs measured higher,
  ~15–17×, but are less reproducible). Single source:
  `SPSCRingBuffer<T, N, UseCachedPosition>` (`include/spsc_ring.hpp`), default
  `true` = production; the bench instantiates both. The cache-off path is still
  fully correct (just slower), so the default-true engine path keeps its TSAN
  ordering-oracle coverage.
- Equivalence is CI-gated separately in `src/test.cpp`
  (`TechniqueB.MaskAndModuloAgreeAcrossWraps`,
  `TechniqueC.HintedAndUnhintedAgreeOnMixedStream`,
  `TechniqueD.PrefetchedAndPlainScanAgree`, `TechniqueE.NeonAndScalarDepthCountAgree`,
  `TechniqueF.NoCacheRingIsLosslessAndFifo`,
  `TechniqueA.PaddingPolicySeparatesLinesAtCacheline`): each optimization changes
  speed, never the answer.

## Tick-to-book tail latency under paced load (T33–T36)

End-to-end hot-path latency distribution — the "what's your p99, and at what
offered load?" answer. Driver: `./build/hft_bench_latency` (regenerates
everything quoted below; nothing hand-edited).

### Methodology

- **Span ("tick-to-book").** From each event's *intended* send time on the
  producer thread (T1) to book-apply completion on the LOB-owner thread (T2).
  The cold path (T3) is excluded by design: the log ring carries rare messages
  (gaps/dups/stats/summary), not one per event, and per-event logging would
  swamp the 4096-slot log ring and distort the system under measurement.
- **Pacing + intended-send-time stamping (the coordinated-omission fix).** The
  producer targets a fixed offered rate; event *i*'s intended send tick is
  `start + i·cntfrq/rate`. The producer waits until that instant before
  pushing, and the stamp records the *intended* time, never the actual push
  time — so a producer that falls behind schedule accrues the backlog into
  every affected event's measured latency instead of silently omitting it.
- **Cross-core clock validity.** T1 stamps, T2 subtracts; that is valid because
  `cntvct_el0` is architecturally synchronized across cores.
- **Two-stage calibration; ladder rates derived, not asserted.** Stage (a):
  free-run passes (recording off) measure the uninstrumented pipeline's max
  throughput. Stage (b): saturation passes — recording ON, paced at an
  unattainable rate (2× free-run max) so the pipeline free-runs with the full
  measurement probe in place — measure the max sustainable throughput of the
  system *actually being measured*. The ladder offers ~25/50/80% of stage (b).
  Keying the ladder off stage (a) would be a trap: the per-event `isb` +
  counter reads are not free, and the upper rungs would quietly run beyond the
  instrumented pipeline's capacity — which the CO-aware stamps then correctly
  report as a linearly diverging backlog (observed: ms-scale medians), not
  steady-state latency. The (a)/(b) gap is the disclosed probe effect.
  Throughput passes use the engine's self-reported pipeline window (first
  spawn → last join, in raw ticks) rather than wall time around the whole
  call: the run's epilogue finalizes the recorder (a 4M-sample sort), and
  charging that to the pipeline understated the saturated max by ~30% when
  first tried. Both traps were caught by the numbers themselves — the
  CO-aware stamps flagged the first, the backlog arithmetic the second.
- **Recording.** T2 records `read_virtual_count() − send_tick` after each book
  apply into a pre-sized Percentile Recorder by indexed assignment — no
  allocation, no `push_back` on the hot path. Finalization (sort, ticks→ns,
  percentiles) runs on the main thread after join.
- **Why no per-hop percentiles.** The book apply alone measured ~14 ns/op
  (T12) — far below the 208 ns resolution floor (5× the 41.67 ns tick), so
  per-hop percentiles would be quantization noise dressed as data. Only the
  end-to-end span is reported, and every sample is tick-quantized (a multiple
  of ~41.67 ns). Medians at these loads sit *below* the floor and are reported
  as "≤ a few ticks", not as resolved values.
- **Determinism boundary.** The event *stream* is deterministic per seed
  (seed=42), same as the rest of the repo; the recorded *timings* are physical
  and vary run to run. Both halves of that split are intentional.
- **Invariant gate.** The driver hard-fails (no table) unless every run is
  lossless end to end: emitted == received == N, zero gaps, zero dups, and
  sample count == events processed. The numbers below are from runs where all
  of that held.

### Results (2026-07-10, canonical run of `./build/hft_bench_latency`)

Calibration (4,000,000 events/pass, best of 3):

| Stage | Throughput |
|---|---|
| Free-run max (uninstrumented) | 60,563,735 events/s |
| Max sustainable, recording on (ladder base) | 24,542,977 events/s |
| Disclosed probe effect (`isb` + counter read per event, both threads) | 41% of free-run throughput retained |

Tick-to-book latency by offered load:

| Offered load | Rate (events/s) | Samples | p50 (ns) | p99 (ns) | p99.9 (ns) | max (ns) |
|---|---|---|---|---|---|---|
| 25% | 6,135,744 | 4,000,000 | 83 | 33,292 | 57,792 | 321,833 |
| 50% | 12,271,488 | 4,000,000 | 83 | 37,292 | 62,542 | 103,042 |
| 80% | 19,634,381 | 4,000,000 | 125 | 186,708 | 322,375 | 362,417 |

Shape (the only claims made from this table):

- **The median never sees the load** — p50 is ~2–3 ticks (83–125 ns) at every
  rung, below the 208 ns resolution floor, so read it as "unresolvably small:
  the consumer keeps up and queueing never reaches the median", not as a
  precise value.
- **p99 rises monotonically with offered load in every observed run**
  (33.3 → 37.3 → 186.7 µs across 25/50/80% here) — load shows up in the tail
  first, exactly as queueing theory predicts.
- **The 80% rung sits near the queueing knee, and behaves like it.** Its tail
  is dominated by how long backlog from an environment hiccup takes to drain:
  across repeated runs its p99.9 ranged from ~0.3 ms (typical) to ~5.6 ms
  (one run that caught a multi-ms vCPU stall, which also lifted that run's
  p50 to ~0.6 ms). Reported as observed range, not averaged away.
- **max is order-of-magnitude only** — a single UTM vCPU scheduling hiccup
  sets it, at any rung.
- Tail-to-median ratios are in the hundreds — large because the median is
  unresolvably small, not because the tail is unusually fat; both facts are
  stated rather than netted into a flattering ratio.
- Environment: UTM Ubuntu 26.04 arm64 VM on Apple M4, g++ 15.2.0, `-O3
  -march=native`. Nanosecond values are VM-physical, not bare-metal claims.

---

_The sections below predate the virtual-counter harness; each uses Google Benchmark wall-clock or fuzz wall-clock as labeled in its own environment line._

## T12 — Hot-path no-alloc inspection (2026-06-12)

Inspected `add_order` / `cancel_order` and every helper they call:

| Component | Hot-path calls | Allocation behavior |
|---|---|---|
| `OrderPool` | `acquire`, `release` | Intrusive free-list pointer ops. Sole `new[]` is in the constructor. |
| `OrderIndex` | `insert`, `find`, `erase` | Flat slot array probing; sole `new[]` in constructor; no rehash path exists. `find` returns `std::optional<OrderNode*>` (value type, stack). |
| `PriceLevel` | `push_back`, `remove` | Intrusive doubly-linked list surgery on pool-owned nodes. No containers. |
| `LimitOrderBook` | mirrors + caches | Plain `int32_t` array stores and int compares. |

Findings: **zero heap allocation, zero `std::string`, zero growable containers
on the hot path.** Every `new` in the codebase runs at construction time.
Crossing rejection (T11) runs *before* `pool_.acquire`, so even rejected ops
touch nothing.

## T12 — 1M-op wall-clock + 100M extrapolation (2026-06-12)

- Workload: `BM_LobAddCancelChurn` in `src/bench.cpp` — deterministic
  xorshift32-driven steady-state churn (~50/50 add/cancel, live count
  1024–60000, bids [100,499] / asks [524,923] so nothing crosses or bounces).
  Exercises pool + index + level + mirror + cache on every op.
- Environment: UTM Ubuntu 26.04 arm64 VM on Apple M4, g++ 15.2.0, `-O3
  -march=native`, Google Benchmark v1.8.3, 3 repetitions × 1M iterations.
  VM wall clock; treat as planning data, not a latency claim.

| Metric | Value |
|---|---|
| per-op wall time (mean of 3 reps) | 14.1 ns (reps: 15.1 / 14.5 / 12.8; stddev 1.16 ns, cv 8.2%) |
| throughput (mean) | ~77 M ops/s |
| 1M ops | ~14 ms |
| **100M ops (extrapolated)** | **~1.4 s** |

### Ladder decision (binding for T24/T29)

Pre-committed rule: ≤ 8 h → 100M; > 8 h → 50M; > 16 h → 25M.
Extrapolated book time is ~1.4 s — even with fuzz-oracle overhead of 100×
on top, a 100M-op run stays in minutes. **Decision: 100M iterations.**
T24 and T29 consume this; they do not re-decide it.

## T21 — TSAN build + 10M-op fuzz gate (2026-06-13)

The concurrency-correctness gate (M3). TSAN build, full test suite under TSAN,
plus the 10M-op fuzz soak. Run-and-report only; no memory-ordering edits.

| Field | Value |
|---|---|
| TSAN build | clean (no warnings from project TUs) |
| `hft_test` under TSAN | **74/74 PASSED** (45 at the T21 snapshot; T26 added the technique/harness equivalence tests, run in both Release and TSAN, so the count is now 74. Includes `SpscRing.MtRoundTripFifo`, the 2-thread ordering oracle.) |
| 10M-op fuzz gate | **CLEAN**, exit 0 |
| op mix | adds=4,875,407 cancels=4,873,740 dup_rejects=125,144 unknown_rejects=125,697 crossing_rejects=0 |
| **measured wall-clock (10M, standalone)** | **7.56 s** |
| max RSS | 42.6 MB (TSAN shadow-memory overhead; book itself is alloc-free) |
| environment | UTM Ubuntu 26.04 arm64 VM on Apple M4, g++ 15.2.0, `-fsanitize=thread` |

Note: the 10M fuzz is single-threaded → no race coverage from it; it is a
correctness soak on the instrumented build. The race proof is the 2-thread
`SpscRing.MtRoundTripFifo` test in the same TSAN binary. No races, no invariant
violations → no builder escalation needed.

## T24 — 100M-op deterministic fuzz run (2026-06-13)

The pre-committed 100M-op run (binding ladder decision above), default
adversarial mix, non-TSAN Release — the canonical clean soak; T29 verifies
the clean exit from the log.

| Field | Value |
|---|---|
| seed | 42 (fixed) |
| iterations | 100,000,000 |
| result | **CLEAN** (every invariant held; crossing_rejects=0) |
| op mix | adds=48,748,643 cancels=48,748,579 dup_rejects=1,251,365 unknown_rejects=1,251,343 |
| **measured wall-clock** | **16.82 s** (vs ~1.4 s book-only extrapolation → ~12× fuzz-oracle overhead) |
| max RSS | 10.2 MB (no per-op allocation) |
| environment | UTM Ubuntu 26.04 arm64 VM on Apple M4, g++ 15.2.0, Release |
| log | `fuzz_100m.log` on the build VM (`~/hft-engine-mvp/`); `fuzz_100m.time` has the full `time -v` |

Note: the realized overhead over book-only was ~12×, not the 100× hedge —
the amortized full-sweep cadence (T19) keeps audit cost a small constant
fraction at scale.
