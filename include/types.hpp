// Shared low-level types and layout constants.
#pragma once

#include <cstddef>
#include <cstdint>

// The Apple M4 host uses 128-byte L1 cache lines; the Linux guest reports 64.
constexpr std::size_t CACHELINE = 128;

using OrderId = std::uint64_t;

enum class Side : std::uint8_t { Bid, Ask };

enum class BookUpdateResult : std::uint8_t {
    Applied, CrossingUnsupported, PoolExhausted, DuplicateOrderId,
    UnknownOrderId, InvalidInput
};

inline const char* book_update_result_name(BookUpdateResult result) {
    switch (result) {
        case BookUpdateResult::Applied: return "applied";
        case BookUpdateResult::CrossingUnsupported: return "crossing_unsupported";
        case BookUpdateResult::PoolExhausted: return "pool_exhausted";
        case BookUpdateResult::DuplicateOrderId: return "duplicate_order_id";
        case BookUpdateResult::UnknownOrderId: return "unknown_order_id";
        case BookUpdateResult::InvalidInput: return "invalid_input";
    }
    return "invalid_result";
}
