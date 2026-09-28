// Consumer-side sequence check. Gaps do not advance the expected sequence;
// duplicates are counted and dropped.
#pragma once

#include <cstdint>

class SequenceTracker {
public:
    enum class Action { Process, DropDuplicate, Gap };

    Action classify(std::uint64_t seq) {
        if (seq == expected_seq_) {
            ++expected_seq_;
            return Action::Process;
        }
        if (seq < expected_seq_) {
            ++dup_count_;
            return Action::DropDuplicate;
        }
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
