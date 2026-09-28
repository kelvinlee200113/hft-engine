// Intrusive FIFO of resting orders at one price, with cached total quantity.
// Nodes are owned by OrderPool; this type performs no allocation.
#pragma once

#include <cstdint>

#include "order_pool.hpp"
#include "types.hpp"

// One level occupies one 128-byte cache line in the benchmark environment.
struct alignas(CACHELINE) PriceLevel {
    // Append at the tail to preserve arrival order.
    void push_back(OrderNode* n) {
        n->prev = tail_;
        n->next = nullptr;
        if (tail_ == nullptr) {
            head_ = n;
        } else {
            tail_->next = n;
        }
        tail_ = n;
        total_qty_ += n->qty;
    }

    // Unlink a node in O(1) using its intrusive neighbors.
    void remove(OrderNode* n) {
        if (n->prev != nullptr) {
            n->prev->next = n->next;
        } else {
            head_ = n->next;
        }
        if (n->next != nullptr) {
            n->next->prev = n->prev;
        } else {
            tail_ = n->prev;
        }
        total_qty_ -= n->qty;
    }

    std::int32_t total_qty() const { return total_qty_; }

    bool empty() const { return head_ == nullptr; }

    // Read-only traversal hook for invariant checks.
    const OrderNode* head() const { return head_; }

private:
    OrderNode*   head_      = nullptr;  // front of the FIFO (oldest order)
    OrderNode*   tail_      = nullptr;  // back of the FIFO (newest order)
    std::int32_t total_qty_ = 0;        // cached sum of every linked node's qty
};
