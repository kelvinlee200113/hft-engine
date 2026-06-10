// hft-engine-mvp — GoogleTest suite for SPSCRingBuffer.
//
// Ported from the Day-1 hand-rolled CHECK-macro tests (spsc_unit_test.cpp) and
// the 1P/1C multithreaded stress (spsc_test.cpp). The 10M MT case doubles as
// the TSAN ordering gate: `./build-tsan/hft_test` must run clean.
#include "spsc_ring.hpp"

#include <gtest/gtest.h>

#include <cstddef>
#include <cstdlib>
#include <thread>

// --- Single-thread edge behavior (ported from spsc_unit_test.cpp) -----------

// (1) pop() on an empty ring returns false.
TEST(SpscRing, PopEmptyReturnsFalse) {
    SPSCRingBuffer<int, 4> ring;
    int out = -1;
    EXPECT_FALSE(ring.pop(out));
}

// (2) push() on a full ring returns false (no silent overwrite).
TEST(SpscRing, PushFullReturnsFalse) {
    SPSCRingBuffer<int, 4> ring;
    for (int i = 0; i < 4; ++i) EXPECT_TRUE(ring.push(i));  // fill to capacity
    EXPECT_FALSE(ring.push(99));                            // full -> reject
}

// (3) Capacity-1 corner case: full after one push, empty after one pop.
TEST(SpscRing, CapacityOne) {
    SPSCRingBuffer<int, 1> ring;    // smallest power-of-2 capacity
    EXPECT_TRUE(ring.push(7));      // 1 slot now occupied -> full
    EXPECT_FALSE(ring.push(8));     // full after a single push
    int out = -1;
    EXPECT_TRUE(ring.pop(out));
    EXPECT_EQ(out, 7);
    EXPECT_FALSE(ring.pop(out));    // empty after a single pop
}

// (4) Wrap-around: push/pop across the N->0 index boundary many times.
TEST(SpscRing, WrapAround) {
    SPSCRingBuffer<int, 4> ring;
    int next = 0, expected = 0, out = -1;
    for (int round = 0; round < 100; ++round) {       // 100 * 3 = 300 items >> N=4
        for (int k = 0; k < 3; ++k) EXPECT_TRUE(ring.push(next++));
        for (int k = 0; k < 3; ++k) {
            EXPECT_TRUE(ring.pop(out));
            EXPECT_EQ(out, expected++);               // FIFO holds across each wrap
        }
    }
}

// (5) FIFO order is preserved.
TEST(SpscRing, FifoOrder) {
    SPSCRingBuffer<int, 8> ring;
    for (int i = 0; i < 8; ++i) EXPECT_TRUE(ring.push(i));
    for (int i = 0; i < 8; ++i) {
        int out = -1;
        EXPECT_TRUE(ring.pop(out));
        EXPECT_EQ(out, i);
    }
}

// --- Multithreaded 1P/1C stress (ported from spsc_test.cpp) -----------------
//
// Sends 0..M-1 producer -> consumer. The consumer knows exactly what it should
// receive next, so ANY loss, duplication, or tearing breaks the strict sequence.
// Under the TSAN build this is the ordering gate; functional asserts alone
// cannot catch a missing acquire/release, but TSAN can.
TEST(SpscRing, MtRoundTripFifo) {
    constexpr std::size_t N = 1024;            // ring capacity
    std::size_t M = 1'000'000;                 // default items (M >> N => heavy slot reuse)
    if (const char* env = std::getenv("SPSC_MT_ITERS")) {  // heavy-gate override, e.g. 10M
        M = static_cast<std::size_t>(std::strtoull(env, nullptr, 10));
    }

    SPSCRingBuffer<std::size_t, N> ring;
    bool ok = true;

    std::thread consumer([&] {
        for (std::size_t expected = 0; expected < M; ++expected) {
            std::size_t got;
            while (!ring.pop(got)) { /* spin while empty */ }
            if (got != expected) { ok = false; break; }
        }
    });

    for (std::size_t i = 0; i < M; ++i) {
        while (!ring.push(i)) { /* spin while full */ }
    }
    consumer.join();

    EXPECT_TRUE(ok) << "FIFO sequence broken: loss, duplication, or tearing";
}

// main() is provided by GTest::gtest_main (linked in CMakeLists.txt).
