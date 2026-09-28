#pragma once

#include <cstdint>

#include "engine.hpp"

// Benchmark success requires every offered event to mutate the book once.
// Dropped cold-path telemetry is reported separately; it is not market loss.
inline bool benchmark_lossless(const EngineResult& r, std::uint64_t expected) {
    return r.status == EngineStatus::Completed &&
           r.book_failure == BookUpdateResult::Applied &&
           r.events_emitted == expected && r.events_received == expected &&
           r.events_applied == expected && r.gap_count == 0 && r.dup_count == 0 &&
           r.rejected_crossings == 0 && r.pool_exhausted_drops == 0 &&
           r.dup_id_drops == 0;
}
