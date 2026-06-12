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

#include "types.hpp"  // OrderId (T09), Side (T10) -- hoisted at second user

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
    std::int32_t price_idx;  // resting level -> cancel_order finds it (T10); packs beside qty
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
        ++acquired_count_;
        return node;
    }

    // O(1). Push a node back onto the free-list head (LIFO reuse).
    void release(OrderNode* node) {
        node->next_free = free_head_;
        free_head_      = node;
        --acquired_count_;
    }

    // Counter-at-mutation-time (same trick as OrderIndex::active_count_):
    // the T18 fuzzer asserts this against its own live-id ledger every op
    // without ever walking the free list.
    std::size_t acquired_count() const { return acquired_count_; }

    // The honest O(POOL_CAPACITY) audit: walk next_free to the end. Full-sweep
    // only (every 1024 fuzz ops) -- catches a corrupted chain, which no
    // counter can. NEVER per-op, never hot-path.
    std::size_t free_list_length() const {
        std::size_t n = 0;
        for (const OrderNode* p = free_head_; p != nullptr; p = p->next_free) ++n;
        return n;
    }

private:
    OrderNode*  slab_;                // contiguous block of nodes (heap, one allocation)
    OrderNode*  free_head_;           // head of the intrusive free list
    std::size_t acquired_count_ = 0;  // live nodes out of the pool: +1 acquire, -1 release
};
