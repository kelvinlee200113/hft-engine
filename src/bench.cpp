// hft-engine-mvp — Google Benchmark entry point.
//
// T06 stub: one no-op benchmark proves the Benchmark target links and runs.
// Real relative benchmarks (scan_best, percentile recorder) land on Day 5.
#include <benchmark/benchmark.h>

static void BM_Noop(benchmark::State& state) {
    for (auto _ : state) {
        (void)_;
        benchmark::DoNotOptimize(0);
    }
}
BENCHMARK(BM_Noop);

BENCHMARK_MAIN();
