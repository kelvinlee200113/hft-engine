# hft-engine

![C++20](https://img.shields.io/badge/C%2B%2B-20-blue.svg)
![Build](https://img.shields.io/badge/build-CMake-064F8C.svg)
![Tests](https://img.shields.io/badge/tests-GoogleTest-green.svg)
![ThreadSanitizer](https://img.shields.io/badge/ThreadSanitizer-clean-brightgreen.svg)

A small, Disruptor-inspired trading engine I'm building to get hands-on with low-latency
C++20 — lock-free concurrency, cache-conscious data structures, and deterministic testing.
It runs entirely on synthetic, in-process market data; there's no real exchange
connectivity. The interesting part is the systems engineering, not the trading.

## Architecture

Three threads connected by two lock-free single-producer/single-consumer (SPSC) rings.
The market-data simulator publishes events into the first ring; the order-book owner is
the sole consumer of that ring and the sole producer into the log ring; the cold-path
logger drains the second ring and does all formatting/I/O off the hot path.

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
| **SPSC ring buffer** | Header-only bounded lock-free queue. Acquire/release publication, monotonic sequence counters, cache-line padding to kill false sharing, cached peer position to avoid a cross-core load per op. |
| **Limit order book** | Single-thread-owned. Fixed-capacity bid/ask levels, an open-addressed order index with backward-shift deletion, cached best bid/ask. No matching — crossing orders are rejected. |
| **Market-data simulator** | Generates fixed-size synthetic events into the events ring. |
| **Sequence handling** | Supports deterministic event replay. Duplicate events are dropped, and a sequence gap stops the run. |
| **Cold-path logger** | Hands fixed-size log records off the hot path; formatting happens on its own thread. |
| **Fuzzer + benchmarks** | Seeded, deterministic fuzzing with replay, plus relative microbenchmarks. |

### Order-book internals

The book is single-threaded by design — all concurrency lives at the ring boundaries — so
its internals are free to be tightly coupled for cache locality:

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

`OrderPool` hands out `OrderNode`s from a preallocated array via an intrusive free-list.
`OrderIndex` is a custom open-addressed map (no `std::unordered_map`, no `std::hash`) using
Knuth backward-shift deletion so clusters stay contiguous and every lookup terminates.
`PriceLevel`s are intrusive doubly-linked FIFOs over pool-owned nodes. `best_bid_`/`best_ask_`
are cached; `scan_best(Side)` is a validation/benchmark helper that rebuilds the answer from
the level arrays — it is **not** on the production hot path.

## Build & run

Fresh clone → one `cmake` configure → one build. No system packages required (see
Dependencies):

```bash
cmake -B build -DCMAKE_BUILD_TYPE=Release -DCMAKE_CXX_COMPILER=g++
cmake --build build -j
```

This produces four binaries:

| Binary | What it does |
|--------|--------------|
| `./build/hft_main`  | Single-thread SPSC ring self-test (push-till-full / pop-till-empty FIFO check) — the smallest smoke test. |
| `./build/hft_test`  | GoogleTest suite — book invariants, ring memory-ordering oracle, the 3-thread `Engine` pipeline, and technique-equivalence tests. |
| `./build/hft_bench` | Google Benchmark microbenchmarks (e.g. book add/cancel churn). |
| `./build/hft_fuzz`  | Seeded, deterministic fuzz / replay harness for the order book. |

Three additional benchmark drivers back the results tables below: `./build/hft_bench_meta`
(prints the live virtual-counter timer header from the hardware registers),
`./build/hft_bench_tech` (the six relative technique benchmarks), and
`./build/hft_bench_latency` (free-run calibration + the paced tail-latency ladder).
Regenerate the numbers in `bench_results.md` from these binaries; they are never hand-edited.

Or the one-liner helper: `bash b.sh` for the fast loop, `bash b.sh tsan` to add the
ThreadSanitizer gate.

### Dependencies

GoogleTest and Google Benchmark are fetched and pinned by CMake
(`FetchContent`, `googletest v1.14.0` / `benchmark v1.8.3`), so a fresh clone builds with
no system packages — CMake downloads and compiles them into `build/`. The first configure
needs the network and is slower; every build after is cached.

### ThreadSanitizer gate

TSAN is the correctness oracle for the ring's memory ordering — functional asserts can't
catch a missing acquire/release, but TSAN can:

```bash
cmake -B build-tsan -DENABLE_TSAN=ON -DCMAKE_CXX_COMPILER=g++
cmake --build build-tsan -j
./build-tsan/hft_test                          # ordering gate (1M MT stress)
SPSC_MT_ITERS=10000000 ./build-tsan/hft_test   # heavy 10M gate
./build-tsan/hft_fuzz --iters=10000000         # 10M fuzz gate
```

## Results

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

The headline result is **(f)**: caching the consumer/producer's last-known peer position
turns a cross-core acquire-load on every push/pop into a load paid only on a cache miss —
~13.7× under pinned contention. (c), (d), and (e) show no measurable impact — the M4 branch
predictor, hardware prefetcher, and `g++ -O3 -march=native` auto-vectorizer already capture
what those hand-techniques would add. Full methodology, per-technique notes, and
equivalence-test references are in `bench_results.md`.

### Tail latency (tick-to-book, paced load)

End-to-end hot-path latency — intended send time on the producer thread → book-apply
complete on the book-owner thread — measured under paced load with
**coordinated-omission-aware timestamping**: each event is stamped with its *intended*
send time (`start + i/rate`), never its actual push time, so producer backlog counts
against latency instead of being silently omitted. Offered rates are 25/50/80% of a max
sustainable throughput measured by a calibration pass in the same driver run
(`./build/hft_bench_latency`, which regenerates this table).

| Offered load | Rate (events/s) | Samples | p50 (ns) | p99 (ns) | p99.9 (ns) | max (ns) |
|---|---|---|---|---|---|---|
| 25% | 6,135,744 | 4,000,000 | 83 | 33,292 | 57,792 | 321,833 |
| 50% | 12,271,488 | 4,000,000 | 83 | 37,292 | 62,542 | 103,042 |
| 80% | 19,634,381 | 4,000,000 | 125 | 186,708 | 322,375 | 362,417 |

These are VM-physical numbers (UTM Ubuntu arm64 on Apple M4) — the claims made from them
are shape-based only. The median is flat at ~2–3 timer ticks at every load — below the
timer's 208 ns resolution floor, i.e. "unresolvably small: the consumer keeps up and
queueing never reaches the median" — while p99 rises monotonically with offered load in
every observed run: load shows up in the tail first. The 80% rung sits near the queueing
knee, so its tail is set by how long a VM scheduling hiccup takes to drain and varies
run to run (p99.9 observed from ~0.3 ms to ~5.6 ms); max is order-of-magnitude only.
Per-hop percentiles are deliberately not quoted (the book apply alone is ~14 ns/op, far
below the floor). Methodology, calibration numbers, and the probe-effect disclosure —
the per-event measurement costs ~59% of free-run throughput, measured, not assumed —
are in `bench_results.md`.

**Why busy-spin threads and not async/coroutines?** The hot path is three pinned threads
that spin on lock-free rings — a deliberate scope decision, not a gap. This pipeline has
exactly two hand-offs, each strictly single-producer/single-consumer, and the goal is
minimum, predictable per-event latency: busy-spinning on a ring keeps the consumer's next
datum one cache-line handoff away, with no scheduler, no suspension point, and no frame
allocation on the path. Coroutines (or an async runtime) earn their keep in the opposite
regime — many concurrent, mostly-idle connections where occupying a core per connection is
wasteful and microseconds of wake-up latency are acceptable. In a fuller system that is
the order-entry/gateway edge (thousands of latency-tolerant sessions multiplexed onto few
threads), which would feed this engine's rings from outside; it is not the tick-to-book
path itself.

## Status

| | |
|---|---|
| ✅ | SPSC ring — built, optimized, unit + 1P/1C stress tests, ThreadSanitizer-clean |
| ✅ | CMake + GoogleTest / Google Benchmark toolchain |
| ✅ | Limit order book — add/cancel, cached best bid/ask, crossing rejection; zero heap allocation on the hot path |
| ✅ | Market-data simulator, cold-path logger, 3-thread engine with CPU pinning |
| ✅ | Deterministic fuzzer + replay; relative technique benchmarks (table above) |
| ✅ | Tick-to-book tail latency under paced load, coordinated-omission-aware (table above) |

A **100M-op deterministic fuzz run** completed clean under TSAN-validated invariants
(every invariant held, `crossing_rejects=0`). The 100M count was
fixed by a pre-committed wall-clock ladder: a measured 1M-op churn ran at ~14 ns/op on the
build VM, extrapolating 100M ops to ~1.4 s book-only — far under the 8-hour ladder threshold
(details in `bench_results.md`).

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
