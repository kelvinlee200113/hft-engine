// Whole-book add/cancel cost with three interchangeable id lookups. CMake
// compiles this file once per BOOK_VARIANT; the macros below rename the book
// and swap its index type, so limit_order_book.hpp itself is unchanged.
//   1 = std::unordered_map   2 = OrderIndex (production)   3 = direct array
#include <benchmark/benchmark.h>

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <random>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "order_index.hpp"
#include "order_pool.hpp"

#if BOOK_VARIANT == 1
template <std::size_t>
class MapIndex {
public:
    MapIndex() { map_.reserve(POOL_CAPACITY); }
    bool insert(OrderId id, OrderHandle h) { return map_.emplace(id, h).second; }
    std::optional<OrderHandle> find(OrderId id) const {
        const auto it = map_.find(id);
        if (it == map_.end()) return std::nullopt;
        return it->second;
    }
    bool        erase(OrderId id) { return map_.erase(id) == 1; }
    std::size_t active_count() const { return map_.size(); }
    std::size_t max_probe_length() const { return 0; }
    std::size_t probe_length(OrderId) const { return 0; }
    template <class Fn>
    bool for_each_live(Fn&& fn) const {
        for (const auto& [id, h] : map_) if (!fn(id, h)) return false;
        return true;
    }

private:
    std::unordered_map<OrderId, OrderHandle> map_;
};
#define OrderIndex     MapIndex
#define LimitOrderBook MapBook
#define MarketDataSimulator MapSimulator
#define VARIANT_NAME   "unordered_map"
#elif BOOK_VARIANT == 2
#define VARIANT_NAME "OrderIndex"
#elif BOOK_VARIANT == 3
// Near-free reference: one array slot per id. Not a production design; it
// works because the traces use small consecutive ids.
template <std::size_t>
class DirectIndex {
public:
    DirectIndex() : slots_(1u << 22) {}
    bool insert(OrderId id, OrderHandle h) {
        if (slots_[id] != nullptr) return false;
        slots_[id] = h;
        ++count_;
        return true;
    }
    std::optional<OrderHandle> find(OrderId id) const {
        if (slots_[id] == nullptr) return std::nullopt;
        return slots_[id];
    }
    bool erase(OrderId id) {
        if (slots_[id] == nullptr) return false;
        slots_[id] = nullptr;
        --count_;
        return true;
    }
    std::size_t active_count() const { return count_; }
    std::size_t max_probe_length() const { return 0; }
    std::size_t probe_length(OrderId) const { return 0; }
    template <class Fn>
    bool for_each_live(Fn&&) const { return true; }

private:
    std::vector<OrderHandle> slots_;
    std::size_t              count_ = 0;
};
#define OrderIndex     DirectIndex
#define LimitOrderBook DirectBook
#define MarketDataSimulator DirectSimulator
#define VARIANT_NAME   "direct_array"
#elif BOOK_VARIANT == 4
#include "take_index.hpp"
#define LimitOrderBook BigBook
#define MarketDataSimulator BigBookSim
#define VARIANT_NAME "bigger"
#elif BOOK_VARIANT == 5
#include "take_index.hpp"
#define OrderIndex TakeIndex
#define LimitOrderBook TakeBook
#define MarketDataSimulator TakeBookSim
#define VARIANT_NAME "search_once"
#elif BOOK_VARIANT == 6
#include "simd_index.hpp"
#define OrderIndex SimdIndex
#define LimitOrderBook SimdBook
#define MarketDataSimulator SimdBookSim
#define VARIANT_NAME "simd"
#elif BOOK_VARIANT == 7
#include "take_index.hpp"
#define OrderIndex TakeIndex
#define LimitOrderBook BigTakeBook
#define MarketDataSimulator BigTakeBookSim
#define VARIANT_NAME "bigger+search_once"
#elif BOOK_VARIANT == 8
#include "simd_index.hpp"
#define OrderIndex SimdIndex
#define LimitOrderBook SimdTakeBook
#define MarketDataSimulator SimdTakeBookSim
#define VARIANT_NAME "simd+search_once"
#elif BOOK_VARIANT == 9
#include "robin_index.hpp"
#define OrderIndex RobinIndex
#define LimitOrderBook RobinBook
#define MarketDataSimulator RobinBookSim
#define VARIANT_NAME "robin_hood"
#elif BOOK_VARIANT == 10
#include "robin_index.hpp"
#define OrderIndex RobinIndex
#define LimitOrderBook RobinTakeBook
#define MarketDataSimulator RobinTakeBookSim
#define VARIANT_NAME "robin_hood+search_once"
#else
#error "BOOK_VARIANT must be 1, 2, or 3"
#endif

#include "limit_order_book.hpp"
#include "market_data_simulator.hpp"

