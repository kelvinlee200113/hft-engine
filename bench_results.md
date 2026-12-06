# Benchmark results — hft-engine-mvp

> **Historical results.** The tables below predate the September 2026 fixes to
> book-failure accounting, simulator validity, prefetch bounds, and affinity
> validation. They are not validation or performance evidence for the repaired
> checkout. Keep their collection dates; record new runs separately.
> See [September 9 verification](docs/verification-2026-09-09.md) for the repaired
> source snapshot and separate Docker measurements.

Relative/throughput measurements only — this is a UTM VM; no absolute-latency
claims are made from it (see [README](README.md#results)).

## Measurement environment — virtual-counter harness

- Timer: ARM `cntvct_el0` virtual count register — a virtual *count* register, **not** a CPU cycle counter. Units are nanoseconds; raw ticks are converted via `ticks_to_ns`, never reported as cycles.
- `cntfrq_el0`: 24000000 Hz
- Timer period: 41.6667 ns/tick
- Resolution floor (5× period): 208.333 ns — per-op latencies below this cannot be resolved per-op and are measured in batch-aggregate mode.
- Environment: UTM Ubuntu 26.04 arm64 VM on Apple M4. Relative speedups only; no absolute latency claims. The guest may report a different `cntfrq` than the host.

> Regenerate this block from live hardware: `./build/hft_bench_meta` (prints the header above to stdout; read from the registers, never invented).

### Methodology (timing modes + significance gate)

- **Timing modes.** `per-op` (median per-op latency ≥ the resolution floor): time each op, sort raw ticks, convert to ns, report min / median / p99 / stddev. `batch-aggregate` (median per-op below the floor): time a batch of K ops, per-op = `batch_ns / K`, repeat R ≥ 30 times, report mean per-op ns + run-to-run stddev (no per-op p99).
- **Significance gate.** A speedup is quoted only when **both** hold: (1) the baseline measured interval (whole batch in batch mode) is above the resolution floor, and (2) the bootstrap 95% CI for the baseline/optimized ratio excludes 1.0. A ratio of noisy means is not Gaussian, so the CI is built by nonparametric resampling, not σ-multiples. Otherwise the result is **"no measurable impact in this VM environment"** — a legitimate outcome, not a failure.

## Technique results — virtual-counter harness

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
Linux `pthread_setaffinity_np`). The historical driver did not check affinity
errors. The repaired driver aborts if a required pin fails; affinity does not
eliminate host scheduling noise inside a VM.

**Cache-line width (guest-vs-host disclosure).** (a) is measured at
`CACHELINE = 128` — the Apple M4 host effective L1 line. The Ubuntu arm64
guest's own probe reports 64; we pad to the **host** width, never the guest's
report, because the silicon executing the code is the host's. Padding to 64
would leave the counters straddling a single 128-B host line and false-share
anyway. `TechniqueA.PaddingPolicySeparatesLinesAtCacheline` asserts the aligned
layout actually separates the counters/slots by ≥ 128 B; if the host width
were ever re-measured as something other than 128 B, the padding policy must be re-derived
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
  number is (a1); (a2) is reported with this caveat.
- **(b)** The `%N` baseline sources its modulus `n` through a `volatile` so the
  compiler cannot constant-fold `% 1024` into a mask and erase the difference
  under test; both variants then take the same runtime `n`, isolating divide vs
  bitwise-AND. Per-op latency (~0.3–0.6 ns) is far below the 208 ns resolution
  floor, so this is timed in **batch-aggregate** mode (K = 100 000 ops/batch,
  R = 50 batches); the bootstrap CI is computed on the per-batch totals, which
  clear the floor, and the ratio equals the per-op ratio. CI excludes 1.0 →
  quotable.
- **(c)** Hot/cold stream (~1 in 64 elements take the rare cold path). The hint
  only steers code layout, not the result. CI straddles 1.0, so the result
  is no measurable impact: the M4 branch predictor already handles a predictable
  branch, so `[[likely]]/[[unlikely]]` buys nothing measurable here. This is a
  legitimate outcome, not a failure.
- **(d)** Best-bid scan over the all-zero 1024-level dense mirror (worst case:
  full traversal, returns `NO_BID`). A single
  full scan measured ~160 ns — *below* the 208 ns floor (the M4 retires >1
  level/cycle), so per-op timing is not resolvable. Measured correction: switched
  to **batch-aggregate** (K = 1000 scans/batch), where the per-scan cost is
  ~95–112 ns and the batch totals clear the floor. **Borderline:** the prefetch
  ratio flips run-to-run between ~0.99 (no impact) and ~1.07–1.11× (CI clears
  1.0); it is not robustly significant, so the result is no
  measurable impact. A contiguous descending scan is already saturated by the
  hardware prefetcher, so `__builtin_prefetch` adds little beyond instruction
  overhead.
- **(e)** Book-depth count (levels with qty > 0) over a mixed 1024-level mirror,
  `vcgtq_s32` 4 lanes at a time vs a scalar loop. Same sub-floor reasoning as (d)
  → batch-aggregate. **Borderline / within noise:** across repeated runs the
  bootstrap CI straddled 1.0 in the majority, and when it cleared 1.0 the point
  estimate was only ~1.01–1.12×. The result is no measurable
  impact — g++ `-O3 -march=native` already auto-vectorizes the scalar loop, so
  hand-written NEON intrinsics add nothing reliable on top.
- **(f)** A producer and a
  consumer thread are both busy, each spinning until it has transferred K = 2M
  items through a 1024-slot ring, pinned to separate cores; the whole transfer is
  timed (spawn→join) and per-item = total / K, batch-aggregate over R = 30
  transfers, bootstrap on the totals. Cache **off** = a cross-core acquire-load
  of the other side's sequence on every push/pop (~43 ns/item); cache **on** =
  that load paid only on apparent full/empty (~3 ns/item). **~13.7× (CI 13.4–14.1),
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

## Tick-to-book tail latency under paced load

End-to-end hot-path latency distribution at specified offered loads.
Driver: `./build.sh latency` on the Linux benchmark VM emits the calibration
and latency tables quoted below.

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
  five free-run passes (recording off) measure the uninstrumented pipeline's median
  throughput. Stage (b): saturation passes — recording ON, paced at an
  unattainable rate (2× the free-run median) so the pipeline free-runs with the full
  measurement probe in place — measure the median sustained throughput of the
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
 — far below the 208 ns resolution floor (5× the 41.67 ns tick), so
  per-hop percentiles would be quantization noise dressed as data. Only the
  end-to-end span is reported, and every sample is tick-quantized (a multiple
  of ~41.67 ns). Medians at these loads sit *below* the floor and are reported
  as "≤ a few ticks", not as resolved values.
- **Determinism boundary.** The event *stream* is deterministic per seed
  (seed=42), same as the rest of the repo; the recorded *timings* are physical
  and vary run to run. Both halves of that split are intentional.
- **Invariant gate.** The driver hard-fails (no table) unless every run is
  lossless end to end: emitted == received == applied == N, successful completion,
  no book rejection, zero gaps, zero dups, and
  sample count == events processed. This is the repaired driver's acceptance
  rule. Historical runs below checked receipt and sequence counts only; they
  did not establish the new applied-update invariant and must be remeasured.
- **Repeated latency runs.** Each percentile in the table is the median of three
  lossless 4,000,000-event runs at the same offered rate. This limits the influence
  of a single VM scheduling pause without presenting the VM as bare metal. `max`
  is the worst observed sample across all three runs, not a median.

### Results (2026-07-30, canonical run of `./build.sh latency`)

Calibration (4,000,000 events/pass, median of 5):

| Stage | Throughput |
|---|---|
| Free-run median (uninstrumented) | 55,788,913 events/s |
| Median sustained, recording on (ladder base) | 21,437,122 events/s |
| Disclosed probe effect (`isb` + counter read per event, both threads) | 38% of free-run throughput retained |

Tick-to-book latency by offered load:

| Offered load | Rate (events/s) | Runs | Samples/run | p50 (ns) | p99 (ns) | p99.9 (ns) | max (ns) |
|---|---:|---:|---:|---:|---:|---:|---:|
| 25% | 5,359,280 | 3 | 4,000,000 | 83 | 23,042 | 53,167 | 276,458 |
| 50% | 10,718,561 | 3 | 4,000,000 | 83 | 25,917 | 54,208 | 306,500 |
| 80% | 17,149,697 | 3 | 4,000,000 | 83 | 33,958 | 122,583 | 401,250 |

Shape (the only claims made from this table):

- **The median never sees the load** — p50 is 2 ticks (83 ns) at every
  rung, below the 208 ns resolution floor, so read it as "unresolvably small:
  the consumer keeps up and queueing never reaches the median", not as a
  precise value.
- **Median p99 rises with offered load** (23.0 → 25.9 → 34.0 µs across
  25/50/80%) — load shows up in the tail before it reaches the median.
- **VM scheduling still matters.** Repeating each rung and reporting the median
  reduces the effect of one scheduling pause, but p99.9 and max remain
  environment-specific diagnostics rather than portable latency claims.
- Tail-to-median ratios are in the hundreds — large because the median is
  unresolvably small, not because the tail is unusually fat; both facts are
  stated rather than netted into a flattering ratio.
- Environment: UTM Ubuntu 26.04 arm64 VM on Apple M4, g++ 15.2.0, `-O3
  -march=native`. Nanosecond values are VM-physical, not bare-metal claims.

---

_The sections below predate the virtual-counter harness; each uses Google Benchmark wall-clock or fuzz wall-clock as labeled in its own environment line._

## Hot-path no-allocation inspection (2026-06-12)

Inspected `add_order` / `cancel_order` and every helper they call:

| Component | Hot-path calls | Allocation behavior |
|---|---|---|
| `OrderPool` | `acquire`, `release` | Intrusive free-list pointer ops. Sole `new[]` is in the constructor. |
| `OrderIndex` | `insert`, `find`, `erase` | Flat slot array probing; sole `new[]` in constructor; no rehash path exists. `find` returns `std::optional<OrderNode*>` (value type, stack). |
| `PriceLevel` | `push_back`, `remove` | Intrusive doubly-linked list surgery on pool-owned nodes. No containers. |
| `LimitOrderBook` | mirrors + caches | Plain `int32_t` array stores and int compares. |

Findings: **zero heap allocation, zero `std::string`, zero growable containers
on the hot path.** Every `new` in the codebase runs at construction time.
Crossing rejection runs *before* `pool_.acquire`, so even rejected ops
touch nothing.

## 1M-operation wall-clock and 100M extrapolation (2026-06-12)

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

### Fuzz-run size

Pre-committed rule: ≤ 8 h → 100M; > 8 h → 50M; > 16 h → 25M.
Extrapolated book time is ~1.4 s — even with fuzz-oracle overhead of 100×
on top, a 100M-op run stays in minutes. **Decision: 100M iterations.**

## TSAN build and 10M-operation fuzz gate (2026-06-13)

The concurrency-correctness gate (M3). TSAN build, full test suite under TSAN,
plus the 10M-op fuzz soak. Run-and-report only; no memory-ordering edits.

| Field | Value |
|---|---|
| TSAN build | clean (no warnings from project TUs) |
| `hft_test` under TSAN | **74/74 PASSED** (45 at the snapshot; added the technique/harness equivalence tests, run in both Release and TSAN, so the count is now 74. Includes `SpscRing.MtRoundTripFifo`, the 2-thread ordering oracle.) |
| 10M-op fuzz gate | **CLEAN**, exit 0 |
| op mix | adds=4,875,407 cancels=4,873,740 dup_rejects=125,144 unknown_rejects=125,697 crossing_rejects=0 |
| **measured wall-clock (10M, standalone)** | **7.56 s** |
| max RSS | 42.6 MB (TSAN shadow-memory overhead; book itself is alloc-free) |
| environment | UTM Ubuntu 26.04 arm64 VM on Apple M4, g++ 15.2.0, `-fsanitize=thread` |

Note: the 10M fuzz is single-threaded → no race coverage from it; it is a
correctness soak on the instrumented build. The race-detection evidence comes from the 2-thread
`SpscRing.MtRoundTripFifo` test in the same TSAN binary. No races, no invariant
violations were reported in this run.

## 100M-operation deterministic fuzz run (2026-06-13)

The 100M-operation run used the default adversarial mix in a non-TSAN Release
build.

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
the amortized full-sweep cadence keeps audit cost a small constant
fraction at scale.

## OrderIndex vs `std::unordered_map` (December 2026, current revision)

These runs postdate the September 2026 fixes and use the current sources.
Raw results and experiment code: [docs/evidence/2026-12-orderindex](docs/evidence/2026-12-orderindex/README.md).

**Question.** `OrderIndex` (linear probing, splitmix64, backward-shift
deletion, at most half full) was built to avoid allocation on the hot path.
Is it also faster than `std::unordered_map`, when does it lose, and why?

### Environments

| Label | Machine | Notes |
|---|---|---|
| ARM VM | UTM Ubuntu arm64 VM on Apple M4 Pro | No hardware counters in the guest. |
| x86 | AWS `c7i-flex.large`, Intel Xeon 8488C | Shared machine, pinned to one CPU, no hardware counters. |

Compare ratios within one machine and one test. Absolute times differ by
machine, and the VM numbers are not latency claims.

### Method

- **Hash table only** (`hft_bench_index`). Each step is one cancel and one add,
  so the live count and the load stay fixed. Adds use new IDs; the cancel
  order is random or oldest-first. Varies table size (2K, 16K, 131K and 2M
  slots: 48 KB to 48 MB) and load (1–95%). Also find hit and find miss.
  Prefill and warm-up are untimed; 262,144 timed pairs; median of 7.
- **Full book** (`hft_bench_book`). The same events through three books that
  differ only in the ID lookup: `unordered_map` with buckets reserved,
  `OrderIndex`, and a direct array (index = order ID) as a near-free floor.
  The simulator stream fills the book with 1M untimed events, then 1M events
  are timed. Median of 15 fresh books. Every book must end in the same state.
- **Per-event tail** (`x86/p99.cpp`, x86 only). Each event is timed alone with
  the fenced time-stamp counter. The fences stop overlap, so values are higher
  than batch averages and include about 24 ns of timer cost. Seven rounds,
  variants interleaved; the result is the median of the seven per-round p99s.
- **Allocations** (`hft_alloc_test`). Global `operator new` (and `malloc` on
  glibc) are replaced with counting versions while the hot path runs.

### Results

**Full book, simulator stream** (ns per event, median of 15):

| ID lookup | ARM VM | x86 (two runs) |
|---|---:|---:|
| `std::unordered_map` | 26.5–26.8 | 60.9 / 60.9 |
| `OrderIndex` | 25.2–25.6 | 47.2 / 45.9 |
| Direct array (floor) | 8.8 | 18.8 / 18.8 |

`OrderIndex` is about 1.05× faster on the ARM VM and about 1.3× on x86. The
floor shows the lookup is about 60% of the book's time on x86.

**Per-event tail, x86** (ns, median of 7 rounds, range in brackets):

| ID lookup | p50 | p99 |
|---|---:|---:|
| `std::unordered_map` | 117 | 434 (341–580) |
| `OrderIndex` | 100 | 288 (228–398) |
| Direct array | 53 | 294 (265–461) |

`OrderIndex` had the lower p99 in 7 of 7 rounds (1.2–1.8×). The direct array
has about the same p99, so the ID lookup does not set the book's p99.

**Load** (hash table only, ARM VM, 131K slots, random cancels, ns per pair):

| Load | 1% | 10% | 25% | 45% | 50% | 70% | 80% | 90% | 95% |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| `OrderIndex` | 3.7 | 8.3 | 17.2 | 36.2 | 41.1 | 64.9 | 93.1 | 208.5 | 534.3 |
| `std::unordered_map` | 24.2 | 35.4 | 38.5 | 39.2 | 40.7 | 42.8 | 41.7 | 41.1 | 42.6 |

The lead shrinks as the table fills and reaches break-even near 50%, which
supports the half-full cap. The same sweep on x86 crosses at 50% exactly
(64.2 vs. 64.3 ns); at 70% `OrderIndex` is about 1.3× slower (99.8 vs. 77.4 ns). The first measurement (1,024 IDs in 131,072 slots,
0.8% load, macOS) showed about 6×; that result does not hold at the engine's
load of about 45%.

**Size** (hash table only, x86, random cancels, ns per pair, `OrderIndex` / `unordered_map`):

| Slots (table size) | 1% load | 45% load |
|---|---:|---:|
| 2K (48 KB) | 4.4 / 33.8 | 39.4 / 35.7 |
| 16K (384 KB) | 4.4 / 34.8 | 43.3 / 41.2 |
| 131K (3 MB, production) | 9.0 / 37.4 | 55.9 / 59.9 |
| 2M (48 MB) | 31.6 / 46.2 | 109 / 299 |

At 45% load the small tables tie; at 48 MB `OrderIndex` is about 2.7× faster.

**Worst case: oldest-first cancels.** On x86 with the production table,
`unordered_map` stays at 15–16 ns per pair from 1% to 95% load. At 45% load it is about 3.6× faster than `OrderIndex`
(15.8 vs. 57.4 ns). In the full book on the ARM VM: 10.1 vs. 22.8 ns.

**Hash function worst case.** IDs whose homes are consecutive (what an
identity hash does to consecutive IDs) make one long run: 65,676 ns per pair
at 45% load, against 39 ns with splitmix64 (ARM VM).

**Allocations.** Zero heap allocations over 1M simulator events, on every
rejection path, and on ring → sequence check → book → log. A reserved
`unordered_map` still allocates once per insert.

### Why it slows down as it fills

- **Not mainly cache.** The 48 KB table, which fits in L1, slows about 9×
  from 1% to 45% load (x86: 4.4 → 39.4 ns).
- **Not mainly extra slot checks.** At 45% load, a random and a repeated cancel
  order check about 6 slots per pair, but the repeated order is about 7× faster
  (x86, 131K slots: 44–46 vs. 6–7 ns).
- **Best explanation: branch misprediction** on the "stop probing here?"
  branch. Not proven: the branch-miss counter was not available on either
  machine.

### Variants tried (not shipped)

Full book, simulator stream, change against `OrderIndex` (negative = faster):

| Variant | ARM VM | x86 | Notes |
|---|---:|---:|---|
| Swiss-style SIMD group probing (16 tags per compare) | −42 to −43% | −36 to −39% | About 20–30% slower at 1% load. p99 307 (235–344) vs. 288: not better. Oldest-first, ARM VM: 22.8 → 11.7 ns. |
| Bigger table (2× slots) | −37% | −26 to −30% | 3 → 6 MB. p99 worse: 408 (341–477) vs. 288. |
| Robin Hood | −15% | −14 to −15% | |
| Search once per cancel | −1% | −3% | Within noise. |

`OrderIndex` stays the production table. The SIMD variant would replace it only
if a bare-metal x86 run shows all three: a faster average outside the noise, a
faster oldest-first case, and a p99 that is not worse.

### Not yet measured

- Branch-miss, cache-miss and TLB-miss counts per event (needs bare metal).
- Why `OrderIndex` has the lower p99. No allocation is a likely cause, not an
  isolated one.
- Which events form the slowest 1% (adds or cancels).
- Bursts of adds or cancels. The tests above hold the load fixed or follow the
  simulator stream.

### Rerun

```bash
cmake -B build -DCMAKE_BUILD_TYPE=Release -DCMAKE_CXX_COMPILER=g++
cmake --build build -j --target hft_bench_index hft_bench_book hft_alloc_test
./build/hft_alloc_test
./build/hft_bench_book
./build/hft_bench_index   # long: four sizes × nine loads
```
