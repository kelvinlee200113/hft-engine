#include <algorithm>
#include <array>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <type_traits>
#include <unordered_map>
#include <vector>

#include "order_index.hpp"
#include "order_pool.hpp"

namespace {
constexpr std::size_t live_count = 1'024;
constexpr std::size_t pair_count = 262'144;
constexpr std::size_t repetitions = 5;

using Index = OrderIndex<2 * POOL_CAPACITY>;
using Baseline = std::unordered_map<OrderId, OrderHandle>;
using Handles = std::array<OrderNode, live_count>;

struct Update {
    OrderId old_id;
    OrderId new_id;
    OrderHandle handle;
};

void require(bool condition, const char* message, OrderId id = 0) {
    if (!condition) {
        std::fprintf(stderr, "FAIL: %s (id=%llu)\n", message,
                     static_cast<unsigned long long>(id));
        std::exit(EXIT_FAILURE);
    }
}

template <class Map>
bool insert(Map& map, OrderId id, OrderHandle handle) {
    if constexpr (std::is_same_v<Map, Index>) {
        return map.insert(id, handle);
    } else {
        return map.emplace(id, handle).second;
    }
}

template <class Map>
void verify_final(const Map& map, Handles& nodes) {
    if constexpr (std::is_same_v<Map, Index>) {
        require(map.active_count() == live_count, "incorrect final index size");
    } else {
        require(map.size() == live_count, "incorrect final baseline size");
    }

    // FIFO replacement leaves exactly the last live_count IDs and recycles handles.
    for (OrderId id = pair_count + 1; id <= pair_count + live_count; ++id) {
        const auto expected = &nodes[(id - 1) % live_count];
        const auto found = map.find(id);
        if constexpr (std::is_same_v<Map, Index>) {
            require(found.has_value() && *found == expected, "incorrect final index mapping", id);
        } else {
            require(found != map.end() && found->second == expected,
                    "incorrect final baseline mapping", id);
        }
    }
}

template <bool Verify, class Map>
void replay(Map& map, const std::vector<Update>& trace) {
    for (const auto& update : trace) {
        const auto erased = map.erase(update.old_id);
        const bool inserted = insert(map, update.new_id, update.handle);
        if constexpr (Verify) {
            require(erased == 1, "erase missed", update.old_id);
            require(inserted, "insert failed", update.new_id);
        }
    }
}

template <class Map, bool Verify = false>
double run(const std::vector<Update>& trace, Handles& nodes) {
    Map map;
    std::size_t bucket_count = 0;
    if constexpr (std::is_same_v<Map, Baseline>) {
        map.reserve(live_count);
        bucket_count = map.bucket_count();
    }
    for (std::size_t i = 0; i < live_count; ++i) {
        require(insert(map, i + 1, &nodes[i]), "prefill failed", i + 1);
    }

    double ns_per_pair = 0;
    if constexpr (Verify) {
        replay<true>(map, trace);
    } else {
        using Clock = std::chrono::steady_clock;
        const auto start = Clock::now();
        replay<false>(map, trace);
        const auto end = Clock::now();
        ns_per_pair = std::chrono::duration<double, std::nano>(end - start).count()
                      / static_cast<double>(trace.size());
    }

    verify_final(map, nodes);
    if constexpr (std::is_same_v<Map, Baseline>) {
        require(map.bucket_count() == bucket_count, "baseline changed its bucket count");
        if constexpr (Verify) {
            std::printf("Baseline buckets: %zu\n", bucket_count);
        }
    }
    return ns_per_pair;
}

void summarize(const char* name, std::array<double, repetitions> samples) {
    std::sort(samples.begin(), samples.end());
    std::printf("%s: median %.2f ns/pair, range %.2f–%.2f ns/pair\n",
                name, samples[repetitions / 2], samples.front(), samples.back());
}
}  // namespace

int main() {
    Handles nodes{};
    std::vector<Update> trace;
    trace.reserve(pair_count);
    for (std::size_t i = 0; i < pair_count; ++i) {
        trace.push_back({i + 1, i + 1 + live_count, &nodes[i % live_count]});
    }

    std::printf("Index capacity: %zu; live IDs: %zu; pairs per run: %zu\n",
                2 * POOL_CAPACITY, live_count, trace.size());
    std::printf("Compiler: %s\n", __VERSION__);
#ifdef __GLIBCXX__
    std::printf("Standard library: libstdc++ (%d)\n", __GLIBCXX__);
#endif

    run<Index, true>(trace, nodes);
    run<Baseline, true>(trace, nodes);
    std::printf("Untimed replay verified every erase/insert and all final mappings.\n");

    std::array<double, repetitions> index{};
    std::array<double, repetitions> baseline{};
    for (std::size_t i = 0; i < repetitions; ++i) {
        if (i % 2 == 0) {
            index[i] = run<Index>(trace, nodes);
            baseline[i] = run<Baseline>(trace, nodes);
        } else {
            baseline[i] = run<Baseline>(trace, nodes);
            index[i] = run<Index>(trace, nodes);
        }
        std::printf("Run %zu: OrderIndex %.2f, unordered_map %.2f ns/pair\n",
                    i + 1, index[i], baseline[i]);
    }
    summarize("OrderIndex", index);
    summarize("std::unordered_map", baseline);
    std::printf("All timed runs finished with the expected %zu mappings.\n", live_count);
}
