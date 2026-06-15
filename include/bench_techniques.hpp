#pragma once
// hft-engine-mvp — T26 technique kernels (single source per technique).
//
// Each of the six T26 techniques (a–f) lives here ONCE as a templated kernel,
// with the baseline and optimized variants selected by a template parameter —
// never copy-pasted into clone files (T26 acceptance criterion). The benchmark
// driver (src/bench_techniques.cpp) times both variants via the virtual-counter
// harness in bench_harness.hpp; the unit tests (src/test.cpp) lock the
// invariant that the two variants compute the SAME answer, only at different
// speed. Benchmark numbers themselves live in bench_results.md (VM-only).
#include <atomic>
#include <cstddef>
#include <cstdint>

#include "types.hpp"  // CACHELINE (T00: host=128)

#if defined(__aarch64__)
#include <arm_neon.h>
#endif

// --- (b) ring index wrap ----------------------------------------------------
// SPSC ring maps a monotonic sequence number to a slot index. With a power-of-2
// capacity, `seq & (N-1)` (Mask) is equivalent to `seq % N` (Modulo) but skips
// the hardware divide. This kernel is the single source for both variants.
enum class WrapMode { Mask, Modulo };

template <WrapMode M>
inline std::size_t ring_wrap(std::size_t seq, std::size_t n) {
    if constexpr (M == WrapMode::Mask) {
        return seq & (n - 1);  // valid only when n is a power of two
    } else {
        return seq % n;
    }
}

// --- (c) branch hints -------------------------------------------------------
// A stream processor with a hot path (common) and a rare cold path, modelling
// the ring's "full"/"empty" edge or a SequenceTracker gap. `[[likely]]` /
// `[[unlikely]]` only steer code layout (which arm is the fall-through), never
// the result, so both variants MUST compute the same sum. The cold path does
// real work so the compiler keeps an actual branch instead of folding to cmov.
enum class HintMode { None, Hinted };

inline long cold_branch_work(std::int32_t x) {
    long s = 0;
    for (int k = 0; k < 8; ++k) s += (x ^ k);  // deterministic, non-trivial
    return s;
}

template <HintMode H>
inline long process_branch_stream(const std::int32_t* data, std::size_t n) {
    long acc = 0;
    for (std::size_t i = 0; i < n; ++i) {
        if constexpr (H == HintMode::Hinted) {
            if (data[i] < 0) [[unlikely]] {
                acc += cold_branch_work(data[i]);
            } else [[likely]] {
                acc += data[i];
            }
        } else {
            if (data[i] < 0) {
                acc += cold_branch_work(data[i]);
            } else {
                acc += data[i];
            }
        }
    }
    return acc;
}

// --- (d) software prefetch --------------------------------------------------
// best-bid scan: walk the dense qty mirror downward, return the highest index
// with qty > 0 (sentinel -1 if none). The Prefetch variant issues
// `__builtin_prefetch` PREFETCH_DISTANCE elements ahead of the cursor;
// otherwise identical. Prefetch is a hint to the cache, never affects the
// result, so both variants must return the same index. Per-op mode: a full
// 1024-element scan clears the resolution floor.
enum class PrefetchMode { None, Prefetch };
inline constexpr int PREFETCH_DISTANCE = 16;  // elements ahead of the cursor

template <PrefetchMode P>
inline int scan_best_bid(const std::int32_t* qty, int n) {
    for (int i = n - 1; i >= 0; --i) {
        if constexpr (P == PrefetchMode::Prefetch) {
            // Descending scan → prefetch lower addresses; rw=0 (read),
            // locality=0 (streaming, no temporal reuse).
            __builtin_prefetch(&qty[i - PREFETCH_DISTANCE], 0, 0);
        }
        if (qty[i] > 0) return i;
    }
    return -1;  // NO_BID
}

// --- (e) ARM NEON vectorization (cut-lever) ---------------------------------
// Book depth = number of price levels with qty > 0 over the dense mirror. The
// scalar variant tests one level per iteration; the NEON variant uses
// `vcgtq_s32` to compare 4 int32 lanes at once, accumulating the per-lane
// 0xFFFFFFFF masks. Both must return the same count. One kernel, two variants
// via explicit specialization (the NEON one is ARM-only). `n` must be a
// multiple of 4 (MAX_LEVELS = 1024 is).
enum class SimdMode { Scalar, Neon };

template <SimdMode S>
inline int count_nonempty_levels(const std::int32_t* qty, int n);

template <>
inline int count_nonempty_levels<SimdMode::Scalar>(const std::int32_t* qty, int n) {
    int c = 0;
    for (int i = 0; i < n; ++i) c += (qty[i] > 0) ? 1 : 0;
    return c;
}

#if defined(__aarch64__)
template <>
inline int count_nonempty_levels<SimdMode::Neon>(const std::int32_t* qty, int n) {
    const int32x4_t vzero = vdupq_n_s32(0);
    int32x4_t       vacc  = vdupq_n_s32(0);
    for (int i = 0; i < n; i += 4) {
        const int32x4_t  v = vld1q_s32(&qty[i]);
        const uint32x4_t m = vcgtq_s32(v, vzero);  // 0xFFFFFFFF where qty > 0
        // subtract the per-lane mask (-1) → +1 per qty>0 lane.
        vacc = vsubq_s32(vacc, vreinterpretq_s32_u32(m));
    }
    return vaddvq_s32(vacc);  // horizontal sum across the 4 lanes
}
#endif  // __aarch64__

// --- (a) cache-line isolation (false sharing) -------------------------------
// Measured at CACHELINE = 128 (T00 host width; a 64-B guest report would
// under-pad — see the guest-vs-host note in the surrounding prose). Two
// sub-measurements, reported as one family.
//
// (a1) Two atomic counters hammered by two threads. Packed = both land on the
// same cache line, so the cores ping-pong exclusive ownership on every RMW
// (false sharing); Aligned = `alignas(CACHELINE)` gives each its own line.
template <bool Aligned> struct TwoCounters;
template <> struct TwoCounters<false> {
    std::atomic<std::uint64_t> a{0};
    std::atomic<std::uint64_t> b{0};
};
template <> struct TwoCounters<true> {
    alignas(CACHELINE) std::atomic<std::uint64_t> a{0};
    alignas(CACHELINE) std::atomic<std::uint64_t> b{0};
};

// (a2) Per-slot padding. A 24-B payload packed (multiple slots per line) vs
// padded to its own cache line. Two threads writing adjacent slots share a line
// in the packed layout (false sharing) but not when padded.
struct SlotPayload { std::uint64_t x, y, z; };  // 24 B
template <bool Padded> struct PaddedSlot;
template <> struct PaddedSlot<false> { SlotPayload p; };                    // packed
template <> struct PaddedSlot<true>  { alignas(CACHELINE) SlotPayload p; }; // one line each
