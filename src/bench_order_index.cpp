// OrderIndex vs std::unordered_map across table size, load factor, cancel
// order, and key pattern. One iteration replays a pregenerated trace of
// erase+insert pairs (or finds); table construction, warm-up churn, and result
// verification are outside the timed region.
#include <benchmark/benchmark.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <random>
#include <string>
#include <type_traits>
#include <unordered_map>
#include <vector>

#include "order_index.hpp"
#include "order_pool.hpp"

namespace {

using Baseline = std::unordered_map<OrderId, OrderHandle>;
using Clock    = std::chrono::steady_clock;

enum class Cancel { Fifo, Random };
// Scattered: consecutive ids, so OrderIndex's splitmix64 scatters the homes.
// Consecutive: ids chosen so OrderIndex's homes are consecutive, reproducing
// what an identity hash would do to consecutive exchange ids. The production
// header and its hash cost stay unchanged.
enum class Homes { Scattered, Consecutive };

struct Pair {
    OrderId old_id;
    OrderId new_id;
};
struct Live {
    OrderId     id;
    OrderHandle handle;
};

constexpr std::size_t kHandles = 64;
std::array<OrderNode, kHandles> g_nodes{};  // only addresses are used

OrderHandle handle_for(std::size_t i) { return &g_nodes[i & (kHandles - 1)]; }

constexpr std::uint64_t mix(std::uint64_t x) {
    x = (x ^ (x >> 30)) * 0xbf58476d1ce4e5b9ULL;
    x = (x ^ (x >> 27)) * 0x94d049bb133111ebULL;
    return x ^ (x >> 31);
}
constexpr std::uint64_t unmix(std::uint64_t x) {
    x = (x ^ (x >> 31) ^ (x >> 62)) * 0x319642b2d24d8ec3ULL;
    x = (x ^ (x >> 27) ^ (x >> 54)) * 0x96de1b173f119089ULL;
    return x ^ (x >> 30) ^ (x >> 60);
}
static_assert(mix(unmix(1)) == 1 && mix(unmix(123'456'789)) == 123'456'789);

OrderId make_id(std::uint64_t key, Homes homes) {
    return homes == Homes::Scattered ? key : unmix(key);
}

struct Workload {
    std::vector<Live>    start;   // prefill
    std::vector<Pair>    warmup;
    std::vector<Pair>    timed;
    std::vector<Live>    finish;  // expected contents after warmup + timed
};

Workload make_workload(std::size_t live, std::size_t warm, std::size_t pairs,
                       Cancel cancel, Homes homes) {
    Workload        w;
    std::mt19937_64 rng(42);
    std::uint64_t   key = 1;
    for (std::size_t i = 0; i < live; ++i, ++key) {
        w.start.push_back({make_id(key, homes), handle_for(i)});
    }
    w.finish = w.start;
    const auto fill = [&](std::vector<Pair>& out, std::size_t n) {
        out.reserve(n);
        for (std::size_t i = 0; i < n; ++i, ++key) {
            const std::size_t victim = cancel == Cancel::Fifo
                                           ? i % live
                                           : static_cast<std::size_t>(rng() % live);
            const OrderId fresh = make_id(key, homes);
            out.push_back({w.finish[victim].id, fresh});
            w.finish[victim] = {fresh, handle_for(i)};
        }
    };
    // FIFO victims must stay oldest-first across the phase boundary.
    warm -= warm % live;
    fill(w.warmup, warm);
    fill(w.timed, pairs);
    return w;
}

template <class Map>
bool put(Map& map, OrderId id, OrderHandle h) {
    if constexpr (std::is_same_v<Map, Baseline>) return map.emplace(id, h).second;
    else return map.insert(id, h);
}

template <class Map>
OrderHandle get(const Map& map, OrderId id) {
    const auto it = map.find(id);
    if constexpr (std::is_same_v<Map, Baseline>) return it == map.end() ? nullptr : it->second;
    else return it.has_value() ? *it : nullptr;
}

template <class Map>
std::size_t replay(Map& map, const std::vector<Pair>& trace) {
    std::size_t ok = 0;
    for (std::size_t i = 0; i < trace.size(); ++i) {
        ok += static_cast<std::size_t>(map.erase(trace[i].old_id));
        ok += static_cast<std::size_t>(put(map, trace[i].new_id, handle_for(i)));
    }
    return ok;
}

template <class Map>
std::unique_ptr<Map> make_map(std::size_t live) {
    auto map = std::make_unique<Map>();
    if constexpr (std::is_same_v<Map, Baseline>) map->reserve(live);
    return map;
}

template <class Map>
void report_probes(benchmark::State& state, const Map& map, const std::vector<Live>& live) {
    if constexpr (!std::is_same_v<Map, Baseline>) {
        std::size_t sum = 0, longest = 0;
        for (const Live& l : live) {
            const std::size_t p = map.probe_length(l.id);
            sum += p;
            longest = std::max(longest, p);
        }
        state.counters["probe_avg"] = static_cast<double>(sum) / static_cast<double>(live.size());
        state.counters["probe_max"] = static_cast<double>(longest);
    } else {
        (void)state; (void)map; (void)live;
    }
}

template <class Map>
bool matches(const Map& map, const std::vector<Live>& live) {
    return std::all_of(live.begin(), live.end(),
                       [&](const Live& l) { return get(map, l.id) == l.handle; });
}

template <class Map>
void churn(benchmark::State& state, std::size_t live, std::size_t warm,
           std::size_t pairs, Cancel cancel, Homes homes) {
    const Workload w = make_workload(live, warm, pairs, cancel, homes);
    for (auto _ : state) {
        (void)_;
        auto map = make_map<Map>(live);
        std::size_t bad = 0;
        for (const Live& l : w.start) bad += put(*map, l.id, l.handle) ? 0u : 1u;
        bad += replay(*map, w.warmup) != 2 * w.warmup.size();
        const auto t0 = Clock::now();
        const std::size_t ok = replay(*map, w.timed);
        benchmark::ClobberMemory();
        const auto t1 = Clock::now();
        if (bad != 0 || ok != 2 * w.timed.size() || !matches(*map, w.finish)) {
            state.SkipWithError("replay produced wrong contents");
            break;
        }
        state.SetIterationTime(std::chrono::duration<double>(t1 - t0).count() /
                               static_cast<double>(pairs));
        report_probes(state, *map, w.finish);
    }
    state.counters["live"] = static_cast<double>(live);
}

template <class Map>
void lookup(benchmark::State& state, std::size_t live, std::size_t warm, bool hit) {
    const Workload w = make_workload(live, warm, 0, Cancel::Random, Homes::Scattered);
    constexpr std::size_t n = 1u << 18;
    std::mt19937_64       rng(7);
    std::vector<OrderId>  ids(n);
    for (auto& id : ids) {
        id = hit ? w.finish[static_cast<std::size_t>(rng() % live)].id
                 : (1ULL << 40) + (rng() >> 30);
    }
    for (auto _ : state) {
        (void)_;
        auto map = make_map<Map>(live);
        for (const Live& l : w.start) (void)put(*map, l.id, l.handle);
        (void)replay(*map, w.warmup);
        std::size_t found = 0;
        const auto  t0    = Clock::now();
        for (const OrderId id : ids) found += get(*map, id) != nullptr;
        benchmark::DoNotOptimize(found);
        const auto t1 = Clock::now();
        if (found != (hit ? n : 0)) {
            state.SkipWithError("unexpected lookup result");
            break;
        }
        state.SetIterationTime(std::chrono::duration<double>(t1 - t0).count() /
                               static_cast<double>(n));
    }
    state.counters["live"] = static_cast<double>(live);
}

template <class F>
void add(const std::string& name, F&& fn) {
    benchmark::RegisterBenchmark(name.c_str(), std::forward<F>(fn))
        ->UseManualTime()->Iterations(1)->Repetitions(7)
        ->ReportAggregatesOnly(true)->Unit(benchmark::kNanosecond);
}

constexpr std::size_t kPairs = 1u << 18;
std::size_t warm_pairs(std::size_t live) { return std::max<std::size_t>(4 * live, kPairs); }

template <std::size_t Cap>
void add_load(unsigned pct) {
    const std::size_t live = Cap * pct / 100;
    const std::string tail =
        "/slots:" + std::to_string(Cap) + "/load:" + std::to_string(pct);
    for (const Cancel c : {Cancel::Random, Cancel::Fifo}) {
        const std::string n = (c == Cancel::Fifo ? "fifo" : "random") + tail;
        add("churn/OrderIndex/" + n, [=](benchmark::State& s) {
            churn<OrderIndex<Cap>>(s, live, warm_pairs(live), kPairs, c, Homes::Scattered);
        });
        add("churn/unordered_map/" + n, [=](benchmark::State& s) {
            churn<Baseline>(s, live, warm_pairs(live), kPairs, c, Homes::Scattered);
        });
    }
    for (const bool hit : {true, false}) {
        const std::string n = std::string(hit ? "hit" : "miss") + tail;
        add("find/OrderIndex/" + n, [=](benchmark::State& s) {
            lookup<OrderIndex<Cap>>(s, live, warm_pairs(live), hit);
        });
        add("find/unordered_map/" + n, [=](benchmark::State& s) {
            lookup<Baseline>(s, live, warm_pairs(live), hit);
        });
    }
}

template <std::size_t Cap>
void add_table() {
    for (const unsigned pct : {1u, 10u, 25u, 45u, 50u, 70u, 80u, 90u, 95u}) {
        if (Cap * pct / 100 >= 16) add_load<Cap>(pct);
    }
}

// Few pairs: each erase scans the whole run.
void add_consecutive_homes(unsigned pct) {
    constexpr std::size_t cap  = 1u << 17;
    const std::size_t     live = cap * pct / 100;
    for (const Homes h : {Homes::Scattered, Homes::Consecutive}) {
        add(std::string("worst/OrderIndex/fifo/") +
                (h == Homes::Scattered ? "scattered_homes" : "consecutive_homes") +
                "/slots:" + std::to_string(cap) + "/load:" + std::to_string(pct),
            [=](benchmark::State& s) {
                churn<OrderIndex<cap>>(s, live, 0, 4096, Cancel::Fifo, h);
            });
    }
}

}  // namespace

int main(int argc, char** argv) {
    add_table<1u << 11>();   // 48 KiB table
    add_table<1u << 14>();   // 384 KiB
    add_table<1u << 17>();   // 3 MiB: production size
    add_table<1u << 21>();   // 48 MiB
    for (const unsigned pct : {1u, 25u, 45u}) add_consecutive_homes(pct);
    benchmark::Initialize(&argc, argv);
    if (benchmark::ReportUnrecognizedArguments(argc, argv)) return 1;
    benchmark::RunSpecifiedBenchmarks();
    benchmark::Shutdown();
}
