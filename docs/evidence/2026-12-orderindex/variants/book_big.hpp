// Single-thread-owned, fixed-capacity limit order book.
// Price levels are direct-indexed; best bid and ask are maintained incrementally.
#pragma once

#include <cstdint>
#include <optional>

#include "order_index.hpp"
#include "order_pool.hpp"
#include "price_level.hpp"
#include "types.hpp"

class LimitOrderBook {
public:
    static constexpr int MAX_LEVELS = 1024;

    // Sentinels sit outside the valid price range and lose their comparisons.
    static constexpr int NO_BID = -1;
    static constexpr int NO_ASK = MAX_LEVELS;

    // Bound the worst-case per-level total to int32_t.
    static constexpr std::int32_t QTY_MAX = 1000;
    static_assert(POOL_CAPACITY * QTY_MAX < INT32_MAX,
                  "worst-case one-level qty sum must fit int32_t");

    // A duplicate is detected before level or best-price state changes.
    [[gnu::always_inline]] bool add_order(Side side, int price_idx,
                                          std::int32_t qty, OrderId id) {
        return add_order_result(side, price_idx, qty, id) == BookUpdateResult::Applied;
    }

    BookUpdateResult add_order_result(Side side, int price_idx,
                                       std::int32_t qty, OrderId id) {
        if ((side != Side::Bid && side != Side::Ask) || price_idx < 0 ||
            price_idx >= MAX_LEVELS || qty < 1 || qty > QTY_MAX) {
            return BookUpdateResult::InvalidInput;
        }
        // Matching is out of scope, so reject crossing orders before allocation.
        if (side == Side::Bid ? price_idx >= best_ask_cache_
                              : price_idx <= best_bid_cache_) {
            ++rejected_crossings_;
            return BookUpdateResult::CrossingUnsupported;
        }
        // A dry pool is a capacity failure, not a policy rejection: the book can
        // no longer track this order at all. Counted separately so the caller can
        // tell "refused on purpose" from "ran out of room".
        OrderNode* node = pool_.acquire();
        if (node == nullptr) {
            // Preserve duplicate attribution even when no spare node exists.
            if (index_.find(id).has_value()) {
                ++dup_id_rejects_;
                return BookUpdateResult::DuplicateOrderId;
            }
            ++pool_exhausted_rejects_;
            return BookUpdateResult::PoolExhausted;
        }
        node->id        = id;
        node->qty       = qty;
        node->price_idx = price_idx;
        node->side      = side;
        if (!index_.insert(id, node)) {
            pool_.release(node);
            ++dup_id_rejects_;
            return BookUpdateResult::DuplicateOrderId;
        }
        PriceLevel& level =
            (side == Side::Bid ? bid_levels_ : ask_levels_)[price_idx];
        level.push_back(node);
        (side == Side::Bid ? bid_qty_ : ask_qty_)[price_idx] += qty;
        // A new order can only improve the current best price.
        if (side == Side::Bid) {
            if (price_idx > best_bid_cache_) best_bid_cache_ = price_idx;
        } else {
            if (price_idx < best_ask_cache_) best_ask_cache_ = price_idx;
        }
        return BookUpdateResult::Applied;
    }

    // Copy node state before returning it to the pool, then repair best price.
    [[gnu::always_inline]] bool cancel_order(OrderId id) {
        auto found = index_.find(id);
        if (!found.has_value()) {
            return false;
        }
        OrderNode* node = *found;
        index_.erase(id);
        const Side side      = node->side;
        const int  price_idx = node->price_idx;
        PriceLevel& level =
            (side == Side::Bid ? bid_levels_ : ask_levels_)[price_idx];
        level.remove(node);
        // Read quantity before release returns the node to the free list.
        (side == Side::Bid ? bid_qty_ : ask_qty_)[price_idx] -= node->qty;
        pool_.release(node);
        // Rescan only when cancellation emptied the cached-best level. Explicit
        // sentinel checks keep GCC's range analysis from considering -1 or 1024.
        if (side == Side::Bid) {
            if (best_bid_cache_ != NO_BID && price_idx == best_bid_cache_ &&
                bid_levels_[price_idx].empty()) {
                int i = best_bid_cache_ - 1;
                while (i >= 0 && bid_levels_[i].empty()) --i;
                best_bid_cache_ = i;
            }
        } else {
            if (best_ask_cache_ != NO_ASK && price_idx == best_ask_cache_ &&
                ask_levels_[price_idx].empty()) {
                int i = best_ask_cache_ + 1;
                while (i < MAX_LEVELS && ask_levels_[i].empty()) ++i;
                best_ask_cache_ = i;
            }
        }
        return true;
    }

