// hft-engine-mvp — GoogleTest suite for SPSCRingBuffer.
//
// Ported from the Day-1 hand-rolled CHECK-macro tests (spsc_unit_test.cpp) and
// the 1P/1C multithreaded stress (spsc_test.cpp). The 10M MT case doubles as
// the TSAN ordering gate: `./build-tsan/hft_test` must run clean.
#include "fuzzer_harness.hpp"
#include "bench_harness.hpp"
#include "bench_techniques.hpp"
#include "cold_path_logger.hpp"
#include "engine.hpp"
#include "limit_order_book.hpp"
#include "log_message.hpp"
#include "market_data_simulator.hpp"
#include "order_index.hpp"
#include "order_pool.hpp"
#include "price_level.hpp"
#include "sequence_tracker.hpp"
#include "spsc_ring.hpp"
#include "wire_codec.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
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

// --- OrderIndex (T09): id -> OrderNode* in O(1) ------------------------------

// (18) Tracer: one insert round-trips through find and yields the same handle.
// Capacity 16 (power of two) -- tests use a deliberately small table so later
// cases can force collision clusters; production will use POOL_CAPACITY * 2.
TEST(OrderIndex, InsertOneAndFindReturnsSameHandle) {
    OrderIndex<16> idx;
    OrderNode node{};  // the index stores the pointer; node contents don't matter
    EXPECT_TRUE(idx.insert(42, &node));
    auto found = idx.find(42);
    ASSERT_TRUE(found.has_value());
    EXPECT_EQ(*found, &node);
}

// (19) Pin: probing an id that was never inserted ends at an Empty slot.
TEST(OrderIndex, FindMissingIdReturnsNullopt) {
    OrderIndex<16> idx;
    OrderNode node{};
    ASSERT_TRUE(idx.insert(42, &node));
    EXPECT_FALSE(idx.find(43).has_value());  // miss with the table non-empty
}

// (20) Pin: duplicate insert is rejected and the original entry is untouched.
TEST(OrderIndex, DuplicateInsertReturnsFalseAndKeepsOriginal) {
    OrderIndex<16> idx;
    OrderNode a{};
    OrderNode b{};
    ASSERT_TRUE(idx.insert(42, &a));
    EXPECT_FALSE(idx.insert(42, &b));
    auto found = idx.find(42);
    ASSERT_TRUE(found.has_value());
    EXPECT_EQ(*found, &a);  // still the FIRST handle, not &b
}

// (21) erase: missing id -> false; present id -> true and find stops seeing it.
TEST(OrderIndex, EraseRemovesEntryAndRejectsMissingId) {
    OrderIndex<16> idx;
    OrderNode node{};
    EXPECT_FALSE(idx.erase(42));  // nothing inserted yet
    ASSERT_TRUE(idx.insert(42, &node));
    EXPECT_TRUE(idx.erase(42));
    EXPECT_FALSE(idx.find(42).has_value());
    EXPECT_FALSE(idx.erase(42));  // second erase: already gone
}

// --- OrderIndex backward-shift: the tests T09 exists for ---------------------

// Test-side copy of the committed hash (spec: splitmix64, never std::hash).
// Mining colliding ids requires computing homes outside the class.
namespace {
constexpr std::uint64_t test_splitmix64(std::uint64_t x) {
    x = (x ^ (x >> 30)) * 0xbf58476d1ce4e5b9ULL;
    x = (x ^ (x >> 27)) * 0x94d049bb133111ebULL;
    return x ^ (x >> 31);
}

// First `count` ids whose home slot (in a `Cap`-slot table) equals `slot`.
template <std::size_t Cap>
std::vector<OrderId> ids_with_home(std::size_t slot, std::size_t count) {
    std::vector<OrderId> ids;
    for (OrderId id = 1; ids.size() < count; ++id) {
        if ((test_splitmix64(id) & (Cap - 1)) == slot) ids.push_back(id);
    }
    return ids;
}
}  // namespace

// (22) Erase one member of a collision cluster -- head, middle, tail in turn --
// and every survivor must still resolve. This is the find(C)-after-erase(B)
// failure from the whiteboard: a naive "mark Empty" erase fails this test.
TEST(OrderIndex, EraseInsideCollisionClusterKeepsSurvivorsFindable) {
    const auto ids = ids_with_home<16>(/*slot=*/5, /*count=*/4);
    OrderNode nodes[4];
    for (std::size_t victim = 0; victim < 4; ++victim) {  // head, mid, mid, tail
        OrderIndex<16> idx;
        for (std::size_t k = 0; k < 4; ++k) {
            ASSERT_TRUE(idx.insert(ids[k], &nodes[k]));  // one contiguous run
        }
        ASSERT_TRUE(idx.erase(ids[victim]));
        EXPECT_FALSE(idx.find(ids[victim]).has_value());
        for (std::size_t k = 0; k < 4; ++k) {
            if (k == victim) continue;
            auto found = idx.find(ids[k]);
            ASSERT_TRUE(found.has_value()) << "survivor id " << ids[k]
                                           << " lost after erasing #" << victim;
            EXPECT_EQ(*found, &nodes[k]);
        }
    }
}

// (23) Same cluster discipline across the MASK -> 0 wrap: home at slot 14 in a
// 16-slot table, four members -> the run occupies 14, 15, 0, 1. Erasing the
// pre-wrap head forces can_fill's wrapped branch (hole > k).
TEST(OrderIndex, EraseClusterAcrossWrapBoundary) {
    const auto ids = ids_with_home<16>(/*slot=*/14, /*count=*/4);
    OrderNode nodes[4];
    for (std::size_t victim = 0; victim < 4; ++victim) {
        OrderIndex<16> idx;
        for (std::size_t k = 0; k < 4; ++k) {
            ASSERT_TRUE(idx.insert(ids[k], &nodes[k]));
        }
        ASSERT_TRUE(idx.erase(ids[victim]));
        for (std::size_t k = 0; k < 4; ++k) {
            if (k == victim) continue;
            auto found = idx.find(ids[k]);
            ASSERT_TRUE(found.has_value()) << "wrap survivor id " << ids[k]
                                           << " lost after erasing #" << victim;
            EXPECT_EQ(*found, &nodes[k]);
        }
    }
}

// (24) Defensive bound: a deliberately overfilled table (load 1.0 -- unreachable
// in production where capacity = 2 * POOL_CAPACITY) refuses further inserts
// instead of looping. Exercises the step-cap seatbelt in insert.
TEST(OrderIndex, InsertPastCapacityReturnsFalse) {
    OrderIndex<16> idx;
    OrderNode node{};
    for (OrderId id = 1; id <= 16; ++id) {
        ASSERT_TRUE(idx.insert(id, &node)) << "id " << id;
    }
    EXPECT_EQ(idx.active_count(), 16u);
    EXPECT_FALSE(idx.insert(999, &node));  // full: seatbelt, not a hang
    EXPECT_TRUE(idx.find(8).has_value());  // full-table find also terminates
}

// (25) Sustained churn, 10x capacity: the tombstone-design killer. A two-state
// table with backward-shift must keep terminating and resolving forever; a
// tombstone table would lose its last Empty here and degrade/hang. Window of
// 32 live ids (load 0.5) sliding through 640 insert+erase pairs on a 64-slot
// table; every live id must resolve, every dead id must miss, and no probe
// may exceed 32 (this small table's own bound; the fuzzer's invariant vii
// tripwire is 64 at production scale -- recalibrated in T19).
TEST(OrderIndex, SustainedChurnTerminatesResolvesAndBoundsProbes) {
    constexpr std::size_t kCap    = 64;
    constexpr std::size_t kLive   = 32;   // load factor 0.5, as in production
    constexpr std::size_t kChurns = 10 * kCap;
    OrderIndex<kCap> idx;
    OrderNode node{};
    std::size_t max_probe = 0;

    for (OrderId id = 1; id <= kLive; ++id) {
        ASSERT_TRUE(idx.insert(id, &node));
    }
    // Slide the live window: erase the oldest id, insert the next fresh one.
    for (OrderId fresh = kLive + 1; fresh <= kLive + kChurns; ++fresh) {
        const OrderId oldest = fresh - kLive;
        ASSERT_TRUE(idx.erase(oldest)) << "erase " << oldest;
        ASSERT_TRUE(idx.insert(fresh, &node)) << "insert " << fresh;
        ASSERT_EQ(idx.active_count(), kLive);
        EXPECT_FALSE(idx.find(oldest).has_value());
        for (OrderId live = oldest + 1; live <= fresh; ++live) {
            ASSERT_TRUE(idx.find(live).has_value()) << "live id " << live
                                                    << " lost at churn " << fresh;
            max_probe = std::max(max_probe, idx.probe_length(live));
        }
    }
    EXPECT_LE(max_probe, 32u) << "probe clustering exceeded spec bound";
}

// --- LimitOrderBook (T10): add/cancel + cached best bid/ask ------------------

// (26) Tracer: one bid threads pool -> index -> level and the best-bid cache
// reflects its price index. The thinnest end-to-end slice through the book.
TEST(LimitOrderBook, AddOneBidUpdatesBestBidCache) {
    LimitOrderBook book;
    EXPECT_TRUE(book.add_order(Side::Bid, 700, 10, 42));
    EXPECT_EQ(book.best_bid_cached(), 700);
}

