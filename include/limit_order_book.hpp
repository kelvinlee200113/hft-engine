// hft-engine-mvp — LimitOrderBook (T10)
//
// The single-threaded book: composes OrderPool (T07) + PriceLevel[] (T08) +
// OrderIndex (T09) behind add/cancel, with an incrementally-maintained best
// bid/ask cache. Direct-indexed price axis: index 0 = lowest price. One thread
// owns the book by design; concurrency lives at the SPSC ring boundaries.
//
#pragma once

#include <cassert>
#include <cstdint>
#include <optional>

#include "order_index.hpp"
#include "order_pool.hpp"
#include "price_level.hpp"
#include "types.hpp"

class LimitOrderBook {
public:
    static constexpr int MAX_LEVELS = 1024;

    // Empty-book sentinels sit on the LOSING side of each side's comparison:
    // any real index beats NO_BID in `>`, beats NO_ASK in `<` -- so the
    // empty-book case needs no branch of its own. Signed int is forced: -1
    // in a size_t would wrap and poison every comparison.
    static constexpr int NO_BID = -1;
    static constexpr int NO_ASK = MAX_LEVELS;

    // Largest single-order quantity the simulator/fuzzer will generate.
    // Worst case every pool node rests on ONE level at QTY_MAX; the assert
    // proves at compile time that the int32 level sums cannot overflow.
    static constexpr std::int32_t QTY_MAX = 1000;
    static_assert(POOL_CAPACITY * QTY_MAX < INT32_MAX,
                  "worst-case one-level qty sum must fit int32_t");

    // ---- hot path (user-dictated bodies) ----

    // Pipeline order is the unwind story: index_.insert IS the duplicate
    // check, and it runs before any level/cache mutation -- so the only
    // cleanup a duplicate needs is releasing the just-acquired node.
    [[gnu::always_inline]] bool add_order(Side side, int price_idx,
                                          std::int32_t qty, OrderId id) {
        assert(0 <= price_idx && price_idx < MAX_LEVELS);
#ifdef NDEBUG
        // Release twin of the assert (spec's __builtin_assume is clang-only;
        // this is the GCC idiom): hands the optimizer the same range fact.
        if (!(0 <= price_idx && price_idx < MAX_LEVELS)) __builtin_unreachable();
#endif
        // Crossing = would match, and matching is out of scope (CONTEXT.md).
        // Reject BEFORE acquiring: the unwind is nothing. Sentinels make the
        // empty-other-side case fall out free: no bid reaches NO_ASK=1024,
        // no ask reaches NO_BID=-1.
        if (side == Side::Bid ? price_idx >= best_ask_cache_
                              : price_idx <= best_bid_cache_) {
            ++rejected_crossings_;
            return false;
        }
        OrderNode* node = pool_.acquire();
        if (node == nullptr) {
            return false;  // pool exhausted -- explicit reject, no silent loss
        }
        node->id        = id;
        node->qty       = qty;
        node->price_idx = price_idx;  // the node carries what its teardown needs
        node->side      = side;
        if (!index_.insert(id, node)) {
            pool_.release(node);  // duplicate id -- one-step unwind
            return false;
        }
        PriceLevel& level =
            (side == Side::Bid ? bid_levels_ : ask_levels_)[price_idx];
        level.push_back(node);
        (side == Side::Bid ? bid_qty_ : ask_qty_)[price_idx] += qty;  // mirror sync
        // A new order can only IMPROVE the best; sentinels lose automatically.
        if (side == Side::Bid) {
            if (price_idx > best_bid_cache_) best_bid_cache_ = price_idx;
        } else {
            if (price_idx < best_ask_cache_) best_ask_cache_ = price_idx;
        }
        return true;
    }

