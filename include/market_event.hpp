// Fixed-size event passed from the simulator to the book-owner thread.
#pragma once

#include <cstdint>

#include "spsc_ring.hpp"
#include "types.hpp"

// Cancel refers to an ID minted by an earlier Add.
enum class MarketOp : std::uint8_t { Add, Cancel };

// Widest-first field order keeps the payload within 32 bytes. send_tick stores
// intended send time for paced latency runs and is zero in free-run mode.
struct MarketEvent {
    std::uint64_t seq;        // monotonic, per emitted event (NOT per order)
    OrderId       order_id;   // monotonic, per minted order
    std::uint64_t send_tick;  // intended send time (raw ticks); 0 = free-run
    std::int32_t  qty;        // [1, QTY_MAX], matches PriceLevel::total_qty_ width
    std::uint16_t price_idx;  // [0, MAX_LEVELS)
    MarketOp      op;         // Add | Cancel
    Side          side;       // Bid | Ask
};
static_assert(sizeof(MarketEvent) <= 32,
              "MarketEvent must fit the 32 B budget (128 B padded ring slot)");

inline constexpr std::size_t MARKET_RING_N = 1u << 14;
using MarketRing = SPSCRingBuffer<MarketEvent, MARKET_RING_N>;