// (27) Cancel round-trip: the only resting order is cancelled -> the side is
// empty again and the cache reads its sentinel (walk-down found nothing).
TEST(LimitOrderBook, CancelOnlyOrderEmptiesBookAndResetsCache) {
    LimitOrderBook book;
    ASSERT_TRUE(book.add_order(Side::Bid, 700, 10, 42));
    EXPECT_TRUE(book.cancel_order(42));
    EXPECT_EQ(book.best_bid_cached(), LimitOrderBook::NO_BID);
}

// (28) Cancel-of-best with a survivor: the repair walk steps inward from the
// stale cached index and stops at the next non-empty level, not the sentinel.
TEST(LimitOrderBook, CancelBestBidWalksDownToSurvivor) {
    LimitOrderBook book;
    ASSERT_TRUE(book.add_order(Side::Bid, 650, 5, 1));
    ASSERT_TRUE(book.add_order(Side::Bid, 700, 10, 2));
    ASSERT_EQ(book.best_bid_cached(), 700);
    EXPECT_TRUE(book.cancel_order(2));
    EXPECT_EQ(book.best_bid_cached(), 650);  // walked 699..651 empty, found 650
}

// (29) Oracle invariant (ADR-0001 dense mirror): the incrementally-maintained
// cache and the brute-force scan over the dense mirror must agree on every
// state -- including after cancels and on a drained side (sentinel == scan).
TEST(LimitOrderBook, CachedBestMatchesScanOracle) {
    LimitOrderBook book;
    ASSERT_TRUE(book.add_order(Side::Bid, 700, 10, 1));
    ASSERT_TRUE(book.add_order(Side::Bid, 650, 5, 2));
    ASSERT_TRUE(book.add_order(Side::Ask, 800, 7, 3));
    EXPECT_EQ(book.best_bid_cached(), book.best_bid_scan());
    EXPECT_EQ(book.best_ask_cached(), book.best_ask_scan());

    ASSERT_TRUE(book.cancel_order(1));  // best bid dies -> walk to 650
    EXPECT_EQ(book.best_bid_cached(), book.best_bid_scan());

    ASSERT_TRUE(book.cancel_order(2));  // bid side drains -> sentinel
    EXPECT_EQ(book.best_bid_cached(), book.best_bid_scan());
    EXPECT_EQ(book.best_bid_cached(), LimitOrderBook::NO_BID);
}

// (30) REQUIRED pointer-recycling guard: add(A) -> cancel(A) -> add(B). The
// pool free list is LIFO (pinned in T07 ReleasedNodeIsHandedBackOut), so B
// reuses A's node ADDRESS. If cancel ever forgot OrderIndex.erase, A's id
// would still map to that recycled address and cancel(A) would tear down B's
// live order through a stale handle. Backward-shift tests alone cannot catch
// this -- only the full pool+index round-trip does.
TEST(LimitOrderBook, RecycledNodeDoesNotResurrectCancelledId) {
    LimitOrderBook book;
    ASSERT_TRUE(book.add_order(Side::Bid, 700, 10, 111));  // A
    ASSERT_TRUE(book.cancel_order(111));
    ASSERT_TRUE(book.add_order(Side::Ask, 800, 5, 222));   // B in A's old node
    EXPECT_FALSE(book.cancel_order(111));      // dead id must STAY dead
    EXPECT_EQ(book.best_ask_cached(), 800);    // B untouched by the attempt
    EXPECT_TRUE(book.cancel_order(222));       // B itself cancels cleanly
    EXPECT_EQ(book.best_ask_cached(), LimitOrderBook::NO_ASK);
}

// (31) Explicit rejects, no silent loss: a duplicate id bounces (original
// untouched, nothing leaks -- the freed node is immediately reusable), and a
// drained pool bounces the next add instead of corrupting anything.
TEST(LimitOrderBook, DuplicateIdAndExhaustedPoolAreRejected) {
    LimitOrderBook book;
    ASSERT_TRUE(book.add_order(Side::Bid, 700, 10, 42));
    EXPECT_FALSE(book.add_order(Side::Ask, 800, 5, 42));  // dup id -> reject
    EXPECT_EQ(book.best_bid_cached(), 700);   // original intact
    EXPECT_EQ(book.best_ask_cached(), LimitOrderBook::NO_ASK);  // no ghost ask

    // Fill the rest of the pool (id 42 already holds one node), then overflow.
    for (OrderId id = 1; id < POOL_CAPACITY; ++id) {
        ASSERT_TRUE(book.add_order(Side::Bid, 100, 1, 1000000 + id));
    }
    EXPECT_FALSE(book.add_order(Side::Bid, 100, 1, 999));  // pool dry -> reject
    EXPECT_TRUE(book.cancel_order(42));        // book still fully functional
    EXPECT_TRUE(book.add_order(Side::Bid, 100, 1, 999));   // freed node reused
}

// (32) Debug builds only: both out-of-range edges of price_idx trip the
// assert. Compiled out under NDEBUG (Release); the TSAN/debug gate runs it.
#ifndef NDEBUG
TEST(LimitOrderBookDeathTest, OutOfRangePriceIdxAssertsInDebug) {
    LimitOrderBook book;
    EXPECT_DEATH(book.add_order(Side::Bid, -1, 1, 1), "price_idx");
    EXPECT_DEATH(book.add_order(Side::Ask, LimitOrderBook::MAX_LEVELS, 1, 2),
                 "price_idx");
}
#endif

// --- LimitOrderBook (T11): crossing rejection --------------------------------

// (33) A bid at or above the best ask would match -- and matching is out of
// scope -- so add_order rejects it and counts it. Both the at-the-touch
// boundary (==) and strictly-above cross.
TEST(LimitOrderBook, BidAtOrAboveBestAskIsRejected) {
    LimitOrderBook book;
    ASSERT_TRUE(book.add_order(Side::Ask, 500, 10, 1));
    EXPECT_FALSE(book.add_order(Side::Bid, 500, 5, 2));  // at the touch
    EXPECT_FALSE(book.add_order(Side::Bid, 501, 5, 3));  // through the book
    EXPECT_EQ(book.rejected_crossings(), 2u);
}

// (34) The mirror image: an ask at or below the best bid crosses. Pins the
// ask branch of the check (>= vs <= are easy to flip silently).
TEST(LimitOrderBook, AskAtOrBelowBestBidIsRejected) {
    LimitOrderBook book;
    ASSERT_TRUE(book.add_order(Side::Bid, 500, 10, 1));
    EXPECT_FALSE(book.add_order(Side::Ask, 500, 5, 2));  // at the touch
    EXPECT_FALSE(book.add_order(Side::Ask, 499, 5, 3));  // through the book
    EXPECT_EQ(book.rejected_crossings(), 2u);
}

// (35) The check must not over-fire. Adds against an EMPTY other side succeed
// (the sentinel loses every comparison: nothing crosses NO_ASK=1024 from
// below or NO_BID=-1 from above), and a spread-respecting add succeeds. The
// counter stays at zero throughout -- legitimate flow is never counted.
TEST(LimitOrderBook, NonCrossingAndEmptySideAddsAreNotCounted) {
    LimitOrderBook book;
    EXPECT_TRUE(book.add_order(Side::Bid, 1023, 5, 1));  // vs empty ask side
    EXPECT_TRUE(book.cancel_order(1));
    EXPECT_TRUE(book.add_order(Side::Ask, 0, 5, 2));     // vs empty bid side
    EXPECT_TRUE(book.cancel_order(2));  // clear it: an ask resting at 0 would
                                        // (correctly) cross every later bid
    EXPECT_TRUE(book.add_order(Side::Ask, 500, 10, 3));
    EXPECT_TRUE(book.add_order(Side::Bid, 499, 10, 4));  // tightest legal spread
    EXPECT_EQ(book.rejected_crossings(), 0u);
}

// (36) A reject leaves NO fingerprint: caches and mirrors untouched (oracle
// agrees), the rejected id never entered the index, and -- because the check
// runs BEFORE pool_.acquire() -- not a single node leaks even under
// POOL_CAPACITY rejects: the pool afterwards still holds every node we
// didn't legitimately use.
TEST(LimitOrderBook, RejectLeavesBookUntouched) {
    LimitOrderBook book;
    ASSERT_TRUE(book.add_order(Side::Ask, 500, 10, 1));
    ASSERT_TRUE(book.add_order(Side::Bid, 400, 7, 2));

    EXPECT_FALSE(book.add_order(Side::Bid, 500, 5, 3));  // crossing -> reject
    EXPECT_EQ(book.best_bid_cached(), 400);              // caches untouched
    EXPECT_EQ(book.best_ask_cached(), 500);
    EXPECT_EQ(book.best_bid_cached(), book.best_bid_scan());  // mirror untouched
    EXPECT_EQ(book.best_ask_cached(), book.best_ask_scan());
    EXPECT_FALSE(book.cancel_order(3));                  // never entered index

    // Hammer the check POOL_CAPACITY times, then prove every node is still
    // available: ids 1 and 2 hold two nodes, so exactly POOL_CAPACITY - 2
    // legitimate adds must all succeed before the pool runs dry.
    for (OrderId id = 0; id < POOL_CAPACITY; ++id) {
        ASSERT_FALSE(book.add_order(Side::Bid, 500, 5, 10000000 + id));
    }
    for (OrderId id = 0; id + 2 < POOL_CAPACITY; ++id) {
        ASSERT_TRUE(book.add_order(Side::Bid, 400, 1, 20000000 + id));
    }
    EXPECT_FALSE(book.add_order(Side::Bid, 400, 1, 999));  // dry, not crossing
    EXPECT_EQ(book.rejected_crossings(), 1u + POOL_CAPACITY);  // dry != crossing
}

