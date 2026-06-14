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
