// Seeded synthetic market-event generator. One allocation in the constructor
// (the live-id ledger); `next` is allocation-free. Disjoint price bands keep
// every add noncrossing without reading the book across threads.
#pragma once

#include <cstddef>
#include <cstdint>
#include <random>
#include <vector>

#include "limit_order_book.hpp"  // MAX_LEVELS, NO_BID, NO_ASK, QTY_MAX
#include "market_event.hpp"
#include "order_pool.hpp"        // POOL_CAPACITY

class MarketDataSimulator {
public:
    // Cancels drawn from a live-id ledger give the stream a steady state. A
    // uniform draw over every minted id would retire orders at 0.3 x (live /
    // minted) < 0.3 per event against 0.7 adds, so live count would grow
    // without bound and exhaust any fixed pool. Held under POOL_CAPACITY so
    // exhaustion stays a fault signal rather than the expected outcome.
    static constexpr std::size_t LIVE_TARGET = POOL_CAPACITY * 90 / 100;

    explicit MarketDataSimulator(std::uint64_t seed)
        : rng_(seed), live_(LIVE_TARGET) {}

    // Generate one deterministic event from the seeded RNG.
    MarketEvent next() {
        MarketEvent ev{};
        ev.seq = seq_++;

        // Follow the draw, except at the ledger's boundaries: nothing to cancel
        // when empty, and no room to add once at target.
        const bool want_cancel = !add_dist_(rng_);
        const bool do_cancel =
            live_count_ >= LIVE_TARGET || (want_cancel && live_count_ > 0);
        ev.op   = do_cancel ? MarketOp::Cancel : MarketOp::Add;
        ev.side = side_dist_(rng_) ? Side::Ask : Side::Bid;  // 50/50
        ev.qty  = qty_dist_(rng_);                           // [1, QTY_MAX]

        if (ev.op == MarketOp::Add) {
            const int price = draw_price(ev.side);
            ev.price_idx = static_cast<std::uint16_t>(price);
            ev.order_id  = order_id_++;
            live_[live_count_++] = ev.order_id;
        } else {
            // Every ledger ID was added successfully. Swap-and-pop keeps
            // cancellations valid and the draw O(1).
            std::uniform_int_distribution<std::size_t> pick(0, live_count_ - 1);
            const std::size_t idx = pick(rng_);
            ev.order_id  = live_[idx];
            live_[idx]   = live_[--live_count_];
            ev.price_idx = 0;  // unused for Cancel; the book looks up by id
        }
        return ev;
    }

    // Live ids the generator believes are resting; bounded by LIVE_TARGET.
    std::size_t live_count() const { return live_count_; }

private:
    // Bids and asks occupy disjoint halves of the price range.
    int draw_price(Side side) {
        const int middle = LimitOrderBook::MAX_LEVELS / 2;
        const int lo = side == Side::Bid ? 0 : middle;
        const int hi = side == Side::Bid ? middle - 1 : LimitOrderBook::MAX_LEVELS - 1;
        return std::uniform_int_distribution<int>(lo, hi)(rng_);
    }

    std::mt19937_64 rng_;
    std::vector<OrderId> live_;         // swap-and-pop ledger, sized once
    std::size_t          live_count_{0};
    std::uint64_t   seq_{0};       // bumps every event
    OrderId         order_id_{0};  // bumps only on Add (== count of minted orders)

    std::bernoulli_distribution         add_dist_{0.70};
    std::bernoulli_distribution         side_dist_{0.50};
    std::uniform_int_distribution<std::int32_t> qty_dist_{1, LimitOrderBook::QTY_MAX};
};