// --- FuzzerHarness (T18): uniform-random baseline ---------------------------

// (37) Tracer bullet: 1M uniform-random ops run clean under every invariant,
// and the op mix proves each path was actually exercised -- successful adds
// and cancels, deliberate duplicate-add rejects, deliberate unknown-cancel
// rejects. The book's crossing counter must stay 0: the fuzzer never crosses
// by construction, so a single crossing reject means the price-range logic
// is wrong (the freebie invariant -- the crossing branch is owned by unit
// tests (33)-(36), not the fuzzer). Weights pinned to all-random explicitly:
// since T19 the default construction is the adversarial mix, and this test's
// job is the UNIFORM baseline.
TEST(FuzzerHarness, UniformBaselineRunsCleanFor1MOps) {
    FuzzerHarness fuzz(42, PhaseWeights{0, 0, 0, 100});
    const FuzzResult r = fuzz.run(1'000'000);
    EXPECT_TRUE(r.clean) << "invariant '" << r.failed_invariant
                         << "' failed at iteration " << r.fail_iteration
                         << " (seed " << r.seed << ")";
    EXPECT_EQ(r.iterations, 1'000'000u);
    EXPECT_GT(r.adds_ok, 0u);
    EXPECT_GT(r.cancels_ok, 0u);
    EXPECT_GT(r.dup_rejects, 0u);
    EXPECT_GT(r.unknown_rejects, 0u);
    EXPECT_EQ(r.crossing_rejects, 0u);  // never crosses by construction
}

// --- FuzzerHarness (T19): 4-phase adversarial schedule ----------------------

// (38) Scheduler plumbing: phase weights are configurable at construction.
// All-random weights must reproduce the T18 uniform behavior (clean run, full
// op mix), and the same seed + same weights must give a bit-identical run --
// the block die rolls draw from the single rng stream, so determinism (T20
// replay contract) has to survive the scheduler.
TEST(FuzzerHarness, PhaseWeightsAllRandomRunsCleanAndDeterministic) {
    FuzzerHarness a(42, PhaseWeights{0, 0, 0, 100});
    const FuzzResult ra = a.run(1'000'000);
    EXPECT_TRUE(ra.clean) << "invariant '" << ra.failed_invariant
                          << "' failed at iteration " << ra.fail_iteration
                          << " (seed " << ra.seed << ")";
    EXPECT_EQ(ra.iterations, 1'000'000u);
    EXPECT_GT(ra.adds_ok, 0u);
    EXPECT_GT(ra.cancels_ok, 0u);
    EXPECT_GT(ra.dup_rejects, 0u);
    EXPECT_GT(ra.unknown_rejects, 0u);
    EXPECT_EQ(ra.crossing_rejects, 0u);

    FuzzerHarness b(42, PhaseWeights{0, 0, 0, 100});
    const FuzzResult rb = b.run(1'000'000);
    EXPECT_TRUE(rb.clean);
    EXPECT_EQ(ra.adds_ok, rb.adds_ok);  // bit-identical replay of the op mix
    EXPECT_EQ(ra.cancels_ok, rb.cancels_ok);
    EXPECT_EQ(ra.dup_rejects, rb.dup_rejects);
    EXPECT_EQ(ra.unknown_rejects, rb.unknown_rejects);
}

// (39) Boundary phase isolated: 1M ops of build-to-W-then-bounce, cancelling
// only ids added within the last ~W ops (the tail window of the ledger).
// Targets young state: backward-shift erase in a fresh hash cluster, unlink
// of a just-linked node, LIFO pool recycling. The phase is PURE -- deliberate
// bad input belongs to the random phase only -- so both reject counters must
// be exactly zero, and adds/cancels must both have run.
TEST(FuzzerHarness, BoundaryPhaseIsolatedRunsCleanFor1MOps) {
    FuzzerHarness fuzz(42, PhaseWeights{100, 0, 0, 0});
    const FuzzResult r = fuzz.run(1'000'000);
    EXPECT_TRUE(r.clean) << "invariant '" << r.failed_invariant
                         << "' failed at iteration " << r.fail_iteration
                         << " (seed " << r.seed << ")";
    EXPECT_EQ(r.iterations, 1'000'000u);
    EXPECT_GT(r.adds_ok, 0u);
    EXPECT_GT(r.cancels_ok, 0u);
    EXPECT_EQ(r.dup_rejects, 0u);      // pure phase: no injected bad input
    EXPECT_EQ(r.unknown_rejects, 0u);  // pure phase: no injected bad input
    EXPECT_EQ(r.crossing_rejects, 0u);
}

