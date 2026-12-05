// EXPERIMENT (not production): Robin Hood linear probing + backward shift.
// dist = 0 means empty, otherwise 1 + distance from home. An insert takes the
// slot of any entry closer to its home, so probe lengths stay more even.
#pragma once
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <utility>
#include "order_index.hpp"

template <std::size_t Capacity>
class RobinIndex {
    static constexpr std::size_t MASK = Capacity - 1;
    static_assert((Capacity & MASK) == 0 && Capacity > 0);
    struct Slot { OrderId id; OrderHandle handle; std::uint32_t dist; };

public:
    RobinIndex() : s_(new Slot[Capacity]()) {}
    [[gnu::always_inline]] std::optional<OrderHandle> find(OrderId id) const {
        const std::size_t i = locate(id);
        if (i == Capacity) return std::nullopt;
        return s_[i].handle;
    }
    [[gnu::always_inline]] bool insert(OrderId id, OrderHandle h) {
        if (count_ == Capacity) return false;
        Slot        cur{id, h, 1};
        std::size_t i = home(id);
        for (;; i = (i + 1) & MASK, ++cur.dist) {
            Slot& s = s_[i];
            if (s.dist == 0) { s = cur; ++count_; return true; }
            if (s.id == id) return false;
            if (s.dist < cur.dist) break;  // id cannot be further along
        }
        for (;; i = (i + 1) & MASK, ++cur.dist) {
            Slot& s = s_[i];
            if (s.dist == 0) { s = cur; ++count_; return true; }
            if (s.dist < cur.dist) std::swap(s, cur);
        }
    }
    [[gnu::always_inline]] bool erase(OrderId id) { return take(id) != nullptr; }
    [[gnu::always_inline]] OrderHandle take(OrderId id) {
        std::size_t i = locate(id);
        if (i == Capacity) return nullptr;
        const OrderHandle h = s_[i].handle;
        for (std::size_t j = (i + 1) & MASK; s_[j].dist > 1; i = j, j = (j + 1) & MASK) {
            s_[i] = s_[j];
            --s_[i].dist;
        }
        s_[i].dist = 0;
        --count_;
        return h;
    }
    std::size_t active_count() const { return count_; }
    std::size_t max_probe_length() const { return 0; }
    std::size_t probe_length(OrderId) const { return 0; }
    template <class Fn> bool for_each_live(Fn&& fn) const {
        for (std::size_t i = 0; i < Capacity; ++i)
            if (s_[i].dist != 0 && !fn(s_[i].id, s_[i].handle)) return false;
        return true;
    }

private:
    static std::size_t home(std::uint64_t x) {
        x = (x ^ (x >> 30)) * 0xbf58476d1ce4e5b9ULL;
        x = (x ^ (x >> 27)) * 0x94d049bb133111ebULL;
        return static_cast<std::size_t>(x ^ (x >> 31)) & MASK;
    }
    [[gnu::always_inline]] std::size_t locate(OrderId id) const {
        std::size_t i = home(id);
        for (std::uint32_t d = 1; d <= Capacity; ++d, i = (i + 1) & MASK) {
            if (s_[i].dist < d) return Capacity;  // empty, or id would be here
            if (s_[i].id == id) return i;
        }
        return Capacity;
    }
    std::unique_ptr<Slot[]> s_;
    std::size_t             count_ = 0;
};
