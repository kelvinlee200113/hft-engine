// hft-engine-mvp — MarketDataSimulator (T1, the producer thread).
//
// Synthetic event generator: seeded PRNG in, MarketEvent stream out. Generation
// is allocation-free and never reads the LimitOrderBook cross-thread. Crossing
// avoidance is best-effort via a cheap SCALAR shadow of best bid/ask; the real
// add_order on the consumer thread is the authority that rejects any order that
// still crosses (the shadow may drift — see the one-way update in next()).
//
// User-dictated generation logic (T13): the hot-path producer is HITL per the
// PRD. Bodies below were dictated, not auto-authored.
#pragma once

#include <algorithm>  // std::max / std::min
#include <cstdint>
#include <random>

#include "limit_order_book.hpp"  // MAX_LEVELS, NO_BID, NO_ASK, QTY_MAX
#include "market_event.hpp"

class MarketDataSimulator {
public:
    explicit MarketDataSimulator(std::uint64_t seed) : rng_(seed) {}

    // Generate exactly one event. Deterministic for a given seed: rng_ is the
    // sole randomness source and every branch is a pure function of its draws.
    MarketEvent next() {
        MarketEvent ev{};
        ev.seq = seq_++;  // stamp every event (Add and Cancel) for the tracker

        // op: 70/30 Add:Cancel. A Cancel with an empty id space (nothing minted
        // yet) has no order to name, so it degrades to an Add.
        const bool want_cancel = !add_dist_(rng_);
        const bool can_cancel  = order_id_ > 0;
        ev.op   = (want_cancel && can_cancel) ? MarketOp::Cancel : MarketOp::Add;
        ev.side = side_dist_(rng_) ? Side::Ask : Side::Bid;  // 50/50
        ev.qty  = qty_dist_(rng_);                           // [1, QTY_MAX]

        if (ev.op == MarketOp::Add) {
            const int price = draw_price(ev.side);
            ev.price_idx = static_cast<std::uint16_t>(price);
            ev.order_id  = order_id_++;  // mint fresh
            // One-way shadow tighten: best bid ratchets up, best ask down. We
            // never widen on cancel — that would need the next-best level, i.e.
            // a per-level mirror, which is out of scope. Drift is accepted.
            if (ev.side == Side::Bid)
                shadow_best_bid_ = std::max(shadow_best_bid_, price);
            else
                shadow_best_ask_ = std::min(shadow_best_ask_, price);
        } else {
            // Blind uniform pick over every id ever minted. Already-cancelled or
            // never-live ids get rejected by cancel_order (unknown id) — no
            // silent loss, and no growing live-set container to track them.
            std::uniform_int_distribution<OrderId> pick(0, order_id_ - 1);
            ev.order_id  = pick(rng_);
            ev.price_idx = 0;  // unused for Cancel; the book looks up by id
        }
        return ev;
    }

private:
    // Draw a price biased to NOT cross, using the scalar shadow. Legal window is
    // [0, ask) for a bid and (bid, MAX_LEVELS) for an ask; sentinels make the
    // empty-side case fall out (NO_BID=-1, NO_ASK=MAX_LEVELS). When the window
    // collapses (e.g. best ask wedged at level 0) we draw from the full range
    // and let the book reject the crosser.
    int draw_price(Side side) {
        int lo, hi;  // inclusive
        if (side == Side::Bid) {
            lo = 0;
            hi = shadow_best_ask_ - 1;
        } else {
            lo = shadow_best_bid_ + 1;
            hi = LimitOrderBook::MAX_LEVELS - 1;
        }
        if (lo > hi) {  // collapsed window — fall back to full range
            lo = 0;
            hi = LimitOrderBook::MAX_LEVELS - 1;
        }
        return std::uniform_int_distribution<int>(lo, hi)(rng_);
    }

    std::mt19937_64 rng_;
    std::uint64_t   seq_{0};       // bumps every event
    OrderId         order_id_{0};  // bumps only on Add (== count of minted orders)
    int shadow_best_bid_{LimitOrderBook::NO_BID};  // -1
    int shadow_best_ask_{LimitOrderBook::NO_ASK};  // MAX_LEVELS

    std::bernoulli_distribution         add_dist_{0.70};
    std::bernoulli_distribution         side_dist_{0.50};
    std::uniform_int_distribution<std::int32_t> qty_dist_{1, LimitOrderBook::QTY_MAX};
};
