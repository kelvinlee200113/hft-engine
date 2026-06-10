// hft-engine-mvp — Day 1 single-thread self-test for SPSCRingBuffer.
//
// Build:  g++ -O3 -march=native -std=c++20 main.cpp -o hft_main
#include "spsc_ring.hpp"

#include <cstdio>

// Single-thread self-test: push until full, pop until empty, check FIFO order.
int main() {
    SPSCRingBuffer<int, 4> ring;  // capacity = 4 slots
    int failures = 0;

    for (int i = 0; i < 4; ++i) {
        if (!ring.push(i)) { std::printf("FAIL: push(%d) should succeed\n", i); ++failures; }
    }
    if (ring.push(99)) { std::printf("FAIL: push into full ring should fail\n"); ++failures; }

    for (int i = 0; i < 4; ++i) {
        int out = -1;
        if (!ring.pop(out)) { std::printf("FAIL: pop #%d should succeed\n", i); ++failures; }
        else if (out != i) { std::printf("FAIL: expected %d, got %d\n", i, out); ++failures; }
    }
    int out = -1;
    if (ring.pop(out)) { std::printf("FAIL: pop from empty ring should fail\n"); ++failures; }

    if (failures == 0) std::printf("T03 OK: single-thread push/pop round-trip correct\n");
    return failures == 0 ? 0 : 1;
}
