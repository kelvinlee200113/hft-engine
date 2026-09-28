// Fixed-size numeric record passed to the cold-path logger.
#pragma once

#include <cstddef>
#include <cstdint>

#include "spsc_ring.hpp"

// The tag defines the meaning of the three numeric payloads.
struct LogMessage {
    std::uint16_t tag;   // what kind of event (gap, dup, ...) — cold thread decodes
    std::uint16_t _pad;  // explicit pad to keep the 8 B payloads aligned
    std::uint64_t a;     // tag-defined numeric payloads
    std::uint64_t b;
    std::uint64_t c;
};
static_assert(sizeof(LogMessage) <= 32,
              "LogMessage must fit the 32 B budget (128 B padded ring slot)");

inline constexpr std::size_t LOG_RING_M = 1u << 12;
using LogRing = SPSCRingBuffer<LogMessage, LOG_RING_M>;

// Non-blocking hot-path enqueue; false indicates a full ring.
inline bool log_hot(LogRing& ring, const LogMessage& msg) {
    return ring.push(msg);
}
