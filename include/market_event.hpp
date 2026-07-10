// hft-engine-mvp — MarketEvent + its SPSC ring alias.
//
// The fixed-size synthetic input event produced by MarketDataSimulator (T1) and
// consumed by the LOB-owner thread. POD, no heap, no variable-size payload — it
// is an in-process struct, NOT an exchange protocol packet (see CONTEXT.md).
#pragma once

#include <cstdint>

#include "spsc_ring.hpp"
#include "types.hpp"  // Side, OrderId

// Operation carried by a MarketEvent. Cancel reuses an OrderId minted by an
// earlier Add; only Add advances the simulator's order_id counter.
enum class MarketOp : std::uint8_t { Add, Cancel };

// Fields are ordered widest-first so the struct packs to exactly 32 B with no
// internal padding: 8 + 8 + 8 + 4 + 2 + 1 + 1 = 32. seq stamps every event (Add
// and Cancel) for the sequence tracker (T14); order_id names an order for
// cancel. send_tick is the T34 latency stamp: the event's INTENDED send time in
// raw virtual-counter ticks (coordinated-omission fix — scheduled time, never
// actual push time). 0 in free-run (unpaced) mode, where no schedule exists.
// The producer (Engine T1) stamps it; the simulator never touches it, so
// replay determinism is a pure function of the seed as before.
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

// The market-data ring the simulator publishes into. 1<<14 slots keeps the
// producer from starving the LOB-owner consumer under burst load.
inline constexpr std::size_t MARKET_RING_N = 1u << 14;
using MarketRing = SPSCRingBuffer<MarketEvent, MARKET_RING_N>;
