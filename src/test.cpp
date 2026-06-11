// hft-engine-mvp — GoogleTest suite for SPSCRingBuffer.
//
// Ported from the Day-1 hand-rolled CHECK-macro tests (spsc_unit_test.cpp) and
// the 1P/1C multithreaded stress (spsc_test.cpp). The 10M MT case doubles as
// the TSAN ordering gate: `./build-tsan/hft_test` must run clean.
#include "order_pool.hpp"
#include "price_level.hpp"
#include "spsc_ring.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <set>
#include <thread>
#include <vector>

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

// --- OrderPool (T07) --------------------------------------------------------
//
// Tracer bullet: a fresh pool must hand out a real node. Proves the whole path
// is alive -- slab allocated, free list built, acquire() pops the head.
TEST(OrderPool, AcquireFromFreshPoolReturnsNonNull) {
    OrderPool pool;
    EXPECT_NE(pool.acquire(), nullptr);
}

// A released node is handed straight back out (LIFO reuse). Pins the core
// round-trip semantic: release(n) makes n available again.
TEST(OrderPool, ReleasedNodeIsHandedBackOut) {
    OrderPool pool;
    OrderNode* a = pool.acquire();
    pool.release(a);
    OrderNode* b = pool.acquire();
    EXPECT_EQ(a, b);
}

// Exhaustion + no-aliasing: exactly POOL_CAPACITY distinct nodes come out, then
// the pool reports empty. Strongest guard in the suite -- a free-list refactor
// that double-links a node or miscounts the slab would trip this.
TEST(OrderPool, ExhaustsAtCapacityWithDistinctNodes) {
    OrderPool pool;
    std::set<OrderNode*> seen;
    for (std::size_t i = 0; i < POOL_CAPACITY; ++i) {
        OrderNode* n = pool.acquire();
        ASSERT_NE(n, nullptr) << "exhausted early at i=" << i;
        EXPECT_TRUE(seen.insert(n).second) << "duplicate node at i=" << i;
    }
    EXPECT_EQ(pool.acquire(), nullptr);  // one past capacity -> exhausted
}

// No leak: draining, releasing everything, and draining again yields the full
// capacity a second time. Proves release() truly returns nodes to circulation
// (capacity is invariant under release order; only the count matters).
TEST(OrderPool, ReleasingAllRestoresFullCapacity) {
    OrderPool pool;
    std::vector<OrderNode*> nodes;
    nodes.reserve(POOL_CAPACITY);
    for (std::size_t i = 0; i < POOL_CAPACITY; ++i) {
        OrderNode* n = pool.acquire();
        ASSERT_NE(n, nullptr);
        nodes.push_back(n);
    }
    ASSERT_EQ(pool.acquire(), nullptr);          // drained
    for (OrderNode* n : nodes) pool.release(n);  // give them all back
    for (std::size_t i = 0; i < POOL_CAPACITY; ++i) {
        EXPECT_NE(pool.acquire(), nullptr) << "short at i=" << i;
    }
    EXPECT_EQ(pool.acquire(), nullptr);          // exactly capacity restored
}

// Single contiguous slab -> pointer stability for the LOB lifetime (T10 stores
// OrderHandle = OrderNode*). The min/max handed-out addresses span exactly
// (N-1) node strides; combined with distinctness, that means zero gaps -> one
// contiguous block, never relocated.
TEST(OrderPool, NodesLiveInOneContiguousSlab) {
    OrderPool pool;
    std::vector<OrderNode*> nodes;
    nodes.reserve(POOL_CAPACITY);
    for (std::size_t i = 0; i < POOL_CAPACITY; ++i) {
        OrderNode* n = pool.acquire();
        ASSERT_NE(n, nullptr);
        nodes.push_back(n);
    }
    auto [lo_it, hi_it] = std::minmax_element(nodes.begin(), nodes.end());
    auto lo = reinterpret_cast<std::uintptr_t>(*lo_it);
    auto hi = reinterpret_cast<std::uintptr_t>(*hi_it);
    EXPECT_EQ(hi - lo, static_cast<std::uintptr_t>((POOL_CAPACITY - 1) * sizeof(OrderNode)));
}

