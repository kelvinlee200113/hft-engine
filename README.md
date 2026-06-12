# hft-engine-mvp

![C++20](https://img.shields.io/badge/C%2B%2B-20-blue.svg)
![Build](https://img.shields.io/badge/build-CMake-064F8C.svg)
![Tests](https://img.shields.io/badge/tests-GoogleTest-green.svg)
![ThreadSanitizer](https://img.shields.io/badge/ThreadSanitizer-clean-brightgreen.svg)

A small, Disruptor-inspired trading engine I'm building to get hands-on with low-latency
C++20 — lock-free concurrency, cache-conscious data structures, and deterministic testing.
It runs entirely on synthetic, in-process market data; there's no real exchange
connectivity. The interesting part is the systems engineering, not the trading.

## Architecture

Three threads connected by lock-free single-producer/single-consumer (SPSC) rings:

```
 ┌──────────────────┐   ring   ┌──────────────────┐   ring   ┌──────────────────┐
 │  market-data sim │ ───────▶ │  order-book owner│ ───────▶ │  cold-path logger│
 └──────────────────┘          └──────────────────┘          └──────────────────┘
```

| Component | What it does |
|-----------|--------------|
| **SPSC ring buffer** | Header-only bounded lock-free queue. Acquire/release publication, monotonic sequence counters, cache-line padding to kill false sharing. |
| **Limit order book** | Single-thread-owned. Fixed-capacity bid/ask levels, an open-addressed order index with backward-shift deletion, cached best bid/ask. No matching — crossing orders are rejected. |
| **Market-data simulator** | Generates fixed-size synthetic events into the ring. |
| **Cold-path logger** | Hands fixed-size log records off the hot path; formatting happens on its own thread. |
| **Fuzzer + benchmarks** | Seeded, deterministic fuzzing with replay, plus relative microbenchmarks. |

## Status

| | |
|---|---|
| ✅ | SPSC ring — built, optimized, unit + 1P/1C stress tests, ThreadSanitizer-clean |
| ✅ | CMake + GoogleTest / Google Benchmark toolchain |
| ✅ | Limit order book — add/cancel, cached best bid/ask, crossing rejection; zero heap allocation on the hot path (inspection note in `bench_results.md`) |
| 🔜 | Simulator, logger, fuzzer, benchmarks |

The deterministic fuzz run length is **100M operations**, chosen by a pre-committed
wall-clock ladder: a measured 1M-op add/cancel churn ran at ~14 ns/op on the build VM,
extrapolating 100M ops to seconds-to-minutes, far under the 8-hour ladder threshold
(details in `bench_results.md`).

## Build

```bash
cmake -B build -DCMAKE_BUILD_TYPE=Release -DCMAKE_CXX_COMPILER=g++
cmake --build build -j
./build/hft_test     # GoogleTest suite
./build/hft_bench    # microbenchmarks
./build/hft_fuzz     # fuzz / replay harness
```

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

## Scope & honesty

This is a learning sandbox, and the framing stays deliberately honest:

- **"Disruptor-inspired"** = the ring-buffer publication pattern (preallocated slots,
  sequence counters, acquire/release) — not full LMAX Disruptor semantics.
- Market data is **synthetic and in-process**, not a real feed.
- Benchmarks are **relative** comparisons within a single machine run, environment
  disclosed — no absolute latency claims.

Built with `g++` (C++20).
