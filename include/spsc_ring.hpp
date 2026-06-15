// hft-engine-mvp — SPSCRingBuffer (header-only template).
//
// Single-producer / single-consumer lock-free ring buffer.
// Exactly one thread may push, exactly one (different) thread may pop.
//
// NOTE (T04 pending): the atomics below still use DEFAULT seq_cst ordering as a
// placeholder. T04 replaces them with minimal acquire/release + relaxed self-reads
// and adds the cached-position optimization. The MT round-trip test (spsc_test.cpp)
// guards correctness across that change.
#pragma once

#include <atomic>
#include <cstddef>

#include "types.hpp"  // CACHELINE (hoisted in T08; padding keeps P/C state off shared lines)

// UseCachedPosition gates the Disruptor cached-sequence optimization. Default
// true = production behavior (consult a private cache of the other side's
// position, paying the cross-core acquire-load only on a cache miss). The
// benchmark (T26 technique f) instantiates false to measure the contended cost
// of always doing the acquire-load. The false path is still fully correct — it
// just skips the cache — so the existing TSAN ordering oracle still guards the
// default-true engine path.
template <typename T, std::size_t N, bool UseCachedPosition = true>
class SPSCRingBuffer {
    static_assert((N & (N - 1)) == 0, "N must be power of 2");

    static constexpr std::size_t MASK = N - 1;  // fast wrap: index & MASK == index % N

    struct alignas(CACHELINE) Slot {
        T value{};  // default-init: harmless one-time cost, silences a g++
                    // -Wmaybe-uninitialized false positive on the no-cache path
    };

    alignas(CACHELINE) std::atomic<std::size_t> producer_seq_{0};  // total pushes ever
    alignas(CACHELINE) std::atomic<std::size_t> consumer_seq_{0};  // total pops ever
    // Private, non-atomic caches of the OTHER side's position (Disruptor cached-sequence
    // optimization). Each is touched only by its owning thread, so no synchronization is
    // needed on them; they let the hot path skip the cross-core acquire-load in the common
    // case, refreshing only when the cache says the op cannot proceed.
    alignas(CACHELINE) std::size_t cached_consumer_{0};  // producer-only: last seen consumer_seq_
    alignas(CACHELINE) std::size_t cached_producer_{0};  // consumer-only: last seen producer_seq_
    alignas(CACHELINE) Slot slots_[N];

public:
    // False only if full (N items already queued).
    bool push(const T& val) {
        // Own counter: relaxed — the producer is the only writer, sees its own writes.
        const std::size_t head = producer_seq_.load(std::memory_order_relaxed);
        if constexpr (UseCachedPosition) {
            // Check the cheap private cache first. Only when it says "full" do we pay for the
            // cross-core acquire-load of consumer_seq_ (slot-free edge: pairs with the
            // consumer's release store, so we never overwrite a slot it is still reading).
            if (head - cached_consumer_ >= N) {
                cached_consumer_ = consumer_seq_.load(std::memory_order_acquire);  // rare refresh
                if (head - cached_consumer_ >= N) {
                    return false;  // actually full
                }
            }
        } else {
            // No cache: pay the cross-core acquire-load of consumer_seq_ on every push.
            if (head - consumer_seq_.load(std::memory_order_acquire) >= N) {
                return false;  // actually full
            }
        }
        slots_[head & MASK].value = val;  // (A) write data
        // Data-publish edge (publish): release ensures (A) is visible before the
        // consumer's acquire-load of producer_seq_ observes this new value.
        producer_seq_.store(head + 1, std::memory_order_release);  // (B) announce
        return true;
    }

    // False only if empty.
    bool pop(T& out) {
        // Own counter: relaxed — the consumer is the only writer.
        const std::size_t tail = consumer_seq_.load(std::memory_order_relaxed);
        if constexpr (UseCachedPosition) {
            // Cheap private cache first. Only when it says "empty" do we pay for the cross-core
            // acquire-load of producer_seq_ (data-publish edge: pairs with the producer's
            // release store, so the slot write (A) is visible before we read the slot below).
            if (tail == cached_producer_) {
                cached_producer_ = producer_seq_.load(std::memory_order_acquire);  // rare refresh
                if (tail == cached_producer_) {
                    return false;  // actually empty
                }
            }
        } else {
            // No cache: pay the cross-core acquire-load of producer_seq_ on every pop.
            if (tail == producer_seq_.load(std::memory_order_acquire)) {
                return false;  // actually empty
            }
        }
        out = slots_[tail & MASK].value;  // read data (guaranteed visible)
        // Slot-free edge (publish): release tells the producer this slot is now free.
        consumer_seq_.store(tail + 1, std::memory_order_release);
        return true;
    }
};
