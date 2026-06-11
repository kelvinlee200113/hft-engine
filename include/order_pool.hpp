// hft-engine-mvp — OrderPool (T07)
//
// Fixed-capacity, preallocated pool of OrderNodes with an intrusive free list.
// Single-threaded by design. The ONLY allocation happens in the constructor;
// the hot path (acquire/release) never touches the allocator -> bounded,
// deterministic latency (no malloc tail spikes).
//
#pragma once

#include <cstddef>
#include <cstdint>

// Domain primitives. Defined here for now; can hoist to a shared types.hpp when
// T09 (OrderIndex) / T10 (LOB) need them. Cheap, localized move when the time
// comes -- deferred until there's a second user.
using OrderId = std::uint64_t;

enum class Side : std::uint8_t { Bid, Ask };

// Fixed pool capacity. Power of two; sized for the MVP's synthetic workload.
inline constexpr std::size_t POOL_CAPACITY = 1u << 16;  // 65536

// One order's worth of state. Lives in the contiguous slab owned by OrderPool.
//
// A node is EITHER live in a PriceLevel (prev/next meaningful) OR free in the
// pool (next_free meaningful) -- never both. We keep the fields separate for
// the MVP (correctness/clarity first); unioning next_free with prev/next is a
// measured optimization deferred until a benchmark justifies the footgun.
struct OrderNode {
    OrderId    id;         // owning order's id
    std::int32_t qty;      // remaining quantity
    Side       side;       // which book side -> cancel_order unlinks correctly (T10)
    OrderNode* prev;       // PriceLevel intrusive neighbor (T08)
    OrderNode* next;       // PriceLevel intrusive neighbor (T08)
    OrderNode* next_free;  // free-list link (this ticket)
};

class OrderPool {
public:
    // The ONLY allocation: one contiguous slab of POOL_CAPACITY nodes. Then we
    // thread the free list through it -- slab_[0] -> slab_[1] -> ... -> nullptr
    // -- so every node starts free and free_head_ points at the first.
    OrderPool() : slab_(new OrderNode[POOL_CAPACITY]) {
        for (std::size_t i = 0; i + 1 < POOL_CAPACITY; ++i) {
            slab_[i].next_free = &slab_[i + 1];
        }
        slab_[POOL_CAPACITY - 1].next_free = nullptr;  // tail terminates the list
        free_head_ = &slab_[0];
    }

    ~OrderPool() { delete[] slab_; }

    // Owns a raw heap resource -> forbid copying (a copy would double-free and
    // alias the slab). Single-threaded, single-owner by design.
    OrderPool(const OrderPool&)            = delete;
    OrderPool& operator=(const OrderPool&) = delete;

    // O(1). Pop the free-list head; nullptr when the pool is exhausted.
    OrderNode* acquire() {
        if (free_head_ == nullptr) {
            return nullptr;  // exhausted -- caller must handle, never silently lose
        }
        OrderNode* node = free_head_;
        free_head_      = node->next_free;  // advance head to the next free node
        return node;
    }

    // O(1). Push a node back onto the free-list head (LIFO reuse).
    void release(OrderNode* node) {
        node->next_free = free_head_;
        free_head_      = node;
    }

private:
    OrderNode* slab_;       // contiguous block of nodes (heap, one allocation)
    OrderNode* free_head_;  // head of the intrusive free list
};
