// EXPERIMENT: order_index.hpp with erase returning the handle (one search).
// Fixed-capacity open-addressed hash map: OrderId -> OrderHandle (OrderNode*).
// It uses linear probing, splitmix64, and backward-shift deletion. The engine
// keeps the load factor at or below 0.5, so every probe reaches an empty slot.
#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>

#include "types.hpp"

// Nodes remain in the pool while index slots move during deletion repair.
struct OrderNode;
using OrderHandle = OrderNode*;

template <std::size_t Capacity>
class TakeIndex {
    static_assert((Capacity & (Capacity - 1)) == 0 && Capacity > 0,
                  "Capacity must be a power of two for `& MASK` indexing");

public:
    enum class SlotState : std::uint8_t { Empty, Occupied };

    struct Slot {
        OrderId     id;
        OrderHandle handle;
        SlotState   state;
    };  // 8 + 8 + 1 -> padded to 24 B

    // The table is allocated once and never resized.
    TakeIndex() : slots_(new Slot[Capacity]()) {
        for (std::size_t i = 0; i < Capacity; ++i) {
            slots_[i].state = SlotState::Empty;
        }
    }

    ~TakeIndex() { delete[] slots_; }

    // Copying would alias and double-free the table.
    TakeIndex(const TakeIndex&)            = delete;
    TakeIndex& operator=(const TakeIndex&) = delete;

    // Insert at the first empty slot; reject duplicate IDs.
    [[gnu::always_inline]] bool insert(OrderId id, OrderHandle handle) {
        std::size_t i = home_of(id);
        for (std::size_t steps = 0; steps < Capacity; ++steps) {
            Slot& slot = slots_[i];
            if (slot.state == SlotState::Empty) {
                slot.id     = id;
                slot.handle = handle;
                slot.state  = SlotState::Occupied;
                ++active_count_;
                // Backward-shift deletion only shortens probe chains.
                if (steps + 1 > max_probe_) max_probe_ = steps + 1;
                return true;
            }
            if (slot.id == id) {
                return false;
            }
            i = (i + 1) & MASK;
        }
        return false;
    }

    // An empty slot terminates the probe because erase leaves no tombstones.
    [[gnu::always_inline]] std::optional<OrderHandle> find(OrderId id) const {
        std::size_t i = home_of(id);
        for (std::size_t steps = 0; steps < Capacity; ++steps) {
            const Slot& slot = slots_[i];
            if (slot.state == SlotState::Empty) {
                return std::nullopt;
            }
            if (slot.id == id) {
                return slot.handle;
            }
            i = (i + 1) & MASK;
        }
        return std::nullopt;
    }

    // Remove the entry, then shift later entries backward when the hole lies
    // on their probe path. This preserves lookup termination without tombstones.
    [[gnu::always_inline]] OrderHandle take(OrderId id) {
        std::size_t hole  = home_of(id);
        std::size_t steps = 0;
        for (; steps < Capacity; ++steps) {
            const Slot& slot = slots_[hole];
            if (slot.state == SlotState::Empty) {
                return nullptr;
            }
            if (slot.id == id) {
                break;
            }
            hole = (hole + 1) & MASK;
        }
        if (steps == Capacity) {
            return nullptr;
        }
        --active_count_;
        const OrderHandle taken = slots_[hole].handle;

        std::size_t j = (hole + 1) & MASK;
        for (steps = 0; steps < Capacity; ++steps) {
            Slot& cand = slots_[j];
            if (cand.state == SlotState::Empty) {
                break;
            }
            if (can_fill(home_of(cand.id), hole, j)) {
                slots_[hole] = cand;
                hole         = j;
            }
            j = (j + 1) & MASK;
        }
        slots_[hole].state = SlotState::Empty;
        return taken;
    }

    std::size_t active_count() const { return active_count_; }

    // High-water mark for probe length at insertion.
    std::size_t max_probe_length() const { return max_probe_; }

    // Full-table invariant scan; not used by the hot path.
    template <class Fn>
    bool for_each_live(Fn&& fn) const {
        for (std::size_t i = 0; i < Capacity; ++i) {
            const Slot& slot = slots_[i];
            if (slot.state == SlotState::Occupied && !fn(slot.id, slot.handle)) {
                return false;
            }
        }
        return true;
    }

    // Number of slots inspected by find; Capacity means absent.
    std::size_t probe_length(OrderId id) const {
        std::size_t i = home_of(id);
        for (std::size_t steps = 0; steps < Capacity; ++steps) {
            const Slot& slot = slots_[i];
            if (slot.state == SlotState::Empty) return Capacity;
            if (slot.id == id) return steps + 1;
            i = (i + 1) & MASK;
        }
        return Capacity;
    }

private:
    static constexpr std::uint64_t splitmix64(std::uint64_t x) {
        x = (x ^ (x >> 30)) * 0xbf58476d1ce4e5b9ULL;
        x = (x ^ (x >> 27)) * 0x94d049bb133111ebULL;
        return x ^ (x >> 31);
    }

    static constexpr std::size_t MASK = Capacity - 1;

    static constexpr std::size_t home_of(OrderId id) {
        return static_cast<std::size_t>(splitmix64(id)) & MASK;
    }

    // True when the hole lies on the candidate's cyclic probe path.
    static constexpr bool can_fill(std::size_t h, std::size_t hole, std::size_t k) {
        return (hole <= k) ? !(hole < h && h <= k)
                           : !(hole < h || h <= k);
    }

    Slot*       slots_;             // ctor-allocated slab; never resized
    std::size_t active_count_ = 0;  // sole live count: +1 insert, -1 erase
    std::size_t max_probe_    = 0;
};
