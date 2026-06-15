// hft-engine-mvp — ColdPathLogger (T15, cold side).
//
// Drains the log ring and turns fixed-size numeric LogMessages back into
// human-readable text. This runs on the logger thread (wired + core-pinned in
// T16), NEVER on the hot path — so formatting, heap, snprintf, and stderr I/O
// are all allowed here. That asymmetry is the entire point of the slowpath
// split: the hot path enqueues raw numbers; the cold path pays for the text.
#pragma once

#include <cstdint>
#include <cstdio>
#include <string>

#include "log_message.hpp"

// Tag vocabulary shared across the ring: the hot-path producer stamps it on the
// LogMessage, the cold renderer decodes it. First consumer is SequenceTracker
// (wired in T16): a gap or a dropped duplicate.
enum class LogTag : std::uint16_t {
    SeqGap       = 1,  // a(=expected_seq) .. b(=received seq): missed window
    SeqDuplicate = 2,  // a(=expected_seq), b(=received dup seq)
    // T17 stats snapshot (bit-packed, all fields bounded & small):
    //   a = ops/sec
    //   b = best_bid (low int32) | best_ask (high int32)  -- signed, -1 survives
    //   c = pool occupancy (21b) | active (21b<<21) | max_probe (21b<<42)
    Stats        = 3,
    // T17 shutdown summary (unbounded counters -> NOT packed; two messages).
    //   _pad selects the half: 0 => a=rejected, b=drops, c=gaps
    //                          1 => a=dups,     b=max_probe
    Summary      = 4,
};

class ColdPathLogger {
public:
    // Render one message to a human-readable line from its tag + numbers only.
    std::string render(const LogMessage& m);
};

inline std::string ColdPathLogger::render(const LogMessage& m) {
    char buf[128];
    switch (static_cast<LogTag>(m.tag)) {
        case LogTag::SeqGap:
            std::snprintf(buf, sizeof(buf),
                          "SEQ_GAP expected=%llu got=%llu",
                          static_cast<unsigned long long>(m.a),
                          static_cast<unsigned long long>(m.b));
            break;
        case LogTag::SeqDuplicate:
            std::snprintf(buf, sizeof(buf),
                          "SEQ_DUP expected=%llu got=%llu",
                          static_cast<unsigned long long>(m.a),
                          static_cast<unsigned long long>(m.b));
            break;
        case LogTag::Stats: {
            // Inverse of the hot-path packing (engine.hpp T2): undo each shift.
            const int bid = static_cast<std::int32_t>(m.b);
            const int ask = static_cast<std::int32_t>(m.b >> 32);
            const std::uint64_t occ = m.c & 0x1FFFFFull;
            const std::uint64_t act = (m.c >> 21) & 0x1FFFFFull;
            const std::uint64_t prb = (m.c >> 42) & 0x1FFFFFull;
            std::snprintf(
                buf, sizeof(buf),
                "STATS ops/s=%llu bid=%d ask=%d pool=%llu active=%llu max_probe=%llu",
                static_cast<unsigned long long>(m.a), bid, ask,
                static_cast<unsigned long long>(occ),
                static_cast<unsigned long long>(act),
                static_cast<unsigned long long>(prb));
            break;
        }
        case LogTag::Summary:
            if (m._pad == 0) {
                std::snprintf(buf, sizeof(buf),
                              "SUMMARY rejected=%llu drops=%llu gaps=%llu",
                              static_cast<unsigned long long>(m.a),
                              static_cast<unsigned long long>(m.b),
                              static_cast<unsigned long long>(m.c));
            } else {
                std::snprintf(buf, sizeof(buf),
                              "SUMMARY dups=%llu max_probe=%llu",
                              static_cast<unsigned long long>(m.a),
                              static_cast<unsigned long long>(m.b));
            }
            break;
        default:
            std::snprintf(buf, sizeof(buf),
                          "UNKNOWN tag=%u a=%llu b=%llu c=%llu",
                          static_cast<unsigned>(m.tag),
                          static_cast<unsigned long long>(m.a),
                          static_cast<unsigned long long>(m.b),
                          static_cast<unsigned long long>(m.c));
            break;
    }
    return std::string(buf);
}
