// hft-engine-mvp — shared low-level constants.
//
// Hoisted from spsc_ring.hpp when PriceLevel (T08) became the second user.
// T09/T10 may hoist OrderId/Side here too when they grow a second user.
#pragma once

#include <cstddef>

// Apple M4 P-core effective L1 cache line is 128 B (T00: host=128, guest reports 64;
// we pad to the host line, never the guest's report). Ring: keeps producer/consumer
// state off shared lines (false sharing). Book levels: one level = one line, no
// straddle, clean per-level benchmark attribution.
constexpr std::size_t CACHELINE = 128;