    // O(1) production reads of the top of book.
    int best_bid_cached() const { return best_bid_cache_; }
    int best_ask_cached() const { return best_ask_cache_; }

    // How many adds bounced off the crossing check since construction.
    std::size_t rejected_crossings() const { return rejected_crossings_; }

    // Adds dropped because the pool had no free node. Nonzero means the book
    // has stopped tracking new orders and no longer mirrors the feed.
    std::size_t pool_exhausted_rejects() const { return pool_exhausted_rejects_; }

    // Adds rejected because the id was already live in the index.
    std::size_t dup_id_rejects() const { return dup_id_rejects_; }

    // Brute-force reference implementation for benchmarks and invariants.
    int scan_best(Side side) const {
        if (side == Side::Bid) {
            for (int i = MAX_LEVELS - 1; i >= 0; --i) {
                if (bid_qty_[i] > 0) return i;
            }
            return NO_BID;
        }
        for (int i = 0; i < MAX_LEVELS; ++i) {
            if (ask_qty_[i] > 0) return i;
        }
        return NO_ASK;
    }
    int best_bid_scan() const { return scan_best(Side::Bid); }
    int best_ask_scan() const { return scan_best(Side::Ask); }

    // Read-only hooks for tests and invariant checks.
    const PriceLevel& level(Side side, int price_idx) const {
        return (side == Side::Bid ? bid_levels_ : ask_levels_)[price_idx];
    }
    std::int32_t mirror_qty(Side side, int price_idx) const {
        return (side == Side::Bid ? bid_qty_ : ask_qty_)[price_idx];
    }
    std::optional<OrderHandle> debug_find(OrderId id) const {
        return index_.find(id);
    }
    std::size_t debug_probe_length(OrderId id) const {
        return index_.probe_length(id);
    }
    std::size_t index_active_count() const { return index_.active_count(); }
    std::size_t index_max_probe() const { return index_.max_probe_length(); }
    const OrderPool& pool() const { return pool_; }
    template <class Fn>
    bool debug_for_each_live(Fn&& fn) const {
        return index_.for_each_live(static_cast<Fn&&>(fn));
    }

    // Warm both sides before measurement; volatile prevents dead-read removal.
    void warmup() const {
        volatile std::int32_t sink = 0;
        for (int i = 0; i < MAX_LEVELS; ++i) {
            sink = sink + bid_levels_[i].total_qty();  // one cache line per level
            sink = sink + ask_levels_[i].total_qty();
            sink = sink + bid_qty_[i] + ask_qty_[i];
        }
    }

private:
    OrderPool                       pool_;
    OrderIndex<POOL_CAPACITY * 4>   index_;   // Load factor <= 0.5.
    PriceLevel bid_levels_[MAX_LEVELS];       // direct-indexed by price
    PriceLevel ask_levels_[MAX_LEVELS];
    // Dense mirrors make scans contiguous while PriceLevel retains its own sum.
    std::int32_t bid_qty_[MAX_LEVELS] = {};
    std::int32_t ask_qty_[MAX_LEVELS] = {};
    int best_bid_cache_ = NO_BID;             // max non-empty bid index
    int best_ask_cache_ = NO_ASK;             // min non-empty ask index
    std::size_t rejected_crossings_ = 0;      // crossing rejects since construction
    std::size_t pool_exhausted_rejects_ = 0;  // adds dropped on a dry pool
    std::size_t dup_id_rejects_ = 0;          // adds rejected on a duplicate id
};
