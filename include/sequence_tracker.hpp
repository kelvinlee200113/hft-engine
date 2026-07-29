// hft-engine-mvp — SequenceTracker (T14).
//
// Single-threaded consumer-side integrity check that sits between ring.pop()
// and the LOB apply in the owner thread. It reads the monotonic `seq` field
// MarketDataSimulator (T13) stamps on every event and answers one question per
// event: is this the seq I expected next?
//
//   seq == expected_seq_  -> Process        (normal; advance expected_seq_)
//   seq <  expected_seq_  -> DropDuplicate   (already seen; drop, LOB unchanged)
//   seq >  expected_seq_  -> Gap             (missed events; count + cold-path log)
//
// A gap does not advance expected_seq_. The engine treats it as fatal and stops
// before applying later events; snapshot/retransmission recovery is out of scope.
//
// No atomics, no ring: it is exercised by feeding raw seq values, since the
// lossless in-order SPSC ring never produces gaps/dups in normal operation.
#pragma once

#include <cstdint>

class SequenceTracker {
public:
    enum class Action { Process, DropDuplicate, Gap };

    Action classify(std::uint64_t seq) {
        if (seq == expected_seq_) {  // in-order: the event we were waiting for
            ++expected_seq_;
            return Action::Process;
        }
        if (seq < expected_seq_) {  // already consumed: drop, LOB unchanged
            ++dup_count_;
            return Action::DropDuplicate;
        }
        // seq > expected_seq_: missed [expected_seq_, seq) — a gap.
        ++gap_count_;
        return Action::Gap;
    }

    std::uint64_t expected_seq() const { return expected_seq_; }
    std::uint64_t gap_count()    const { return gap_count_; }
    std::uint64_t dup_count()    const { return dup_count_; }

private:
    std::uint64_t expected_seq_ = 0;
    std::uint64_t gap_count_    = 0;
    std::uint64_t dup_count_    = 0;
};
