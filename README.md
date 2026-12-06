# hft-engine

![C++20](https://img.shields.io/badge/C%2B%2B-20-blue.svg)
![Build](https://img.shields.io/badge/build-CMake-064F8C.svg)
![Tests](https://img.shields.io/badge/tests-GoogleTest-green.svg)

A C++20 event-processing engine for synthetic market data, with a three-thread
pipeline, two SPSC rings, a single-owner limit order book, and off-path logging.

There is no exchange connection or trade matching. The project is about the infrastructure:
memory ownership, concurrency, predictable allocation, testing, and measurement.

## Key results

Current-revision measurements. Each row names its machine; the evidence links hold the
raw output and method.

| Result | Value | Machine | Evidence |
|---|---|---|---|
| Order-book p99 latency, `OrderIndex` vs. a reserved `std::unordered_map` | **34% lower** (288 vs. 434 ns, median of 7 interleaved rounds; lower in 7 of 7) | Shared AWS x86 (`c7i-flex.large`), pinned | [p99 output](docs/evidence/2026-12-orderindex/x86/p99.txt), [method](bench_results.md) |
| SPSC transfer throughput, cached vs. uncached peer sequences | **15.3×** (95% CI 15.1–15.6) | Docker Linux ARM64 on Apple M4 Pro, 2 threads | [technique output](docs/evidence/2026-09-09/docker-techniques.md) |
| Engine throughput, latency recording off | **30.6M events/s** (median of 5 passes) | Docker Linux ARM64 on Apple M4 Pro | [latency output](docs/evidence/2026-09-09/docker-latency.md) |
| Deterministic fuzz, seed 42 | **100M operations**, every invariant held | macOS ARM64, GCC 15.2 | [verification record](docs/verification-2026-09-09.md) |
| ThreadSanitizer | 10M-iteration SPSC stress test and 10M-operation fuzz run, no warnings | Docker Linux ARM64, GCC 11.4 | [verification record](docs/verification-2026-09-09.md) |

The `OrderIndex` win depends on load and cancel order; see
[Order-ID lookup](#order-id-lookup-orderindex-vs-stdunordered_map-december-2026) for where it
loses. The historical tables further down predate the September 2026 correctness repairs and
are superseded by this table.

## Architecture

The simulator publishes events to the first SPSC ring. One thread owns and updates the
order book, then publishes log records to the second ring. The logger handles formatting
and I/O outside the hot path.

```
                  events ring                       log ring
 ┌──────────────────┐  (SPSC)  ┌──────────────────┐  (SPSC)  ┌──────────────────┐
 │  market-data sim │ ───────▶ │  order-book owner│ ───────▶ │  cold-path logger│
 │   (producer 1)   │          │ (consumer 1 /    │          │   (consumer 2)   │
 │                  │          │  producer 2)     │          │                  │
 └──────────────────┘          └──────────────────┘          └──────────────────┘
      thread A                      thread B                       thread C
```

| Component | What it does |
|-----------|--------------|
| **SPSC ring buffer** | Bounded lock-free queue using acquire/release publication, monotonic sequence counters, cache-line padding, and cached peer positions. |
| **Limit order book** | Fixed-capacity bid/ask levels, an open-addressed order index, and cached best prices. One thread owns all mutations. |
| **Market-data simulator** | Produces fixed-size synthetic add and cancel events. |
| **Sequence handling** | Supports deterministic event replay. Duplicate events are dropped, and a sequence gap stops the run. |
| **Cold-path logger** | Moves formatting and I/O off the book-update path. |
| **Fuzzer + benchmarks** | Deterministic fuzz/replay tests and focused microbenchmarks. |

The acquire/release argument and shutdown protocol are documented in
[memory-ordering notes](docs/memory-ordering.md).

### Order-book internals

Only the book-owner thread mutates the order book. Concurrency stops at the ring boundary,
so the book itself does not need locks.

```
 LimitOrderBook  (single-thread-owned)
 ┌───────────────────────────────────────────────────────────────────────┐
 │                                                                         │
 │   OrderPool                 OrderIndex                                   │
 │   ┌────────────────┐        ┌──────────────────────────┐                │
 │   │ OrderNode[]    │        │ open-addressed slot[]     │                │
 │   │ + free-list    │◀──────▶│ id → OrderNode*           │  custom probe; │
 │   │ (intrusive)    │  ptr   │ backward-shift delete     │  no std::      │
 │   └────────────────┘        │ (no tombstones)           │  unordered_map │
 │        ▲                     └──────────────────────────┘                │
 │        │ pool-owned nodes                                                │
 │        │                                                                 │
 │   PriceLevel arrays (fixed capacity)                                     │
 │   ┌──────────────────────────┐   ┌──────────────────────────┐           │
 │   │ bid levels [0..MAX]      │   │ ask levels [0..MAX]      │           │
 │   │ intrusive dbl-linked FIFO│   │ intrusive dbl-linked FIFO│           │
 │   └──────────────────────────┘   └──────────────────────────┘           │
 │                                                                         │
 │   Cached best bid/ask   ┌───────────────────────────────┐               │
 │   │ best_bid_ (NO_BID=-1)  best_ask_ (NO_ASK=MAX_LEVELS) │               │
 │   └───────────────────────────────┘                                     │
 │   scan_best(Side) revalidates the cache in fuzz/full-sweep              │
 │   (a validation + benchmark helper, not a hot-path call)                │
 └───────────────────────────────────────────────────────────────────────┘
```

`OrderPool` allocates nodes from a preallocated array and recycles them through an intrusive
free list. `OrderIndex` is an open-addressed ID-to-node map with backward-shift deletion.

Each price level is an intrusive FIFO of pool-owned nodes. Best bid and ask are cached.
`scan_best(Side)` recomputes them for validation and benchmarks; it is not used in the hot
path.

Rejected book updates stop the engine with a specific `BookUpdateResult`, event
sequence, and order ID. `events_received` includes the failed event;
`events_applied` counts only successful mutations. Later queued events are
abandoned after a failure. The simulator uses disjoint bid/ask price bands and
a bounded live-ID ledger so normal generated adds and cancels are applicable.

## Build & run

Build the project and run its main correctness checks:

```bash
git clone https://github.com/kelvinlee200113/hft-engine-mvp.git
cd hft-engine-mvp
./build.sh
```

This configures a Release build, compiles the binaries, runs the test suite and
smoke test, and finishes with a deterministic 100,000-operation fuzz run.
Successful completion prints `ALL GREEN`. Binaries are written to `build-gcc/`
when the script selects `g++-15`, or `build/` otherwise.

To exercise the three-thread pipeline and its failure handling directly after
building with `g++-15`:

```bash
./build-gcc/hft_test --gtest_filter='Engine.*'
```

Use `./build/hft_test` instead when the build directory is `build/`.
`hft_main` is only a queue smoke test; the engine is exercised by the test suite
and latency driver.

### Binaries

| Binary | What it does |
|--------|--------------|
| `hft_main` | Small SPSC smoke test. |
| `hft_test` | GoogleTest suite for the rings, book, engine, shutdown, and benchmark equivalence. |
| `hft_fuzz` | Deterministic order-book fuzz and replay harness. |
| `hft_bench` | Book add/cancel microbenchmarks. |
| `hft_bench_meta` | Virtual-counter metadata and timer checks. |
| `hft_bench_tech` | Isolated optimization comparisons. |
| `hft_bench_latency` | Free-run calibration and paced tick-to-book latency. |
| `hft_bench_index` | `OrderIndex` vs. `std::unordered_map`: table size × load × cancel order. |
| `hft_bench_book` | Whole book with three ID lookups: `unordered_map`, `OrderIndex`, direct array. |
| `hft_alloc_test` | Counts heap allocations on the hot path; expects zero. |

Current source hashes, Release/TSAN checks, and new Docker measurements are in
[the September 9 verification record](docs/verification-2026-09-09.md).
Historical benchmark notes live in `bench_results.md`.

### Dependencies

The project requires Git, CMake 3.20 or later, and GCC with C++20 support.
On macOS, `build.sh` uses
Homebrew's `g++-15`; on Linux, it uses `g++`. CMake fetches pinned versions of GoogleTest
1.14.0 and Google Benchmark 1.8.3 during the first configure, which requires network access.

### ThreadSanitizer gate

On Linux, ThreadSanitizer checks the concurrent tests for data races. It supports the memory-ordering
argument but does not replace it.

```bash
./build.sh tsan
```

The TSAN path runs the test suite with a 10-million-iteration SPSC stress test, followed
by a 10-million-operation fuzz run.

## Results

### Order-ID lookup: `OrderIndex` vs. `std::unordered_map` (December 2026)

Measured on the current revision. The same events run through the full book with
only the ID lookup changed, plus a hash-table-only sweep over size, load and cancel
order. Machines: a UTM arm64 VM on Apple M4 Pro, and a shared AWS x86 instance
(`c7i-flex.large`) without hardware counters. Ratios only.

| Finding | Result |
|---|---|
| Full book, simulator stream, about 45% load | About **1.3×** faster than `unordered_map` on x86 (1.05× on the ARM VM). |
| Per-event p99, x86 | About **1.5×** lower; lower in 7 of 7 rounds. |
| Share of book time in the lookup | About 60% on x86, from a near-free direct-array floor. |
| Load sweep | Lead shrinks as the table fills; break-even near 50%, which supports the half-full cap. |
| Worst case: oldest-first cancels | `unordered_map` is about **3.6×** faster. |
| Hot-path heap allocations | **Zero** over 1M simulator events. |

The slowdown as the table fills is not mainly cache (an L1-sized table slows about
9×) and not mainly extra slot checks (a repeated cancel order with the same checks is
about 7× faster). Branch misprediction is the best explanation; it is not proven,
because neither machine exposed the branch-miss counter. A Swiss-style SIMD variant
was 36–43% faster on average and fixed most of the worst case on ARM, but its x86 p99
was not better, so it is not shipped. Method, full tables and raw data are in
`bench_results.md`.

### Historical results

> **Superseded.** Historical measurements below predate the September 2026 correctness
> repairs. The simulator and book-failure accounting changed, and the prefetch bounds
> were repaired. Current numbers are in [Key results](#key-results) and the
> [September 9 verification record](docs/verification-2026-09-09.md). These tables
> are retained as historical evidence, not current-revision performance claims.


Six relative microbenchmarks, each isolating one mechanical-sympathy technique. Each row
declares its **timing mode** and a speedup with bootstrap 95% CI (quoted only when the
baseline clears the timer's resolution floor and the CI for the ratio excludes 1.0). Source:
one variant per technique in `include/bench_techniques.hpp`, driver
`src/bench_techniques.cpp` (`hft_bench_tech`).

| Technique | Mode | Baseline (ns/op) | Optimized (ns/op) | Speedup (bootstrap 95% CI) |
|---|---|---|---|---|
| (a1) false sharing: packed → `alignas(128)` counters | batch-aggregate (2-thread) | 3.51 | 0.928 | **3.78× (CI 3.66–3.93)** |
| (a2) false sharing: packed 24 B → 128 B padded slots | batch-aggregate (2-thread) | 0.289 | 0.165 | **1.75× (CI 1.69–1.82)** (intermittent) |
| (b) ring wrap: `%N` → `&(N-1)` | batch-aggregate | 0.548 | 0.269 | **2.04× (CI 1.90–2.17)** |
| (c) branch hints: none → `[[likely]]/[[unlikely]]` | batch-aggregate | 0.299 | 0.285 | no measurable impact in this VM environment |
| (d) prefetch: none → `__builtin_prefetch` | batch-aggregate | 102 | 95 | no measurable impact in this VM environment (borderline) |
| (e) NEON: scalar → `vcgtq_s32` | batch-aggregate | 82 | 82 | no measurable impact in this VM environment (borderline) |
| (f) cached-position under contention: off → on | batch-aggregate (2-thread) | 42.7 | 3.11 | **13.7× (CI 13.4–14.1)** |

In this historical run, **(f)** measured caching the consumer/producer's last-known peer position,
which replaces a cross-core acquire-load on every push/pop with a refresh on apparent full/empty —
~13.7× under pinned contention. (c), (d), and (e) show no measurable impact — the M4 branch
predictor, hardware prefetcher, and `g++ -O3 -march=native` auto-vectorizer already capture
what those hand-techniques would add. Full methodology, per-technique notes, and
equivalence-test references are in `bench_results.md`.

### Historical tail latency (remeasurement pending)

End-to-end hot-path latency — intended send time on the producer thread → book-apply
complete on the book-owner thread — measured under paced load with
**coordinated-omission-aware timestamping**: each event is stamped with its *intended*
send time (`start + i/rate`), never its actual push time, so producer backlog counts
against latency instead of being silently omitted. Offered rates are 25/50/80% of the
median instrumented throughput measured by five calibration passes in the same driver run
(`./build.sh latency` on Linux ARM64 prints a new table for review).
The driver requires successful CPU affinity on CPUs 0/1/2 and accepts a run only
when every offered event was successfully applied exactly once. The historical
table below used a weaker received-event check.

| Throughput mode | Median rate |
|---|---:|
| Free-run pipeline, latency recording off | **55,788,913 events/s** |
| Instrumented pipeline, latency recording on | **21,437,122 events/s** |

Each latency percentile below is the median of three lossless runs at the same rate;
`max` is the worst observed sample across those runs.

| Offered load | Rate (events/s) | Runs | Samples/run | p50 (ns) | p99 (ns) | p99.9 (ns) | max (ns) |
|---|---:|---:|---:|---:|---:|---:|---:|
| 25% | 5,359,280 | 3 | 4,000,000 | 83 | 23,042 | 53,167 | 276,458 |
| 50% | 10,718,561 | 3 | 4,000,000 | 83 | 25,917 | 54,208 | 306,500 |
| 80% | 17,149,697 | 3 | 4,000,000 | 83 | 33,958 | 122,583 | 401,250 |

These are VM-physical numbers (UTM Ubuntu arm64 on Apple M4) — the claims made from them
are shape-based only. The median is flat at ~2–3 timer ticks at every load — below the
timer's 208 ns resolution floor, i.e. "unresolvably small: the consumer keeps up and
queueing never reaches the median" — while median p99 rises from 23 to 34 microseconds
across the load ladder. Individual runs remain sensitive to VM scheduling, so the tail
numbers describe this environment rather than bare-metal performance.
Per-hop percentiles are deliberately not quoted (the book apply alone is ~14 ns/op, far
below the floor). Methodology, calibration numbers, and the probe-effect disclosure —
the per-event measurement retains ~38% of free-run throughput, measured, not assumed —
are in `bench_results.md`.

**Why busy-spin instead of async/coroutines on the hot path?** The producer and book-owner
threads spin on their SPSC handoff to minimize wake-up latency. The cold logger is different:
it backs off with a 50-microsecond sleep when idle because it is not latency-critical. On
Linux, all three threads attempt best-effort CPU affinity; correctness does not depend on
pinning succeeding. Coroutines or an async runtime would be a better fit at a future
connection-heavy gateway edge, not in this fixed three-thread in-process pipeline.

## Status

| | |
|---|---|
| ✅ | SPSC ring — built, optimized, unit-tested, and exercised by 1P/1C stress tests |
| ✅ | CMake + GoogleTest / Google Benchmark toolchain |
| ✅ | Limit order book — add/cancel, cached best bid/ask, crossing rejection; zero heap allocation on the hot path |
| ✅ | Market-data simulator, cold-path logger, 3-thread engine with best-effort Linux CPU affinity |
| ✅ | Deterministic fuzzer + replay; relative technique benchmarks (table above) |
| | Tick-to-book measurement implemented; historical results await remeasurement after correctness repairs |

A **100M-operation non-TSAN deterministic fuzz run** completed clean
(every invariant held, `crossing_rejects=0`). A measured 1M-operation churn ran at
~14 ns/op on the build VM, extrapolating 100M book operations to ~1.4 seconds before
fuzz-oracle overhead. Separate TSAN runs exercise the concurrent pipeline and fuzzer at
lower iteration counts. Details are in `bench_results.md`.

## Scope

In scope: synthetic in-process event processing and deterministic replay.

Out of scope (deliberately, not "not yet"):

- no matching-engine semantics — `add_order` rejects crossing orders
- no real feed handler / exchange connectivity — market data is synthetic and in-process
- no production market-data recovery through retransmission, redundant feeds, or snapshots
- UDP, kernel bypass, RDMA
- AVX (the engine targets ARM/NEON), AVX-512
- an OMS / order-management layer

Built with `g++` (C++20).
