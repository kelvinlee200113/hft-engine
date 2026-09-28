// Formats numeric LogMessages on the logger thread.
#pragma once

#include <cstdint>
#include <cstdio>
#include <string>

#include "log_message.hpp"
#include "types.hpp"

enum class LogTag : std::uint16_t {
    SeqGap       = 1,  // a(=expected_seq) .. b(=received seq): missed window
    SeqDuplicate = 2,  // a(=expected_seq), b(=received dup seq)
    // stats snapshot (bit-packed, all fields bounded & small):
    //   a = ops/sec
    //   b = best_bid (low int32) | best_ask (high int32)  -- signed, -1 survives
    //   c = pool occupancy (21b) | active (21b<<21) | max_probe (21b<<42)
    Stats        = 3,
    // shutdown summary (unbounded counters -> NOT packed; two messages).
    //   _pad selects the half: 0 => a=rejected, b=drops, c=gaps
    //                          1 => a=dups,     b=max_probe, c=peak_pool
    Summary      = 4,
    // terminal book failure: a=result, b=event sequence, c=order ID
    BookApplyFailure = 5,
};

class ColdPathLogger {
public:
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
            // Inverse of the packing in Engine::run.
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
                              "SUMMARY dups=%llu max_probe=%llu peak_pool=%llu",
                              static_cast<unsigned long long>(m.a),
                              static_cast<unsigned long long>(m.b),
                              static_cast<unsigned long long>(m.c));
            }
            break;
        case LogTag::BookApplyFailure:
            std::snprintf(buf, sizeof(buf),
                          "BOOK_APPLY_FAILURE reason=%s seq=%llu order_id=%llu",
                          book_update_result_name(static_cast<BookUpdateResult>(m.a)),
                          static_cast<unsigned long long>(m.b),
                          static_cast<unsigned long long>(m.c));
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
