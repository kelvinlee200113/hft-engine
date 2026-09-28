// Fixed-capacity, preallocated pool of OrderNodes with an intrusive free list.
// The constructor performs the only allocation; acquire and release are O(1).
#pragma once

#include <cstddef>
#include <cstdint>

#include "types.hpp"

// Fixed pool capacity. Power of two; sized for the MVP's synthetic workload.
inline constexpr std::size_t POOL_CAPACITY = 1u << 16;  // 65536

// A node is either linked into a PriceLevel or linked into the free list.
struct OrderNode {
    OrderId    id;         // owning order's id
    std::int32_t qty;      // remaining quantity
    std::int32_t price_idx;
    Side       side;
    OrderNode* prev;
    OrderNode* next;
    OrderNode* next_free;
};

class OrderPool {
public:
    // Allocate one contiguous slab and thread every node into the free list.
    OrderPool() : slab_(new OrderNode[POOL_CAPACITY]) {
        for (std::size_t i = 0; i + 1 < POOL_CAPACITY; ++i) {
            slab_[i].next_free = &slab_[i + 1];
        }
        slab_[POOL_CAPACITY - 1].next_free = nullptr;  // tail terminates the list
        free_head_ = &slab_[0];
    }

    ~OrderPool() { delete[] slab_; }

    // Copying would alias and double-free the slab.
    OrderPool(const OrderPool&)            = delete;
    OrderPool& operator=(const OrderPool&) = delete;

    // O(1). Pop the free-list head; nullptr when the pool is exhausted.
    OrderNode* acquire() {
        if (free_head_ == nullptr) {
            return nullptr;
        }
        OrderNode* node = free_head_;
        free_head_      = node->next_free;
        ++acquired_count_;
        if (acquired_count_ > peak_acquired_count_) {
            peak_acquired_count_ = acquired_count_;
        }
        return node;
    }

    // O(1). Push a node back onto the free-list head (LIFO reuse).
    void release(OrderNode* node) {
        node->next_free = free_head_;
        free_head_      = node;
        --acquired_count_;
    }

    // Lets invariant checks compare occupancy without walking the list.
    std::size_t acquired_count() const { return acquired_count_; }

    // High-water mark of live nodes since construction. Capacity pressure is a
    // monitored signal: this is what an operator alerts on, well before the
    // pool actually runs dry.
    std::size_t peak_acquired_count() const { return peak_acquired_count_; }

    // O(POOL_CAPACITY) audit used by periodic invariant checks.
    std::size_t free_list_length() const {
        std::size_t n = 0;
        for (const OrderNode* p = free_head_; p != nullptr; p = p->next_free) ++n;
        return n;
    }

private:
    OrderNode*  slab_;                // contiguous block of nodes (heap, one allocation)
    OrderNode*  free_head_;           // head of the intrusive free list
    std::size_t acquired_count_ = 0;  // live nodes out of the pool: +1 acquire, -1 release
    std::size_t peak_acquired_count_ = 0;  // max acquired_count_ ever observed
};