namespace {

using Clock = std::chrono::steady_clock;

struct Trace {
    std::vector<MarketEvent> setup;  // prefill and warm-up, untimed
    std::vector<MarketEvent> timed;
    std::size_t              live = 0;  // expected at the end
};

// Constant occupancy: each step cancels one live order and adds one. The
// victim is random, or the oldest live order when oldest_first is set.
Trace churn_trace(std::size_t live, std::size_t pairs, bool oldest_first = false) {
    Trace                t;
    std::mt19937_64      rng(42);
    std::vector<OrderId> ids;
    OrderId              next = 1;
    const auto add_event = [&] {
        MarketEvent   ev{};
        const int     half = LimitOrderBook::MAX_LEVELS / 2;
        const bool    ask  = (rng() & 1) != 0;
        const int     tick = static_cast<int>(rng() % static_cast<unsigned>(half));
        ev.op        = MarketOp::Add;
        ev.side      = ask ? Side::Ask : Side::Bid;
        ev.price_idx = static_cast<std::uint16_t>(ask ? half + tick : tick);
        ev.qty       = 1 + static_cast<std::int32_t>(rng() % 1000);
        ev.order_id  = next++;
        return ev;
    };
    std::size_t cursor = 0;  // ids[cursor % live] is always the oldest
    const auto churn = [&](std::vector<MarketEvent>& out, std::size_t n) {
        for (std::size_t i = 0; i < n; ++i) {
            const std::size_t victim = oldest_first
                                           ? cursor++ % live
                                           : static_cast<std::size_t>(rng() % live);
            MarketEvent       cancel{};
            cancel.op       = MarketOp::Cancel;
            cancel.order_id = ids[victim];
            out.push_back(cancel);
            out.push_back(add_event());
            ids[victim] = out.back().order_id;
        }
    };
    for (std::size_t i = 0; i < live; ++i) {
        t.setup.push_back(add_event());
        ids.push_back(t.setup.back().order_id);
    }
    churn(t.setup, std::max<std::size_t>(4 * live, pairs));
    churn(t.timed, pairs);
    t.live = live;
    return t;
}

// The engine's own event stream, timed after it reaches its live-order cap.
Trace simulator_trace() {
    Trace               t;
    MarketDataSimulator sim(42);
    for (std::size_t i = 0; i < 1'000'000; ++i) t.setup.push_back(sim.next());
    for (std::size_t i = 0; i < 1'000'000; ++i) t.timed.push_back(sim.next());
    t.live = sim.live_count();
    return t;
}

std::size_t apply(LimitOrderBook& book, const std::vector<MarketEvent>& events) {
    std::size_t ok = 0;
    for (const MarketEvent& ev : events) {
        ok += static_cast<std::size_t>(
            ev.op == MarketOp::Add
                ? book.add_order(ev.side, ev.price_idx, ev.qty, ev.order_id)
                : book.cancel_order(ev.order_id));
    }
    return ok;
}

// Order-independent digest of every level; must match across variants.
std::uint64_t digest(const LimitOrderBook& book) {
    std::uint64_t h = 1469598103934665603ULL;
    for (const Side side : {Side::Bid, Side::Ask}) {
        for (int i = 0; i < LimitOrderBook::MAX_LEVELS; ++i) {
            h = (h ^ static_cast<std::uint64_t>(book.mirror_qty(side, i))) * 1099511628211ULL;
        }
    }
    return h & 0xFFFFFFFFULL;
}

void run(benchmark::State& state, const Trace& t) {
    for (auto _ : state) {
        (void)_;
        auto book = std::make_unique<LimitOrderBook>();
        book->warmup();
        const bool ready = apply(*book, t.setup) == t.setup.size();
        const auto t0    = Clock::now();
        const std::size_t ok = apply(*book, t.timed);
        benchmark::ClobberMemory();
        const auto t1 = Clock::now();
        if (!ready || ok != t.timed.size() || book->index_active_count() != t.live ||
            book->pool().acquired_count() != t.live ||
            book->best_bid_cached() != book->best_bid_scan() ||
            book->best_ask_cached() != book->best_ask_scan()) {
            state.SkipWithError("book ended in the wrong state");
            break;
        }
        state.SetIterationTime(std::chrono::duration<double>(t1 - t0).count() /
                               static_cast<double>(t.timed.size()));
        state.counters["digest"] = static_cast<double>(digest(*book));
        state.counters["live"]   = static_cast<double>(t.live);
    }
}

void add(const std::string& name, Trace trace) {
    auto shared = std::make_shared<const Trace>(std::move(trace));
    benchmark::RegisterBenchmark((name + "/" VARIANT_NAME).c_str(),
                                 [shared](benchmark::State& s) { run(s, *shared); })
        ->UseManualTime()->Iterations(1)->Repetitions(15)
        ->ReportAggregatesOnly(true)->Unit(benchmark::kNanosecond);
}

[[maybe_unused]] const bool registered = [] {
    for (const std::size_t pct : {1u, 10u, 25u, 45u}) {
        add("book/churn/load:" + std::to_string(pct),
            churn_trace(2 * POOL_CAPACITY * pct / 100, 1u << 18));
    }
    for (const std::size_t pct : {25u, 45u}) {
        add("book/oldest_first/load:" + std::to_string(pct),
            churn_trace(2 * POOL_CAPACITY * pct / 100, 1u << 18, true));
    }
    add("book/simulator", simulator_trace());
    return true;
}();

}  // namespace