// (40) Pool-exhaustion phase isolated: climb to EXHAUST_TARGET (95% of
// POOL_CAPACITY), then the threshold itself oscillates add/cancel -- the
// free-list head is hammered while nearly dry, and the index runs at its
// highest load factor (longest probes, longest backward-shift clusters).
// cancels_ok is the regime proof: this phase only ever cancels at/above
// TARGET, so a large cancel count means the run climbed there AND stayed.
TEST(FuzzerHarness, ExhaustPhaseIsolatedRunsCleanFor1MOps) {
    FuzzerHarness fuzz(42, PhaseWeights{0, 100, 0, 0});
    const FuzzResult r = fuzz.run(1'000'000);
    EXPECT_TRUE(r.clean) << "invariant '" << r.failed_invariant
                         << "' failed at iteration " << r.fail_iteration
                         << " (seed " << r.seed << ")";
    EXPECT_EQ(r.iterations, 1'000'000u);
    EXPECT_GT(r.adds_ok, 0u);
    EXPECT_GT(r.cancels_ok, 100'000u);  // reached the crowded regime + stayed
    EXPECT_EQ(r.dup_rejects, 0u);       // pure phase: no injected bad input
    EXPECT_EQ(r.unknown_rejects, 0u);   // pure phase: no injected bad input
    EXPECT_EQ(r.crossing_rejects, 0u);
}

// (41) Best-churn phase isolated: build a 64-id base book, then add/cancel
// pairs at best_bid+1 / best_ask-1 -- every pair sets a new best and then
// kills it, forcing the cache scan-down path; when the spread is too tight
// (best_bid+1 == best_ask) the op must SKIP, so the crossing counter staying
// 0 proves the guard. Pure phase: reject counters must be 0.
TEST(FuzzerHarness, ChurnPhaseIsolatedRunsCleanFor1MOps) {
    FuzzerHarness fuzz(42, PhaseWeights{0, 0, 100, 0});
    const FuzzResult r = fuzz.run(1'000'000);
    EXPECT_TRUE(r.clean) << "invariant '" << r.failed_invariant
                         << "' failed at iteration " << r.fail_iteration
                         << " (seed " << r.seed << ")";
    EXPECT_EQ(r.iterations, 1'000'000u);
    EXPECT_GT(r.adds_ok, 0u);
    EXPECT_GT(r.cancels_ok, 0u);
    EXPECT_EQ(r.dup_rejects, 0u);      // pure phase: no injected bad input
    EXPECT_EQ(r.unknown_rejects, 0u);  // pure phase: no injected bad input
    EXPECT_EQ(r.crossing_rejects, 0u);  // tight-spread ops skip, never cross
}

// (42) The full adversarial schedule (default 20/15/15/50 mix): all four
// phases interleaved block-by-block for 1M ops, every invariant on. The
// bad-input rejects prove the random phase ran; dup/unknown stay confined
// to it by design.
TEST(FuzzerHarness, DefaultAdversarialMixRunsCleanFor1MOps) {
    FuzzerHarness fuzz(42);  // default-constructed = the spec mix
    const FuzzResult r = fuzz.run(1'000'000);
    EXPECT_TRUE(r.clean) << "invariant '" << r.failed_invariant
                         << "' failed at iteration " << r.fail_iteration
                         << " (seed " << r.seed << ")";
    EXPECT_EQ(r.iterations, 1'000'000u);
    EXPECT_GT(r.adds_ok, 0u);
    EXPECT_GT(r.cancels_ok, 0u);
    EXPECT_GT(r.dup_rejects, 0u);      // random phase present and injecting
    EXPECT_GT(r.unknown_rejects, 0u);
    EXPECT_EQ(r.crossing_rejects, 0u);  // no phase ever crosses
}

// --- FuzzerHarness (T20): deterministic replay -------------------------------

// (43) Lockstep replay: two harnesses built from the same seed + weights
// advance one op per index, interleaved in a single thread; every op must
// compare equal field-by-field, and the final book fingerprints (bests, index
// size, pool occupancy, every live id + side/px/qty) must be bit-identical.
// Op-compare proves the INPUTS are deterministic; the fingerprint proves the
// book is a pure function of them (would catch uninitialized reads or
// address-dependent logic that op equality is blind to). Default adversarial
// mix so all four phases are under the comparison.
TEST(FuzzerHarness, ReplayLockstepSameSeedMatchesAtEveryIndex) {
    const ReplayReport rep = FuzzerHarness::replay(42, 1'000'000);
    EXPECT_TRUE(rep.ops_matched)
        << "first divergence at iteration " << rep.first_divergence;
    EXPECT_TRUE(rep.fingerprints_equal);
    EXPECT_EQ(rep.iterations, 1'000'000u);
}

// (44) The comparator must be able to FIRE: two different seeds drive two
// genuinely different runs, so the lockstep op-compare must report a
// divergence and stop early. We assert only the GUARANTEED property -- it
// diverged somewhere within N ops and stopped before N -- not first_divergence
// == 0: two seeds could coincidentally agree on the iter-0 op. Same spirit as
// T18's deliberate bad input -- a detector that can only ever pass is untested.
TEST(FuzzerHarness, ReplayDifferentSeedsDivergeAndAreReported) {
    const ReplayReport rep = FuzzerHarness::lockstep(42, 999, 1'000'000);
    EXPECT_FALSE(rep.ops_matched);
    EXPECT_LT(rep.iterations, 1'000'000u);     // stopped at first mismatch
    EXPECT_EQ(rep.first_divergence, rep.iterations);  // index == where it stopped
}

// (45) The shrinker's entry point: replay(seed, N) must stop EXACTLY at N
// (the shrinker re-runs prefixes -- an off-by-one truncation would corrupt
// every shrink step), and the book it produces must be bit-identical to an
// independent run(N). That cross-check proves the lockstep replay path and
// the canonical single-loop run() path converge on the same state, not just
// that replay agrees with itself.
TEST(FuzzerHarness, ReplayTruncatesAtNAndMatchesAFreshRun) {
    constexpr std::uint64_t N = 500'000;
    const ReplayReport rep = FuzzerHarness::replay(7, N);
    EXPECT_TRUE(rep.ops_matched);
    EXPECT_TRUE(rep.fingerprints_equal);
    EXPECT_EQ(rep.iterations, N);  // stopped exactly at the target iteration

    FuzzerHarness fresh(7);
    fresh.run(N);
    EXPECT_TRUE(rep.final_state == fresh.fingerprint());
}

// --- T23 fuzzer meta-test: prove the fuzzer (and shrinker) actually fire ----
//
// A deliberately-broken, TEST-ONLY book; production LimitOrderBook is untouched.
// BuggyLOB name-hides cancel_order with a SILENTLY-LOST cancel: it finds the
// order, acknowledges success, and never removes it. Unknown ids are still
// rejected correctly, so the ONLY defect is lost KNOWN cancels -- exactly the
// "no silent order loss" hazard the book's invariants exist to catch, and the
// cleanest deterministic trigger for them. Because add_order/cancel_order are
// non-virtual, the templated FuzzerHarnessT<BuggyLOB> binds this override at
// compile time; a base pointer would have dispatched to the correct version.
struct BuggyLOB : LimitOrderBook {
    bool cancel_order(OrderId id) {
        if (!debug_find(id).has_value()) return false;  // unknown id: correct
        return true;                                    // known id: silently lost
    }
};

namespace {
// Field-wise op equality for the determinism assertion (the harness's own
// ops_equal is private). Mirrors its null-safe kind compare.
template <class Op>
bool same_op(const Op& a, const Op& b) {
    const bool a_null = (a.kind == nullptr);
    const bool b_null = (b.kind == nullptr);
    if (a_null != b_null) return false;
    if (!a_null && std::strcmp(a.kind, b.kind) != 0) return false;
    return a.side == b.side && a.price_idx == b.price_idx &&
           a.qty == b.qty && a.id == b.id;
}
}  // namespace

// (46) The fuzzer must DETECT the injected bug fast -- if it cannot, invariant
// coverage is too weak (escalate, per the ticket; do not raise the cap). The
// first known cancel diverges the ledger from the book, tripping a counter
// invariant well inside the 10K budget.
TEST(FuzzerMetaTest, FuzzerCatchesSilentlyLostCancelFast) {
    FuzzerHarnessT<BuggyLOB> fuzz(42);
    const FuzzResult         r = fuzz.run(10'000);
    EXPECT_FALSE(r.clean) << "fuzzer missed the injected lost-cancel bug";
    EXPECT_LT(r.fail_iteration, 10'000u);
    ASSERT_NE(r.failed_invariant, nullptr);
}

// (47) The shrinker must minimize that failure to <= 16 ops, deterministically,
// and the minimal trace must still reproduce. Proves neither fuzzer nor
// shrinker is silently passing: a real reproducer comes out the far end.
TEST(FuzzerMetaTest, ShrinkerMinimizesLostCancelToTinyTrace) {
    FuzzerHarnessT<BuggyLOB> fuzz(42);
    const FuzzResult         r = fuzz.run(10'000);
    ASSERT_FALSE(r.clean);

    const auto minimal = FuzzerHarnessT<BuggyLOB>::shrink(42, r.fail_iteration);
    EXPECT_FALSE(minimal.empty());
    EXPECT_LE(minimal.size(), 16u);
    EXPECT_NE(FuzzerHarnessT<BuggyLOB>::replay_trace(minimal), nullptr)
        << "minimal trace no longer reproduces the failure";

    // Determinism: same seed + failing iteration -> identical minimal sequence.
    const auto again = FuzzerHarnessT<BuggyLOB>::shrink(42, r.fail_iteration);
    ASSERT_EQ(minimal.size(), again.size());
    for (std::size_t i = 0; i < minimal.size(); ++i) {
        EXPECT_TRUE(same_op(minimal[i], again[i])) << "diverged at op " << i;
    }
}

// (48) The shrink oracle must not FALSE-alarm: replayed against the CORRECT
// book the recorded trace stays clean, so shrink finds nothing to reproduce
// and returns the trace unreduced instead of inventing a minimal "failure".
TEST(FuzzerMetaTest, ShrinkerDoesNotFalseAlarmOnCorrectBook) {
    const auto trace = FuzzerHarness::shrink(42, 500);
    EXPECT_GT(trace.size(), 16u);  // returned intact (501 ops), not shrunk
}

// (49) T13 tracer bullet: a fixed seed produces a byte-identical event stream
// across two independent simulators. This is the determinism property the
// fuzzer/replay and benchmarks all rest on. Drains one event at a time via the
// public next() seam so generation is observable without running the blocking
// run() loop.
TEST(MarketDataSim, FixedSeedIsDeterministic) {
    auto drain = [](std::uint64_t seed, int n) {
        MarketDataSimulator sim(seed);
        std::vector<MarketEvent> out;
        out.reserve(static_cast<std::size_t>(n));
        for (int i = 0; i < n; ++i) out.push_back(sim.next());
        return out;
    };
    const auto a = drain(42, 50000);
    const auto b = drain(42, 50000);
    ASSERT_EQ(a.size(), b.size());
    EXPECT_EQ(0, std::memcmp(a.data(), b.data(), a.size() * sizeof(MarketEvent)));
}

// (50) T13: seq and order_id are DISTINCT monotonic counters. seq advances on
// every event (Add and Cancel); order_id advances only when an Add mints a new
// order, so the k-th Add carries id k. Because cancels bump seq but not the id
// space, fewer ids than events exist over a mixed run — proving they're not the
// same counter wearing two names.
TEST(MarketDataSim, SeqAndOrderIdAreIndependentMonotonicCounters) {
    MarketDataSimulator sim(7);
    constexpr int N = 20000;
    std::uint64_t expected_seq = 0;
    OrderId next_add_id = 0;
    int adds = 0;
    for (int i = 0; i < N; ++i) {
        const MarketEvent e = sim.next();
        EXPECT_EQ(e.seq, expected_seq++);  // +1 every event, any op
        if (e.op == MarketOp::Add) {
            EXPECT_EQ(e.order_id, next_add_id++);  // mints in order: k-th add -> id k
            ++adds;
        } else {
            EXPECT_LT(e.order_id, next_add_id);  // cancel names an already-minted id
        }
    }
    EXPECT_GT(adds, 0);
    EXPECT_LT(next_add_id, static_cast<OrderId>(N));  // cancels advanced seq, not ids
}

// (51) T14 tracer bullet: N strictly in-order events
// (seq = 0,1,2,...) all classify as Process; neither integrity counter moves.
// This is the clean-path baseline the gap/dup detection is measured against.
TEST(SequenceTracker, CleanInOrderStreamAllProcess) {
    SequenceTracker tracker;
    constexpr std::uint64_t N = 10000;
    for (std::uint64_t s = 0; s < N; ++s) {
        EXPECT_EQ(tracker.classify(s), SequenceTracker::Action::Process)
            << "in-order seq " << s << " should Process";
    }
    EXPECT_EQ(tracker.gap_count(), 0u);
    EXPECT_EQ(tracker.dup_count(), 0u);
    EXPECT_EQ(tracker.expected_seq(), N);  // advanced once per processed event
}

// (52) T14 criterion 2: a duplicate (seq < expected) classifies as DropDuplicate,
// bumps dup_count_, and — driven through the owner-thread apply contract — leaves
// the LimitOrderBook untouched. Pins "drop means the book never sees the event."
TEST(SequenceTracker, DuplicateIsDroppedAndLeavesBookUnchanged) {
    LimitOrderBook  book;
    SequenceTracker tracker;

    // Owner-thread contract: apply to the book only when the tracker permits.
    auto feed = [&](const MarketEvent& e) {
        switch (tracker.classify(e.seq)) {
            case SequenceTracker::Action::Process:
                if (e.op == MarketOp::Add)
                    book.add_order(e.side, e.price_idx, e.qty, e.order_id);
                else
                    book.cancel_order(e.order_id);
                break;
            case SequenceTracker::Action::DropDuplicate:
                break;  // dropped: the book must not see it
            case SequenceTracker::Action::Gap:
                FAIL() << "unexpected sequence gap";
        }
    };

    // seq 0: a real Add at price 100, qty 5 on the bid.
    feed(MarketEvent{.seq = 0, .order_id = 0, .send_tick = 0, .qty = 5,
                     .price_idx = 100, .op = MarketOp::Add, .side = Side::Bid});
    ASSERT_EQ(book.best_bid_cached(), 100);
    ASSERT_EQ(book.mirror_qty(Side::Bid, 100), 5);

    // seq 0 again: a stale duplicate that, if applied, would add qty at 200.
    feed(MarketEvent{.seq = 0, .order_id = 1, .send_tick = 0, .qty = 7,
                     .price_idx = 200, .op = MarketOp::Add, .side = Side::Bid});

    EXPECT_EQ(tracker.dup_count(), 1u);
    EXPECT_EQ(tracker.expected_seq(), 1u);          // dup does not advance expected
    EXPECT_EQ(book.best_bid_cached(), 100);         // book untouched
    EXPECT_EQ(book.mirror_qty(Side::Bid, 200), 0);  // phantom add never happened
}

TEST(SequenceTracker, GapFlagsAndCountsButDoesNotAdvance) {
    SequenceTracker tracker;
    ASSERT_EQ(tracker.classify(0), SequenceTracker::Action::Process);  // expected -> 1
    EXPECT_EQ(tracker.classify(5), SequenceTracker::Action::Gap);
    EXPECT_EQ(tracker.gap_count(), 1u);
    EXPECT_EQ(tracker.expected_seq(), 1u);  // frozen: strict does not skip forward
}


// (56) T15 tracer bullet: messages pushed via log_hot drain from the log ring
// in FIFO order. log_hot is the hot-path SPSC push; the cold drain is modeled
// here synchronously (the logger thread lands in T16). Confirms the message
// type + ring alias round-trip before any backpressure / threading concerns.
TEST(ColdPathLogger, PushedMessagesDrainInFifoOrder) {
    LogRing ring;
    for (std::uint16_t i = 0; i < 8; ++i) {
        ASSERT_TRUE(log_hot(ring, LogMessage{i, 0, i, 2u * i, 3u * i}));
    }
    LogMessage out;
    for (std::uint16_t i = 0; i < 8; ++i) {
        ASSERT_TRUE(ring.pop(out));
        EXPECT_EQ(out.tag, i);
        EXPECT_EQ(out.a, i);
        EXPECT_EQ(out.b, 2u * i);
        EXPECT_EQ(out.c, 3u * i);
    }
}

// (57) T15 backpressure criterion: when the log ring is full, log_hot returns
// false (drop) instead of blocking, and the caller owns the drop counter as
// plain producer-local state (Option A — no atomic, log_hot stays stateless).
// Once the cold side drains a slot, the hot path catches up. This is a guard
// test over existing ring semantics (push already reports full), not new code.
TEST(ColdPathLogger, FullRingDropsAndCountsThenCatchesUp) {
    LogRing ring;
    // Fill every slot: each push must land.
    for (std::uint64_t i = 0; i < LOG_RING_M; ++i) {
        ASSERT_TRUE(log_hot(ring, LogMessage{1, 0, i, 0, 0}));
    }
    // Ring is full: further pushes drop. The caller counts them (non-atomic).
    std::uint64_t drops = 0;
    for (int i = 0; i < 100; ++i) {
        if (!log_hot(ring, LogMessage{1, 0, 0, 0, 0})) ++drops;
    }
    EXPECT_EQ(drops, 100u);
    // Cold side drains one slot -> the hot path can enqueue again (catch up).
    LogMessage out;
    ASSERT_TRUE(ring.pop(out));
    EXPECT_TRUE(log_hot(ring, LogMessage{2, 0, 42, 0, 0}));
}

// (58) T15 cold-render criterion: the cold side reconstructs human-readable text
// from the tag + numeric payloads ONLY (no string ever crossed the ring). A gap
// message decodes its tag name and both sequence numbers.
TEST(ColdPathLogger, RendersGapMessageFromTagAndNumbers) {
    ColdPathLogger logger;
    const std::string line = logger.render(LogMessage{
        static_cast<std::uint16_t>(LogTag::SeqGap), 0, /*expected=*/7, /*got=*/12, 0});
    EXPECT_NE(line.find("GAP"), std::string::npos);
    EXPECT_NE(line.find("7"), std::string::npos);
    EXPECT_NE(line.find("12"), std::string::npos);
}

// --- T16: Engine — 3-thread pipeline wiring + CPU pinning ------------------

// Deterministic model of the shutdown race: the first pop observes an empty
// ring, then the producer's completion publication makes its final item
// visible before the completion flag is checked. A correct drain operation
// must recheck the ring after observing completion instead of reporting that
// the ring is drained.
struct FinalItemAfterCompletionRing {
    int pop_calls = 0;

    bool pop(int& out) {
        ++pop_calls;
        if (pop_calls == 1) return false;
        if (pop_calls == 2) {
            out = 42;
            return true;
        }
        return false;
    }
};

TEST(EngineShutdown, CompletionObservationRechecksRingForFinalItem) {
    FinalItemAfterCompletionRing ring;
    std::atomic<bool> producer_done{true};
    int out = -1;

    EXPECT_EQ(pop_or_drained(ring, producer_done, out), DrainState::Item);
    EXPECT_EQ(out, 42);
    EXPECT_EQ(ring.pop_calls, 2);
}

TEST(EngineShutdown, ProducerBatchEndCapsAt64AndFinalCount) {
    EXPECT_EQ(producer_batch_end(0, 0), 0);
    EXPECT_EQ(producer_batch_end(0, 1), 1);
    EXPECT_EQ(producer_batch_end(0, 64), 64);
    EXPECT_EQ(producer_batch_end(0, 65), 64);
    EXPECT_EQ(producer_batch_end(64, 65), 65);
}

// (59) T16 tracer bullet / acceptance smoke: the full pipeline (T1 sim ->
// market ring -> T2 LOB owner + SequenceTracker -> log ring -> T3 logger) runs
// 1M events end-to-end. Lossless market ring (T1 spins on full) => every event
// received and clean sequencing; crossings stay under the documented <1% bound.
TEST(Engine, EndToEndSmokeDeliversEveryEventLossless) {
    Engine engine(/*seed=*/42);
    const std::uint64_t N = 1'000'000;
    EngineResult r = engine.run(N);
    EXPECT_EQ(r.events_emitted, N);
    EXPECT_EQ(r.events_received, N);            // every event received
    EXPECT_EQ(r.status, EngineStatus::Completed);
    EXPECT_EQ(r.gap_count, 0u);                 // lossless => clean sequencing
    EXPECT_EQ(r.dup_count, 0u);
    EXPECT_LT(r.rejected_crossings, N / 100);   // documented <1% bound
}

TEST(Engine, SequenceGapStopsBeforeLaterEventsAreConsumed) {
    const std::array<MarketEvent, 5> events{{
        {.seq = 0, .order_id = 0, .send_tick = 0, .qty = 5,
         .price_idx = 100, .op = MarketOp::Add, .side = Side::Bid},
        {.seq = 1, .order_id = 1, .send_tick = 0, .qty = 7,
         .price_idx = 200, .op = MarketOp::Add, .side = Side::Ask},
        {.seq = 2, .order_id = 0, .send_tick = 0, .qty = 1,
         .price_idx = 0, .op = MarketOp::Cancel, .side = Side::Bid},
        {.seq = 4, .order_id = 2, .send_tick = 0, .qty = 3,
         .price_idx = 90, .op = MarketOp::Add, .side = Side::Bid},
        {.seq = 5, .order_id = 3, .send_tick = 0, .qty = 4,
         .price_idx = 210, .op = MarketOp::Add, .side = Side::Ask},
    }};

    Engine engine(/*seed=*/42);
    const EngineResult r = engine.run_events(events);

    EXPECT_EQ(r.status, EngineStatus::SequenceGap);
    EXPECT_EQ(r.gap_count, 1u);
    EXPECT_EQ(r.events_received, 4u);
    EXPECT_EQ(r.gap_lines, 1u);
    EXPECT_EQ(r.final_active_orders, 1u);
}

TEST(Engine, SequenceGapCancelsProducerBeforeAFullRingCanDeadlock) {
    constexpr std::size_t N = 2 * MARKET_RING_N;
    std::vector<MarketEvent> events(N);
    for (std::size_t i = 0; i < N; ++i) {
        events[i] = MarketEvent{
            .seq = i < 3 ? i : i + 1,
            .order_id = 0,
            .send_tick = 0,
            .qty = 1,
            .price_idx = 0,
            .op = MarketOp::Cancel,
            .side = Side::Bid,
        };
    }

    Engine engine(/*seed=*/42);
    const EngineResult r = engine.run_events(events);

    EXPECT_EQ(r.status, EngineStatus::SequenceGap);
    EXPECT_EQ(r.gap_count, 1u);
    EXPECT_EQ(r.events_received, 4u);
    EXPECT_LT(r.events_emitted, N);
}


// (60) T17 acceptance smoke: while the pipeline runs, T2 periodically packs a
// stats snapshot into the log ring; at shutdown it pushes a two-message counter
// summary. T3 renders both and tallies how many of each it produced. A 1M-event
// run must tick at least once and emit exactly the two summary lines.
TEST(Engine, EmitsPeriodicStatsAndShutdownSummary) {
    Engine engine(/*seed=*/42);
    EngineResult r = engine.run(1'000'000);
    EXPECT_GE(r.stats_lines, 1u);    // tick fired, T3 rendered it
    EXPECT_EQ(r.summary_lines, 2u);  // two-message shutdown summary
}

// --- T25: benchmark harness ------------------------------------------------

// (61) Tracer bullet: ticks_to_ns pins the units contract (ns, not cycles).
// cntfrq is injected so the test is deterministic and never touches hardware.
// 24 MHz: one tick is 1e9/24e6 ≈ 41.667 ns; 24 ticks is exactly 1000 ns.
// 1 GHz: one tick is exactly 1 ns.
TEST(Harness, TicksToNsConvertsAtKnownFrequency) {
    EXPECT_NEAR(ticks_to_ns(1, 24'000'000ull), 41.6667, 1e-3);
    EXPECT_NEAR(ticks_to_ns(24, 24'000'000ull), 1000.0, 1e-6);
    EXPECT_NEAR(ticks_to_ns(1000, 1'000'000'000ull), 1000.0, 1e-6);
}

// (62) PercentileRecorder stores raw ticks via indexed assignment, then sorts,
// converts to ns, and reports percentiles by index = floor(p*(n-1)). Input is
// scrambled (100..1) to prove the sort; cntfrq = 1 GHz makes one tick == one ns
// so the expected ns values are exact. n=100 sorted asc = 1..100:
//   min = sorted[0] = 1, median = sorted[49] = 50, p99 = sorted[98] = 99.
// median (50 ns) clears the 5 ns floor at 1 GHz, so below_floor is false.
TEST(Harness, PercentileRecorderSortsRawTicksToNsStats) {
    constexpr std::uint64_t GHZ = 1'000'000'000ull;
    constexpr std::size_t   N   = 100;
    PercentileRecorder rec(N);
    for (std::size_t k = 0; k < N; ++k) rec.record(N - k);  // 100,99,...,1
    PercentileStats s = rec.finalize(GHZ);
    EXPECT_NEAR(s.min_ns, 1.0, 1e-6);
    EXPECT_NEAR(s.median_ns, 50.0, 1e-6);
    EXPECT_NEAR(s.p99_ns, 99.0, 1e-6);
    EXPECT_FALSE(s.below_floor);
}

// (63) Sub-floor rejection: at 24 MHz the period is ~41.7 ns and the floor is
// ~208 ns. Samples of 2 ticks (~83 ns) sit below the floor, so the recorder
// must flag below_floor — that technique belongs in batch-aggregate mode.
TEST(Harness, PercentileRecorderFlagsSubFloorMedian) {
    constexpr std::uint64_t MHZ24 = 24'000'000ull;
    constexpr std::size_t   N     = 50;
    PercentileRecorder rec(N);
    for (std::size_t k = 0; k < N; ++k) rec.record(2);  // ~83 ns < ~208 ns floor
    PercentileStats s = rec.finalize(MHZ24);
    EXPECT_TRUE(s.below_floor);
}

// (64) batch_stats: per-op = batch_ns/K is precomputed by the caller; this pure
// helper reduces R per-op samples to mean + population (run-to-run) stddev.
// {10,20,30,40,50}: mean 30, variance 200, stddev sqrt(200).
TEST(Harness, BatchStatsMeanAndStddev) {
    std::vector<double> per_op = {10.0, 20.0, 30.0, 40.0, 50.0};
    BatchStats b = batch_stats(per_op);
    EXPECT_NEAR(b.mean_per_op_ns, 30.0, 1e-9);
    EXPECT_NEAR(b.stddev_ns, std::sqrt(200.0), 1e-9);
}

// (65) Significance gate: a 2x speedup with baseline well above the floor must
// be reported. Constant inputs make every bootstrap resample's ratio exactly
// 2.0, so the 95% CI is [2,2] — excludes 1.0 — and baseline (100) > floor (10).
TEST(Harness, BootstrapSpeedupSignificantWhenCiExcludesOne) {
    std::vector<double> base(30, 100.0), opt(30, 50.0);
    SpeedupResult s = bootstrap_speedup(base, opt, /*floor_ns=*/10.0);
    EXPECT_TRUE(s.significant);
    EXPECT_NEAR(s.median, 2.0, 1e-6);
    EXPECT_GT(s.ci_lo, 1.0);
}

// (66) "No measurable impact": identical distributions give ratio 1.0 in every
// resample, so the CI straddles 1.0 and the speedup is NOT significant — the
// legitimate honest result, not a failure.
TEST(Harness, BootstrapSpeedupNoMeasurableImpactWhenOverlapping) {
    std::vector<double> base(30, 100.0), opt(30, 100.0);
    SpeedupResult s = bootstrap_speedup(base, opt, /*floor_ns=*/10.0);
    EXPECT_FALSE(s.significant);
}

// (67) Floor gate dominates: a clean 2x ratio is still NOT quotable when the
// baseline (100) sits below the resolution floor (200) — sub-floor baselines
// can't be measured per-op, so no speedup may be claimed.
TEST(Harness, BootstrapSpeedupGatedWhenBaselineBelowFloor) {
    std::vector<double> base(30, 100.0), opt(30, 50.0);
    SpeedupResult s = bootstrap_speedup(base, opt, /*floor_ns=*/200.0);
    EXPECT_FALSE(s.significant);
}

// --- T26 technique kernels: variant equivalence (CI gate, portable) ---------
// The benchmark NUMBERS live in bench_results.md (VM-only, environment-
// dependent). What CI locks here is the invariant that an optimization must not
// change the ANSWER, only the speed: baseline and optimized variants of each
// technique must agree on every input.

// (b) ring wrap: constexpr MASK (seq & (N-1)) must equal runtime seq % N for
// all sequence numbers, including past the 32-bit and N boundaries.
TEST(TechniqueB, MaskAndModuloAgreeAcrossWraps) {
    constexpr std::size_t N = 1024;  // power of two (SPSC ring invariant)
    for (std::size_t s = 0; s < 200000; ++s) {
        EXPECT_EQ((ring_wrap<WrapMode::Mask>(s, N)),
                  (ring_wrap<WrapMode::Modulo>(s, N)));
    }
}

// (c) branch hints steer code layout, never results: hinted and unhinted
// variants must sum a mixed hot/cold stream identically.
TEST(TechniqueC, HintedAndUnhintedAgreeOnMixedStream) {
    std::vector<std::int32_t> data(50000);
    for (std::size_t i = 0; i < data.size(); ++i) {
        // ~1 in 64 negative → exercises the rare cold path deterministically.
        data[i] = (i % 64 == 0) ? -static_cast<std::int32_t>(i)
                                : static_cast<std::int32_t>(i);
    }
    EXPECT_EQ((process_branch_stream<HintMode::None>(data.data(), data.size())),
              (process_branch_stream<HintMode::Hinted>(data.data(), data.size())));
}

// (d) prefetch is a cache hint, never changes the result: prefetched and plain
// best-bid scans must return the same index across empty / single / mixed books.
TEST(TechniqueD, PrefetchedAndPlainScanAgree) {
    constexpr int N = 1024;
    std::vector<std::int32_t> qty(N, 0);
    auto check = [&] {
        EXPECT_EQ((scan_best_bid<PrefetchMode::None>(qty.data(), N)),
                  (scan_best_bid<PrefetchMode::Prefetch>(qty.data(), N)));
    };
    check();                       // empty → -1
    qty[700] = 5;                  // single non-empty level
    check();
    qty[0] = 9; qty[1023] = 3;     // edges populated
    check();
}

// (a) the padding policy itself is the invariant: at CACHELINE = 128, the
// aligned counters / padded slots must occupy separate cache lines, and the
// packed variants must fit within one — this is what the false-sharing
// benchmark toggles, and it ties back to T00's host=128 width.
TEST(TechniqueA, PaddingPolicySeparatesLinesAtCacheline) {
    EXPECT_EQ(CACHELINE, 128u);                            // T00 host width
    // (a1) counters
    EXPECT_GE(alignof(TwoCounters<true>), CACHELINE);
    EXPECT_GE(sizeof(TwoCounters<true>), 2 * CACHELINE);   // a line each
    EXPECT_LT(sizeof(TwoCounters<false>), CACHELINE);      // packed: same line
    // (a2) slots
    EXPECT_GE(alignof(PaddedSlot<true>), CACHELINE);
    EXPECT_GE(sizeof(PaddedSlot<true>), CACHELINE);        // one full line
    EXPECT_LT(sizeof(PaddedSlot<false>), CACHELINE);       // packed 24 B
}

// (f) the cache-OFF ring variant (UseCachedPosition=false) must stay lossless
// and FIFO — toggling the optimization changes speed, never delivery order.
TEST(TechniqueF, NoCacheRingIsLosslessAndFifo) {
    SPSCRingBuffer<int, 4, /*UseCachedPosition=*/false> ring;
    int out = -1;
    EXPECT_FALSE(ring.pop(out));            // empty
    for (int v : {10, 20, 30, 40}) EXPECT_TRUE(ring.push(v));  // fill to capacity 4
    EXPECT_FALSE(ring.push(50));            // full -> reject
    EXPECT_TRUE(ring.pop(out)); EXPECT_EQ(out, 10);
    EXPECT_TRUE(ring.pop(out)); EXPECT_EQ(out, 20);
    EXPECT_TRUE(ring.push(50));             // space freed -> tail wraps
    EXPECT_TRUE(ring.pop(out)); EXPECT_EQ(out, 30);
    EXPECT_TRUE(ring.pop(out)); EXPECT_EQ(out, 40);
    EXPECT_TRUE(ring.pop(out)); EXPECT_EQ(out, 50);
    EXPECT_FALSE(ring.pop(out));            // empty again
}

// (e) NEON vectorization must not change the answer: the vcgtq_s32 lane-count
// must equal the scalar count over a deterministic pos/zero/neg mix. ARM-only.
#if defined(__aarch64__)
TEST(TechniqueE, NeonAndScalarDepthCountAgree) {
    constexpr int N = 1024;  // multiple of 4
    std::vector<std::int32_t> qty(N);
    for (int i = 0; i < N; ++i) {
        qty[i] = (i % 3 == 0) ? 0 : (i % 3 == 1 ? i : -i);  // pos / zero / neg
    }
    EXPECT_EQ((count_nonempty_levels<SimdMode::Scalar>(qty.data(), N)),
              (count_nonempty_levels<SimdMode::Neon>(qty.data(), N)));
}
#endif  // __aarch64__

// (68) Hardware smoke: the real virtual counter must advance, cntfrq must be
// sane, and the batch-aggregate glue must produce a positive, finite per-op ns
// from a known-size workload. Values aren't asserted (hardware-dependent) —
// this proves the asm + glue path works on the VM. ARM-only.
#if defined(__aarch64__)
TEST(Harness, VirtualCounterAdvancesAndBatchGlueProducesNs) {
    const std::uint64_t cntfrq = read_counter_frequency();
    EXPECT_GT(cntfrq, 0u);

    const std::uint64_t a = read_virtual_count();
    volatile std::uint64_t spin = 0;
    for (int k = 0; k < 100000; ++k) spin += static_cast<std::uint64_t>(k);
    const std::uint64_t b = read_virtual_count();
    EXPECT_GT(b, a);  // counter moved forward

    constexpr std::size_t K = 1000;
    volatile std::uint64_t acc = 0;
    BatchStats bs = run_batch_aggregate(K, /*R=*/30, cntfrq, [&] {
        for (std::size_t i = 0; i < K; ++i) acc += i;
    });
    EXPECT_GT(bs.mean_per_op_ns, 0.0);
    EXPECT_TRUE(std::isfinite(bs.mean_per_op_ns));
    EXPECT_TRUE(std::isfinite(bs.stddev_ns));
}
#endif  // __aarch64__

// --- T34: intended-send-time stamp + paced producer -------------------------

// (69) Pacing math is pure and deterministic (cntfrq injected, no hardware):
// event i's intended send tick is start + i*cntfrq/rate. At 24 MHz and 1M
// events/sec the spacing is exactly 24 ticks; i=0 is due at start; the
// schedule is monotone. This is the coordinated-omission-critical contract:
// the schedule depends only on (start, i, rate), never on when pushes landed.
TEST(PacedProducer, IntendedTickScheduleIsExactAndMonotone) {
    constexpr std::uint64_t MHZ24 = 24'000'000ull;
    constexpr std::uint64_t RATE  = 1'000'000ull;  // 1M events/sec
    const std::uint64_t start = 1'000;

    EXPECT_EQ(intended_send_tick(start, 0, MHZ24, RATE), start);
    EXPECT_EQ(intended_send_tick(start, 1, MHZ24, RATE), start + 24);
    EXPECT_EQ(intended_send_tick(start, 10, MHZ24, RATE), start + 240);

    std::uint64_t prev = 0;
    for (std::uint64_t i = 0; i < 1000; ++i) {
        const std::uint64_t due = intended_send_tick(start, i, MHZ24, RATE);
        EXPECT_GE(due, prev);  // monotone schedule
        prev = due;
    }
}

// (70) Paced engine run: at `rate` events/sec, n events cannot finish faster
// than n/rate wall time — the producer waits for each event's intended tick.
// Lossless invariants must survive pacing unchanged. ARM-only (the pacer reads
// the hardware virtual counter).
#if defined(__aarch64__)
TEST(Engine, PacedRunTakesAtLeastNOverRateAndStaysLossless) {
    constexpr std::uint64_t N    = 50'000;
    constexpr std::uint64_t RATE = 500'000;  // -> floor of 0.1 s wall time
    Engine engine(/*seed=*/42);
    engine.set_paced_rate(RATE);

    const auto t0 = std::chrono::steady_clock::now();
    EngineResult r = engine.run(N);
    const auto t1 = std::chrono::steady_clock::now();
    const double secs = std::chrono::duration<double>(t1 - t0).count();

    // Floor is (N-1)/rate, not N/rate: event i is due at start + i/rate, so
    // the LAST event's deadline is (N-1)/rate after start. Asserting N/rate
    // would flake on a machine that drains + joins within one 2 us interval.
    EXPECT_GE(secs, static_cast<double>(N - 1) / RATE);
    EXPECT_EQ(r.events_emitted, N);
    EXPECT_EQ(r.events_received, N);  // lossless under pacing
    EXPECT_EQ(r.gap_count, 0u);
    EXPECT_EQ(r.dup_count, 0u);
    // T36: the engine reports its pipeline active window (spawn -> last join,
    // excluding recorder finalization); it can't be zero and can't exceed the
    // wall time measured around the whole run() call.
    EXPECT_GT(r.pipeline_ticks, 0u);
    const double pipeline_secs =
        ticks_to_ns(r.pipeline_ticks, read_counter_frequency()) / 1e9;
    EXPECT_LE(pipeline_secs, secs);
}
#endif  // __aarch64__

// --- T35: tick-to-book recording + p99.9/max --------------------------------

// (71) PercentileStats tail extension: p99.9 and max, same index convention as
// the existing percentiles (idx = floor(p*(n-1))), deterministic at 1 GHz
// (1 tick == 1 ns). n=2000 scrambled desc = sorted asc 1..2000:
//   p99.9 = sorted[floor(0.999*1999)] = sorted[1997] = 1998, max = 2000.
TEST(Harness, PercentileRecorderReportsP999AndMax) {
    constexpr std::uint64_t GHZ = 1'000'000'000ull;
    constexpr std::size_t   N   = 2000;
    PercentileRecorder rec(N);
    for (std::size_t k = 0; k < N; ++k) rec.record(N - k);  // 2000,1999,...,1
    PercentileStats s = rec.finalize(GHZ);
    EXPECT_NEAR(s.p999_ns, 1998.0, 1e-6);
    EXPECT_NEAR(s.max_ns, 2000.0, 1e-6);
    EXPECT_LE(s.median_ns, s.p99_ns);
    EXPECT_LE(s.p99_ns, s.p999_ns);
    EXPECT_LE(s.p999_ns, s.max_ns);
}

// (72) Tick-to-book recording through the Engine seam: a paced run with
// recording on yields exactly one sample per event received, and the finalized
// stats are ordered and positive. Values are hardware-dependent; only shape is
// asserted. ARM-only (stamps + deltas come from the virtual counter).
#if defined(__aarch64__)
TEST(Engine, PacedRecordedRunYieldsOneOrderedSamplePerEvent) {
    constexpr std::uint64_t N    = 50'000;
    constexpr std::uint64_t RATE = 500'000;
    Engine engine(/*seed=*/42);
    engine.set_paced_rate(RATE);
    engine.set_record_latency(true);
    EngineResult r = engine.run(N);

    EXPECT_EQ(r.events_received, N);
    EXPECT_TRUE(r.latency_valid);
    EXPECT_EQ(r.latency_samples, N);  // one delta per processed event
    EXPECT_GT(r.latency.min_ns, 0.0);
    EXPECT_LE(r.latency.min_ns, r.latency.median_ns);
    EXPECT_LE(r.latency.median_ns, r.latency.p99_ns);
    EXPECT_LE(r.latency.p99_ns, r.latency.p999_ns);
    EXPECT_LE(r.latency.p999_ns, r.latency.max_ns);
}
#endif  // __aarch64__

// (73) Recording is opt-in and pacing-gated: default runs record nothing, and
// recording without a paced rate is a documented no-op (free-run stamps are 0,
// so "now - 0" deltas would be garbage — the engine refuses to record them).
TEST(Engine, RecordingIsOffByDefaultAndRequiresPacing) {
    {
        Engine engine(/*seed=*/42);
        EngineResult r = engine.run(100'000);
        EXPECT_FALSE(r.latency_valid);
        EXPECT_EQ(r.latency_samples, 0u);
    }
    {
        Engine engine(/*seed=*/42);
        engine.set_record_latency(true);  // but no paced rate
        EngineResult r = engine.run(100'000);
        EXPECT_FALSE(r.latency_valid);
        EXPECT_EQ(r.latency_samples, 0u);
    }
}

// --- T39: wire codec (MarketEvent <-> fixed-size datagram) ------------------

// (74) Round-trip: encode -> decode reproduces every MarketEvent field exactly,
// for both ops and both sides. The 64-bit fields carry distinct high bytes so a
// truncated, reordered, or sign-extended field cannot round-trip by luck.
TEST(WireCodec, RoundTripPreservesEveryField) {
    const MarketEvent cases[] = {
        {0x0102030405060708u, 0x1112131415161718u, 0x2122232425262728u,
         LimitOrderBook::QTY_MAX, LimitOrderBook::MAX_LEVELS - 1,
         MarketOp::Add, Side::Bid},
        {0xFFFFFFFFFFFFFFFFu, 0u, 0u, 1, 0, MarketOp::Cancel, Side::Ask},
    };
    for (const MarketEvent& in : cases) {
        std::uint8_t buf[WIRE_DATA_SIZE];
        ASSERT_EQ(encode_event(in, buf), WIRE_DATA_SIZE);
        const WireDecodeResult r = decode_datagram(buf, WIRE_DATA_SIZE);
        ASSERT_EQ(r.status, WireDecodeStatus::Data);
        EXPECT_EQ(r.event.seq, in.seq);
        EXPECT_EQ(r.event.order_id, in.order_id);
        EXPECT_EQ(r.event.send_tick, in.send_tick);
        EXPECT_EQ(r.event.qty, in.qty);
        EXPECT_EQ(r.event.price_idx, in.price_idx);
        EXPECT_EQ(r.event.op, in.op);
        EXPECT_EQ(r.event.side, in.side);
    }
}

// (75) The wire format is a CONTRACT (little-endian, fixed offsets), not an
// accident of struct layout: pin the exact bytes of one representative event so
// a native-endian or offset-shuffling encoder cannot pass by round-tripping.
TEST(WireCodec, WireLayoutIsLittleEndianAtFixedOffsets) {
    const MarketEvent in{0x0102030405060708u, 0x1112131415161718u,
                         0x2122232425262728u, 0x0304, 0x0102,
                         MarketOp::Cancel, Side::Ask};
    std::uint8_t buf[WIRE_DATA_SIZE];
    encode_event(in, buf);
    EXPECT_EQ(buf[0], static_cast<std::uint8_t>(WireMsgType::Data));
    EXPECT_EQ(buf[1], 0x08);   // seq, least-significant byte first
    EXPECT_EQ(buf[8], 0x01);   // seq, most-significant byte last
    EXPECT_EQ(buf[9], 0x18);   // order_id LSB
    EXPECT_EQ(buf[17], 0x28);  // send_tick LSB
    EXPECT_EQ(buf[25], 0x04);  // qty LSB
    EXPECT_EQ(buf[29], 0x02);  // price_idx LSB
    EXPECT_EQ(buf[30], 0x01);  // price_idx MSB
    EXPECT_EQ(buf[31], static_cast<std::uint8_t>(MarketOp::Cancel));
    EXPECT_EQ(buf[32], static_cast<std::uint8_t>(Side::Ask));
}

// (76) Exact-size datagrams only: every truncation of a valid data datagram,
// the empty datagram, and an oversized one are all rejected as Malformed. UDP
// preserves message boundaries, so a wrong length is corruption, not framing.
TEST(WireCodec, TruncatedOversizedAndEmptyAreRejected) {
    const MarketEvent in{1, 2, 3, 4, 5, MarketOp::Add, Side::Bid};
    std::uint8_t data[WIRE_DATA_SIZE];
    encode_event(in, data);
    std::uint8_t big[WIRE_DATA_SIZE + 8] = {};  // valid payload + zero tail
    std::memcpy(big, data, WIRE_DATA_SIZE);
    for (std::size_t len = 0; len < WIRE_DATA_SIZE; ++len) {
        if (len == WIRE_EOS_SIZE) continue;  // 1 byte is the EOS size, tested in (80)
        EXPECT_EQ(decode_datagram(big, len).status, WireDecodeStatus::Malformed)
            << "truncated len=" << len;
    }
    EXPECT_EQ(decode_datagram(big, WIRE_DATA_SIZE + 1).status,
              WireDecodeStatus::Malformed);  // oversized
    EXPECT_EQ(decode_datagram(big, 0).status, WireDecodeStatus::Malformed);
}

// (77) Range validation, price axis: the decoder enforces the book's OWN bound
// (price_idx < MAX_LEVELS) and rejects rather than clamps — an out-of-range
// index must never reach add_order's asserted precondition. Encode does not
// validate (it trusts the in-process simulator), which is exactly what lets the
// test forge hostile datagrams through the public seam.
TEST(WireCodec, OutOfRangePriceIdxIsRejectedAtTheBoundary) {
    MarketEvent ev{1, 2, 3, 4, LimitOrderBook::MAX_LEVELS - 1,
                   MarketOp::Add, Side::Bid};
    std::uint8_t buf[WIRE_DATA_SIZE];
    encode_event(ev, buf);
    EXPECT_EQ(decode_datagram(buf, WIRE_DATA_SIZE).status,
              WireDecodeStatus::Data);  // last valid index accepted
    ev.price_idx = LimitOrderBook::MAX_LEVELS;  // first invalid index
    encode_event(ev, buf);
    EXPECT_EQ(decode_datagram(buf, WIRE_DATA_SIZE).status,
              WireDecodeStatus::Malformed);
    ev.price_idx = 0xFFFF;
    encode_event(ev, buf);
    EXPECT_EQ(decode_datagram(buf, WIRE_DATA_SIZE).status,
              WireDecodeStatus::Malformed);
}

// (78) Range validation, qty: [1, QTY_MAX] exactly. Zero, QTY_MAX+1, and a
// negative qty (whose two's-complement wire image is a huge unsigned value)
// are all rejected; both closed-interval endpoints are accepted.
TEST(WireCodec, QtyOutsideOneToMaxIsRejected) {
    MarketEvent ev{1, 2, 3, 1, 5, MarketOp::Add, Side::Bid};
    std::uint8_t buf[WIRE_DATA_SIZE];
    const auto status_of = [&](std::int32_t qty) {
        ev.qty = qty;
        encode_event(ev, buf);
        return decode_datagram(buf, WIRE_DATA_SIZE).status;
    };
    EXPECT_EQ(status_of(1), WireDecodeStatus::Data);
    EXPECT_EQ(status_of(LimitOrderBook::QTY_MAX), WireDecodeStatus::Data);
    EXPECT_EQ(status_of(0), WireDecodeStatus::Malformed);
    EXPECT_EQ(status_of(LimitOrderBook::QTY_MAX + 1), WireDecodeStatus::Malformed);
    EXPECT_EQ(status_of(-1), WireDecodeStatus::Malformed);
}

// (79) Enum bytes and the type tag: op/side bytes beyond their last enumerator
// are rejected, as is an unknown leading type byte — a datagram from a
// different (or future) protocol version must not decode as data.
TEST(WireCodec, BadOpSideAndTypeBytesAreRejected) {
    const MarketEvent ok{1, 2, 3, 4, 5, MarketOp::Add, Side::Bid};
    std::uint8_t buf[WIRE_DATA_SIZE];

    MarketEvent ev = ok;
    ev.op = static_cast<MarketOp>(2);  // first value past Cancel
    encode_event(ev, buf);
    EXPECT_EQ(decode_datagram(buf, WIRE_DATA_SIZE).status,
              WireDecodeStatus::Malformed);

    ev = ok;
    ev.side = static_cast<Side>(0xFF);
    encode_event(ev, buf);
    EXPECT_EQ(decode_datagram(buf, WIRE_DATA_SIZE).status,
              WireDecodeStatus::Malformed);

    encode_event(ok, buf);
    buf[0] = 0x00;  // unknown type tag on an otherwise valid data payload
    EXPECT_EQ(decode_datagram(buf, WIRE_DATA_SIZE).status,
              WireDecodeStatus::Malformed);
}

// (80) End-of-stream: the 1-byte control datagram decodes as Eos, is distinct
// from every data decode, and is itself size-exact — an EOS tag with trailing
// bytes or a data-sized EOS is Malformed, never a silent shutdown signal.
TEST(WireCodec, EosEncodesDecodesAndIsSizeExact) {
    std::uint8_t eos[WIRE_EOS_SIZE];
    ASSERT_EQ(encode_eos(eos), WIRE_EOS_SIZE);
    EXPECT_EQ(decode_datagram(eos, WIRE_EOS_SIZE).status, WireDecodeStatus::Eos);

    std::uint8_t padded[WIRE_DATA_SIZE] = {};
    padded[0] = static_cast<std::uint8_t>(WireMsgType::Eos);
    EXPECT_EQ(decode_datagram(padded, 2).status, WireDecodeStatus::Malformed);
    EXPECT_EQ(decode_datagram(padded, WIRE_DATA_SIZE).status,
              WireDecodeStatus::Malformed);

    const MarketEvent in{1, 2, 3, 4, 5, MarketOp::Add, Side::Bid};
    std::uint8_t data[WIRE_DATA_SIZE];
    encode_event(in, data);
    EXPECT_NE(decode_datagram(data, WIRE_DATA_SIZE).status, WireDecodeStatus::Eos);
}

// main() is provided by GTest::gtest_main (linked in CMakeLists.txt).
