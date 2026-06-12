// hft-engine-mvp — PriceLevel (T08)
//
// One price level = an intrusive doubly-linked FIFO of resting orders at that
// price, plus a cached total quantity. The level owns only head/tail/counter;
// the link fields live inside OrderNode (T07). Single-threaded by design.
// No allocation anywhere: push/remove are pure pointer surgery.
//
#pragma once

#include <cstdint>

#include "order_pool.hpp"
#include "types.hpp"

// One level owns exactly one 128 B cache line: no straddling (a level touch is
// ONE line fill, deterministic) and no cost-smearing across neighbor levels in
// benchmarks. 128 = HOST M4 line (T00) -- the single-threaded book has no false
// sharing to prevent; this is about bounded, attributable per-level access.
struct alignas(CACHELINE) PriceLevel {
    // Append at the tail: FIFO == price-time priority (arrival order is queue
    // order). The cached counter is updated in the same breath -- the ONLY
    // code paths that relink nodes also maintain total_qty_.
    void push_back(OrderNode* n) {
        n->prev = tail_;
        n->next = nullptr;
        if (tail_ == nullptr) {
            head_ = n;          // empty level: n becomes the front too
        } else {
            tail_->next = n;
        }
        tail_ = n;
        total_qty_ += n->qty;
    }

    // O(1) unlink of an arbitrary node via its own prev/next (no traversal --
    // the caller already holds the node, courtesy of the OrderIndex). Each
    // direction asks one question: who pointed AT n from this side, a node or
    // the level itself? Head/tail/only-node all fall out of the two forks.
    void remove(OrderNode* n) {
        if (n->prev != nullptr) {
            n->prev->next = n->next;
        } else {
            head_ = n->next;    // n was the front: the level repoints its head
        }
        if (n->next != nullptr) {
            n->next->prev = n->prev;
        } else {
            tail_ = n->prev;    // n was the back: the level repoints its tail
        }
        total_qty_ -= n->qty;
    }

    // O(1) read of the cached depth at this price.
    std::int32_t total_qty() const { return total_qty_; }

    bool empty() const { return head_ == nullptr; }

    // Oracle/fuzzer read: lets T18 walk the list and re-derive total_qty_
    // independently. Read-only; production code never iterates a level.
    const OrderNode* head() const { return head_; }

private:
    OrderNode*   head_      = nullptr;  // front of the FIFO (oldest order)
    OrderNode*   tail_      = nullptr;  // back of the FIFO (newest order)
    std::int32_t total_qty_ = 0;        // cached sum of every linked node's qty
};
