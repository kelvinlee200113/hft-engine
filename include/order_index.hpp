// hft-engine-mvp — OrderIndex (T09)
//
// Fixed-capacity open-addressed hash map: OrderId -> OrderHandle (OrderNode*).
// The lookup half of O(1) cancel: the id arrives over the wire, PriceLevel
// needs the node's address; this is the directory between them.
//
// Design (CONTEXT.md "OrderIndex" / "Backward-Shift Deletion"):
//   - One flat Slot array, allocated ONCE in the ctor. No rehash, ever.
//   - Linear probing; capacity is a power of two so `& MASK` folds the hash.
//   - splitmix64, NOT std::hash<uint64_t> (identity on libstdc++ -> probe
//     behavior would depend on the simulator's id pattern).
//   - Two slot states ONLY: Empty / Occupied. No tombstones (under cancel
//     churn they eat every Empty and probes stop terminating).
//   - erase repairs the run in place: backward-shift (Knuth 6.4 Algorithm R).
//   - Sized POOL_CAPACITY * 2 in production -> load factor <= 0.5 -> an Empty
//     slot always exists -> every probe loop terminates.
//
#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>

#include "types.hpp"  // OrderId

// The index stores addresses, never nodes: nodes live in the OrderPool slab
// and PriceLevel links them by address, so table repair (backward-shift) must
// move 24 B slots, not the nodes themselves. Pointer-only use -> a forward
// declaration suffices; the index never looks inside an OrderNode.
struct OrderNode;
using OrderHandle = OrderNode*;

template <std::size_t Capacity>
class OrderIndex {
    static_assert((Capacity & (Capacity - 1)) == 0 && Capacity > 0,
                  "Capacity must be a power of two for `& MASK` indexing");

public:
    enum class SlotState : std::uint8_t { Empty, Occupied };

    // Everything a probe needs to decide lives in the slot itself: the id copy
    // avoids dereferencing `handle` into a cold pool line just to compare keys,
    // and erase recomputes a candidate's home from it for can_fill.
    struct Slot {
        OrderId     id;
        OrderHandle handle;
        SlotState   state;
    };  // 8 + 8 + 1 -> padded to 24 B

    // The ONLY allocation (T07 precedent: ctor-time slab). Production size is
    // POOL_CAPACITY * 2 (~3 MB) -- too big to live inside LimitOrderBook by
    // value on the stack.
    OrderIndex() : slots_(new Slot[Capacity]()) {
        for (std::size_t i = 0; i < Capacity; ++i) {
            slots_[i].state = SlotState::Empty;
        }
    }

    ~OrderIndex() { delete[] slots_; }

    // Owns a raw heap resource -> forbid copying (same rationale as OrderPool).
    OrderIndex(const OrderIndex&)            = delete;
    OrderIndex& operator=(const OrderIndex&) = delete;

    // Probe from home; three cases per slot: Empty -> claim it; Occupied with
    // same id -> duplicate, reject; Occupied with other id -> next slot.
    // The step cap is a seatbelt: at load <= 0.5 an Empty always exists, so
    // hitting the cap means "full" (or a bug) -- never loop the circle forever.
    [[gnu::always_inline]] bool insert(OrderId id, OrderHandle handle) {
        std::size_t i = home_of(id);
        for (std::size_t steps = 0; steps < Capacity; ++steps) {
            Slot& slot = slots_[i];
            if (slot.state == SlotState::Empty) {
                slot.id     = id;
                slot.handle = handle;
                slot.state  = SlotState::Occupied;
                ++active_count_;
                // T17 health gauge: this insert walked `steps` hops past home,
                // so its probe length is steps+1. erase only ever shortens
                // chains (backward-shift slides toward home), so the all-time
                // worst probe is always born here -> a high-water mark suffices.
                if (steps + 1 > max_probe_) max_probe_ = steps + 1;
                return true;
            }
            if (slot.id == id) {
                return false;  // duplicate -- existing entry stays untouched
            }
            i = (i + 1) & MASK;  // someone else's overflow; keep walking
        }
        return false;  // walked every slot: table full
    }

