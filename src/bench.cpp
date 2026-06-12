// hft-engine-mvp — Google Benchmark entry point.
//
// BM_Noop (T06) proves the target links. BM_LobAddCancelChurn (T12) is the
// wall-clock extrapolation workload; the real relative benchmarks (T25/T26)
// will use the virtual-counter harness, not this.
#include <benchmark/benchmark.h>

#include <cstdint>
#include <memory>
#include <vector>

#include "limit_order_book.hpp"

static void BM_Noop(benchmark::State& state) {
    for (auto _ : state) {
        (void)_;
        benchmark::DoNotOptimize(0);
    }
}
BENCHMARK(BM_Noop);

// Deterministic, allocation-free PRNG for the driver (same family the T18
// fuzzer will use). Not for statistics -- just cheap op-mix decisions.
static inline std::uint32_t xorshift32(std::uint32_t& s) {
    s ^= s << 13;
    s ^= s >> 17;
    s ^= s << 5;
    return s;
}

// T12: steady-state add/cancel churn through the whole hot path (pool +
// index + level + mirror + cache). Bids land in [100,499], asks in
// [524,923]: the spread never closes, so no op exits early through the
// crossing reject -- every add pays full price. Live ids sit in a
// preallocated FIFO ring; cancels always hit. Live count rides between
// 1024 and 60000 (< POOL_CAPACITY), so adds never bounce either.
static void BM_LobAddCancelChurn(benchmark::State& state) {
    auto book = std::make_unique<LimitOrderBook>();  // ~3.3 MB: heap, not stack
    book->warmup();
    std::vector<OrderId> live(POOL_CAPACITY);  // driver FIFO, sized once
    std::size_t   head = 0, tail = 0, count = 0;
    std::uint32_t rng     = 0x9E3779B9u;
    OrderId       next_id = 1;
    for (auto _ : state) {
        (void)_;
        const std::uint32_t r = xorshift32(rng);
        const bool do_add = (count < 1024) || (count < 60000 && (r & 1u));
        bool ok;
        if (do_add) {
            const Side side  = (r & 2u) ? Side::Bid : Side::Ask;
            const int  price = (side == Side::Bid)
                                   ? 100 + static_cast<int>((r >> 8) % 400u)
                                   : 524 + static_cast<int>((r >> 8) % 400u);
            const auto qty = 1 + static_cast<std::int32_t>((r >> 20) % 1000u);
            ok = book->add_order(side, price, qty, next_id);
            live[tail] = next_id;
            tail       = (tail + 1) % POOL_CAPACITY;
            ++count;
            ++next_id;
        } else {
            const OrderId victim = live[head];
            head = (head + 1) % POOL_CAPACITY;
            --count;
            ok = book->cancel_order(victim);
        }
        benchmark::DoNotOptimize(ok);
    }
    state.SetItemsProcessed(state.iterations());
}
// 1M ops exactly, per the T12 protocol (extrapolation = measured rate x 100M).
BENCHMARK(BM_LobAddCancelChurn)->Iterations(1'000'000);

BENCHMARK_MAIN();
