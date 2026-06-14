// hft-engine-mvp — LogMessage + its SPSC ring alias (T15).
//
// Cold-path logging event. The hot path (LOB owner thread) records a tag + raw
// numbers into a fixed-size POD and pushes it into a dedicated log ring; the
// logger thread (T16) drains, formats, and writes stderr. NO strings, NO heap,
// NO formatting here — that is the whole point of the slowpath split (CONTEXT.md
// Cold Path / LogMessage). This is the SPSC ring's third user after MarketEvent.
#pragma once

#include <cstddef>
#include <cstdint>

#include "spsc_ring.hpp"

// Fixed-size, number-only log event. Widest-first packing like MarketEvent:
// 2 + 2 + 8 + 8 + 8 = 28 B, aligns up to 32. The cold thread renders text from
// `tag` + the three numeric payloads (a/b/c), so meaning is tag-defined.
struct LogMessage {
    std::uint16_t tag;   // what kind of event (gap, dup, ...) — cold thread decodes
    std::uint16_t _pad;  // explicit pad to keep the 8 B payloads aligned
    std::uint64_t a;     // tag-defined numeric payloads
    std::uint64_t b;
    std::uint64_t c;
};
static_assert(sizeof(LogMessage) <= 32,
              "LogMessage must fit the 32 B budget (128 B padded ring slot)");

// 4096 slots x 128 B padded slot = 512 KB. Sized so a bursty hot path can run
// well ahead of the cold logger before the ring backs up and drops start.
inline constexpr std::size_t LOG_RING_M = 1u << 12;
using LogRing = SPSCRingBuffer<LogMessage, LOG_RING_M>;

// Hot-path push: enqueue the message and report whether it landed. Pure SPSC
// push — no formatting, no allocation, no I/O, no blocking. `ring.push` returns
// false when the ring is full (it never waits), and that false IS the drop
// signal; the caller owns the drop counter (its own non-atomic, producer-local
// state), so log_hot itself stays branch-free and stateless.
inline bool log_hot(LogRing& ring, const LogMessage& msg) {
    return ring.push(msg);
}