// --- PriceLevel (T08) -------------------------------------------------------
//
// Tracer bullet: a fresh level is empty; pushing one node makes total_qty()
// report that node's qty. Proves the path end-to-end -- header exists, the
// intrusive link wires up, the cached counter accumulates.
TEST(PriceLevel, FreshLevelIsEmptyAndPushOneAccumulatesQty) {
    OrderPool pool;
    PriceLevel level;
    EXPECT_TRUE(level.empty());
    EXPECT_EQ(level.total_qty(), 0);

    OrderNode* a = pool.acquire();
    ASSERT_NE(a, nullptr);
    a->id   = 7;
    a->qty  = 200;
    a->side = Side::Bid;
    level.push_back(a);

    EXPECT_FALSE(level.empty());
    EXPECT_EQ(level.total_qty(), 200);
}

// Pushing N orders accumulates the sum of their quantities in the cached
// counter (no traversal on read -- the level maintains the note incrementally).
TEST(PriceLevel, PushThreeAccumulatesSumOfQtys) {
    OrderPool pool;
    PriceLevel level;
    const std::int32_t qtys[] = {200, 50, 100};
    for (std::int32_t q : qtys) {
        OrderNode* n = pool.acquire();
        ASSERT_NE(n, nullptr);
        n->qty = q;
        level.push_back(n);
    }
    EXPECT_EQ(level.total_qty(), 350);
}

// Removing a MIDDLE node: counter drops by exactly its qty, and the surgery
// reconnects the neighbors (A <-> C). The test owns the nodes, so checking
// their prev/next is public-data inspection, not implementation peeking.
TEST(PriceLevel, RemoveMiddleUpdatesQtyAndRelinksNeighbors) {
    OrderPool pool;
    PriceLevel level;
    OrderNode* a = pool.acquire();
    OrderNode* b = pool.acquire();
    OrderNode* c = pool.acquire();
    a->qty = 200; b->qty = 50; c->qty = 100;
    level.push_back(a);
    level.push_back(b);
    level.push_back(c);

    level.remove(b);

    EXPECT_EQ(level.total_qty(), 300);
    EXPECT_EQ(a->next, c);              // A's successor is now C
    EXPECT_EQ(c->prev, a);              // C's predecessor is now A
    EXPECT_FALSE(level.empty());
}

// Removing the HEAD: no predecessor exists, so the level's head must repoint
// to the survivor (the `else head_ = n->next` fork).
TEST(PriceLevel, RemoveHeadRepointsFront) {
    OrderPool pool;
    PriceLevel level;
    OrderNode* a = pool.acquire();
    OrderNode* b = pool.acquire();
    a->qty = 200; b->qty = 50;
    level.push_back(a);
    level.push_back(b);

    level.remove(a);

    EXPECT_EQ(level.total_qty(), 50);
    EXPECT_EQ(b->prev, nullptr);        // b is the new front: nobody ahead of it
    EXPECT_FALSE(level.empty());
}

// Removing the TAIL: no successor exists, so the level's tail must repoint
// back to the survivor (the `else tail_ = n->prev` fork).
TEST(PriceLevel, RemoveTailRepointsBack) {
    OrderPool pool;
    PriceLevel level;
    OrderNode* a = pool.acquire();
    OrderNode* b = pool.acquire();
    a->qty = 200; b->qty = 50;
    level.push_back(a);
    level.push_back(b);

    level.remove(b);

    EXPECT_EQ(level.total_qty(), 200);
    EXPECT_EQ(a->next, nullptr);        // a is the new back: nobody behind it
}

// Draining the level: removing every node (last one hits both `else` forks at
// once) returns it to the fresh state, and it accepts new pushes afterwards.
TEST(PriceLevel, RemovingAllNodesEmptiesLevelAndItStaysUsable) {
    OrderPool pool;
    PriceLevel level;
    OrderNode* a = pool.acquire();
    OrderNode* b = pool.acquire();
    a->qty = 200; b->qty = 50;
    level.push_back(a);
    level.push_back(b);

    level.remove(a);
    level.remove(b);                    // only-node case: both forks fire

    EXPECT_TRUE(level.empty());
    EXPECT_EQ(level.total_qty(), 0);

    level.push_back(a);                 // the emptied level is not dead
    EXPECT_FALSE(level.empty());
    EXPECT_EQ(level.total_qty(), 200);
}

// Cache-line criterion (T08): every level sits on its own 128 B line -- no
// straddle (one line fill per level touch) and clean per-level benchmark
// attribution. 128 = HOST M4 line per T00; never the guest's reported 64.
// Compile-time facts, so static_assert, not EXPECT.
static_assert(alignof(PriceLevel) == 128, "PriceLevel must start on a cache line");
static_assert(sizeof(PriceLevel) % 128 == 0, "PriceLevel must fill whole cache lines");

// main() is provided by GTest::gtest_main (linked in CMakeLists.txt).
