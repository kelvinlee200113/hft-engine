// Single-producer / single-consumer lock-free ring buffer.
// Exactly one thread may push, exactly one (different) thread may pop.
#pragma once

#include <atomic>
#include <cstddef>

#include "types.hpp"

// Cached positions avoid a peer-sequence load on the common path. The uncached
// variant exists for benchmarks and keeps the same queue semantics.
template <typename T, std::size_t N, bool UseCachedPosition = true>
class SPSCRingBuffer {
    static_assert((N & (N - 1)) == 0, "N must be power of 2");

    static constexpr std::size_t MASK = N - 1;  // fast wrap: index & MASK == index % N

    struct alignas(CACHELINE) Slot {
        T value{};  // Avoids a GCC false positive on the uncached path.
    };

    alignas(CACHELINE) std::atomic<std::size_t> producer_seq_{0};  // total pushes ever
    alignas(CACHELINE) std::atomic<std::size_t> consumer_seq_{0};  // total pops ever
    // Each cache is private to its owning thread.
    alignas(CACHELINE) std::size_t cached_consumer_{0};  // producer-only: last seen consumer_seq_
    alignas(CACHELINE) std::size_t cached_producer_{0};  // consumer-only: last seen producer_seq_
    alignas(CACHELINE) Slot slots_[N];

public:
    // False only if full (N items already queued).
    bool push(const T& val) {
        // The producer is the only writer of producer_seq_.
        const std::size_t head = producer_seq_.load(std::memory_order_relaxed);
        if constexpr (UseCachedPosition) {
            // Refresh the consumer position only when the cache says full.
            if (head - cached_consumer_ >= N) {
                cached_consumer_ = consumer_seq_.load(std::memory_order_acquire);
                if (head - cached_consumer_ >= N) {
                    return false;  // actually full
                }
            }
        } else {
            if (head - consumer_seq_.load(std::memory_order_acquire) >= N) {
                return false;
            }
        }
        slots_[head & MASK].value = val;
        // Publishes the slot write to the consumer's acquire load.
        producer_seq_.store(head + 1, std::memory_order_release);
        return true;
    }

    // False only if empty.
    bool pop(T& out) {
        // The consumer is the only writer of consumer_seq_.
        const std::size_t tail = consumer_seq_.load(std::memory_order_relaxed);
        if constexpr (UseCachedPosition) {
            // Refresh the producer position only when the cache says empty.
            if (tail == cached_producer_) {
                cached_producer_ = producer_seq_.load(std::memory_order_acquire);
                if (tail == cached_producer_) {
                    return false;  // actually empty
                }
            }
        } else {
            if (tail == producer_seq_.load(std::memory_order_acquire)) {
                return false;
            }
        }
        out = slots_[tail & MASK].value;
        // Publishes slot reuse to the producer's acquire load.
        consumer_seq_.store(tail + 1, std::memory_order_release);
        return true;
    }
};