    // find -> erase -> level remove -> release -> cache repair. The node's
    // fields are copied to locals BEFORE release: once released, that memory
    // belongs to the free list. Cache repair runs AFTER the level removal --
    // its trigger is "the cached-best level is now empty", which cannot be
    // observed before the node leaves the level.
    [[gnu::always_inline]] bool cancel_order(OrderId id) {
        auto found = index_.find(id);
        if (!found.has_value()) {
            return false;  // unknown id -- explicit reject, no silent loss
        }
        OrderNode* node = *found;
        index_.erase(id);
        const Side side      = node->side;       // locals: node dies at release
        const int  price_idx = node->price_idx;
        PriceLevel& level =
            (side == Side::Bid ? bid_levels_ : ask_levels_)[price_idx];
        level.remove(node);
        // Mirror sync BEFORE release: after release the node belongs to the
        // free list and node->qty is unreadable (use-after-free).
        (side == Side::Bid ? bid_qty_ : ask_qty_)[price_idx] -= node->qty;
        pool_.release(node);
        // Repair only if the cancelled order's level WAS the best and is now
        // empty. Walk inward from the stale index; falling off the end lands
        // exactly on the sentinel (-1 / MAX_LEVELS) -- no special case.
        // The sentinel exclusion (cache != NO_*) is logically redundant -- a
        // node's price_idx is always a real level -- but the compiler cannot
        // see that invariant across the pool store/load: without it, GCC's
        // range analysis proves a path indexing levels[-1] / levels[1024]
        // (-Werror=array-bounds). One predictable compare buys a provably
        // in-bounds subscript.
        if (side == Side::Bid) {
            if (best_bid_cache_ != NO_BID && price_idx == best_bid_cache_ &&
                bid_levels_[price_idx].empty()) {
                int i = best_bid_cache_ - 1;
                while (i >= 0 && bid_levels_[i].empty()) --i;
                best_bid_cache_ = i;  // i == -1 == NO_BID when the side ran dry
            }
        } else {
            if (best_ask_cache_ != NO_ASK && price_idx == best_ask_cache_ &&
                ask_levels_[price_idx].empty()) {
                int i = best_ask_cache_ + 1;
                while (i < MAX_LEVELS && ask_levels_[i].empty()) ++i;
                best_ask_cache_ = i;  // i == MAX_LEVELS == NO_ASK when dry
            }
        }
        return true;
    }

    // O(1) production reads of the top of book.
    int best_bid_cached() const { return best_bid_cache_; }
    int best_ask_cached() const { return best_ask_cache_; }

    // How many adds bounced off the crossing check since construction.
    std::size_t rejected_crossings() const { return rejected_crossings_; }

    // ---- benchmark/oracle only -- NEVER in the production update flow ----
    // Brute-force truth over the dense mirror: bids walk down from the top
    // (best bid = MAX non-empty), asks walk up from 0 (best ask = MIN).
    // Finding nothing lands on the side's sentinel.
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

    // T18 fuzzer oracle accessors: read-only views into the composed parts so
    // the invariant checks can cross-examine them. None of these appear in
    // the production update flow.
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

    // Benchmark setup: pre-faults/warms both side arrays and mirrors so the
    // first measured op doesn't pay cold-page costs. volatile sink defeats
    // dead-read elimination.
    void warmup() const {
        volatile std::int32_t sink = 0;
        for (int i = 0; i < MAX_LEVELS; ++i) {
            sink += bid_levels_[i].total_qty();  // one cache line per level
            sink += ask_levels_[i].total_qty();
            sink += bid_qty_[i] + ask_qty_[i];
        }
    }

private:
    OrderPool                       pool_;
    OrderIndex<POOL_CAPACITY * 2>   index_;   // load factor <= 0.5 (T09)
    PriceLevel bid_levels_[MAX_LEVELS];       // direct-indexed by price
    PriceLevel ask_levels_[MAX_LEVELS];
    // ADR-0001 dense mirrors: same per-level sums the PriceLevels carry, but
    // contiguous (4 KB/side, 32 lines) instead of embedded at stride 128
    // (128 KB/side, 1 lane per 2 lines, SIMD-dead). Scans read HERE; the
    // levels' own counters still serve empty(). Synced by exactly two stores:
    // add_order += and cancel_order -=.
    std::int32_t bid_qty_[MAX_LEVELS] = {};
    std::int32_t ask_qty_[MAX_LEVELS] = {};
    int best_bid_cache_ = NO_BID;             // max non-empty bid index
    int best_ask_cache_ = NO_ASK;             // min non-empty ask index
    std::size_t rejected_crossings_ = 0;      // crossing rejects since construction
};