    // Same walk as insert, read-only: Empty ends the run -> the id cannot be
    // further on -> nullopt. Only an exact id match earns the handle (returning
    // on any occupied slot would hand back a colliding neighbor's order).
    [[gnu::always_inline]] std::optional<OrderHandle> find(OrderId id) const {
        std::size_t i = home_of(id);
        for (std::size_t steps = 0; steps < Capacity; ++steps) {
            const Slot& slot = slots_[i];
            if (slot.state == SlotState::Empty) {
                return std::nullopt;  // run over; no such order
            }
            if (slot.id == id) {
                return slot.handle;
            }
            i = (i + 1) & MASK;  // collision neighbor; keep walking
        }
        return std::nullopt;  // seatbelt: scanned every slot
    }

    // Two phases. A: find-walk to the victim (false if the run ends first).
    // B: backward-shift repair (Knuth 6.4 R) -- walk j forward from the hole;
    // each Occupied slot whose home legally allows it (can_fill) slides back
    // into the hole and the hole moves to j; stop at the first Empty and mark
    // the final hole Empty. Conservation: every erase yields exactly one fresh
    // Empty -- the property tombstones lack, and why churn can't kill this map.
    [[gnu::always_inline]] bool erase(OrderId id) {
        // Phase A: locate the victim.
        std::size_t hole  = home_of(id);
        std::size_t steps = 0;
        for (; steps < Capacity; ++steps) {
            const Slot& slot = slots_[hole];
            if (slot.state == SlotState::Empty) {
                return false;  // run over; unknown id -> reject, never silent
            }
            if (slot.id == id) {
                break;  // found: this slot becomes the hole
            }
            hole = (hole + 1) & MASK;
        }
        if (steps == Capacity) {
            return false;  // seatbelt: scanned every slot, id not present
        }
        --active_count_;

        // Phase B: repair the run.
        std::size_t j = (hole + 1) & MASK;
        for (steps = 0; steps < Capacity; ++steps) {
            Slot& cand = slots_[j];
            if (cand.state == SlotState::Empty) {
                break;  // run over: nobody beyond here can be stranded
            }
            if (can_fill(home_of(cand.id), hole, j)) {
                slots_[hole] = cand;  // slide back onto its own probe path
                hole         = j;     // the vacated slot is the new hole
            }
            j = (j + 1) & MASK;  // can_fill said no -> home is past the hole; skip
        }
        slots_[hole].state = SlotState::Empty;  // the one fresh Empty per erase
        return true;
    }

    std::size_t active_count() const { return active_count_; }

    // T17: peak probe length ever seen at insert (high-water mark, never
    // decreases). A clog that later clears is still worth reporting.
    std::size_t max_probe_length() const { return max_probe_; }

    // Full-sweep oracle (T18 invariant vi): visit every Occupied slot until
    // the visitor returns false. Returns true iff every visitor call did.
    // O(Capacity) -- full-sweep cadence only, never per-op.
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

    // Introspection for tests + the T18 fuzzer probe-length invariant: how
    // many slots a find(id) inspects (1 = sitting at home). Capacity if absent.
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
    // Spec-committed mixer: ~5 ALU ops that make slot choice statistically
    // uniform regardless of the id pattern (sequential, strided, anything).
    static constexpr std::uint64_t splitmix64(std::uint64_t x) {
        x = (x ^ (x >> 30)) * 0xbf58476d1ce4e5b9ULL;
        x = (x ^ (x >> 27)) * 0x94d049bb133111ebULL;
        return x ^ (x >> 31);
    }

    static constexpr std::size_t MASK = Capacity - 1;

    static constexpr std::size_t home_of(OrderId id) {
        return static_cast<std::size_t>(splitmix64(id)) & MASK;
    }

    // May the candidate at slot k (home h) legally move into the hole?
    // Yes iff its probe path h -> ... -> k steps on the hole (moving it back
    // then parks it EARLIER on its own path, which find still walks). Written
    // negated: the stay-region (hole, k] is one contiguous cyclic arc, so it
    // needs one && (arc doesn't wrap) or one || (arc wraps past 0).
    static constexpr bool can_fill(std::size_t h, std::size_t hole, std::size_t k) {
        return (hole <= k) ? !(hole < h && h <= k)
                           : !(hole < h || h <= k);
    }

    Slot*       slots_;             // ctor-allocated slab; never resized
    std::size_t active_count_ = 0;  // sole live count: +1 insert, -1 erase
    std::size_t max_probe_    = 0;  // T17 high-water mark: peak probe at insert
};
