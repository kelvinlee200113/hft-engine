// Differential test: each index against std::unordered_map.
#include <cstdio>
#include <cstdlib>
#include <random>
#include <unordered_map>
#include <vector>
#include <memory>
#include "order_index.hpp"
#include "order_pool.hpp"
#include "simd_index.hpp"
#include "robin_index.hpp"
#include "take_index.hpp"
template <class M> OrderHandle rm(M& m, OrderId id) { return m.take(id); }
template <class M, std::size_t C> void test(const char* name, unsigned pct, bool dense) {
    auto m = std::make_unique<M>(); std::unordered_map<OrderId, OrderHandle> r; std::vector<OrderNode> n(64);
    std::mt19937_64 g(pct + dense); const std::size_t cap = C * pct / 100;
    const std::uint64_t space = dense ? cap * 2 : ~0ULL;
    std::vector<OrderId> ids;
    for (int i = 0; i < 2000000; ++i) {
        OrderId id = (!ids.empty() && g() % 2) ? ids[g() % ids.size()] : (space == ~0ULL ? g() | 1 : 1 + g() % space);
        if (g() % 2 && r.size() < cap) {
            OrderHandle h = &n[g() % 64]; bool a = m->insert(id, h), b = r.emplace(id, h).second;
            if (a != b) { std::printf("FAIL insert %s\n", name); std::exit(1); }
            if (b && ids.size() < cap * 2) ids.push_back(id); else if (!ids.empty()) ids[g() % ids.size()] = id;
        } else {
            OrderHandle a = rm(*m, id); auto it = r.find(id); OrderHandle b = it == r.end() ? nullptr : it->second; if (b) r.erase(it);
            if (a != b) { std::printf("FAIL take %s\n", name); std::exit(1); }
        }
        auto f = m->find(id); auto it = r.find(id);
        if (f.has_value() != (it != r.end()) || (f && *f != it->second) || m->active_count() != r.size()) { std::printf("FAIL find %s\n", name); std::exit(1); }
        if (i % 100000 == 0) for (auto& [k, v] : r) { auto q = m->find(k); if (!q || *q != v) { std::printf("FAIL sweep %s\n", name); std::exit(1); } }
    }
    std::printf("ok %s slots=%zu cap=%u%% dense=%d final=%zu\n", name, C, pct, dense, r.size());
}
int main() { for (unsigned p : {45u, 95u}) for (bool d : {false, true}) {
    test<TakeIndex<1024>, 1024>("search_once", p, d); test<SimdIndex<1024>, 1024>("simd", p, d); test<SimdIndex<64>, 64>("simd", p, d); test<RobinIndex<1024>, 1024>("robin", p, d); test<RobinIndex<64>, 64>("robin", p, d); test<TakeIndex<64>, 64>("search_once", p, d); } }
