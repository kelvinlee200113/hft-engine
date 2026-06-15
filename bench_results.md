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

_Populated by T26 (six-technique benchmarks). Each row declares its timing mode and either a CI-passing speedup (with CI bounds shown) or the "no measurable impact" wording — never a bare number._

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
| `hft_test` under TSAN | **45/45 PASSED** (extra suite vs Release = `SpscRing.MtRoundTripFifo`, the 2-thread ordering oracle) |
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
adversarial mix, non-TSAN Release. This is the run the resume claim
("100M-op deterministic fuzz run, clean under TSAN-validated invariants")
maps to; T29 verifies the clean exit from the log.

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
