#include "fuzzer_harness.hpp"
#include "bench_harness.hpp"
#include "benchmark_validation.hpp"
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


TEST(SpscRing, PopEmptyReturnsFalse) {
    SPSCRingBuffer<int, 4> ring;
    int out = -1;
    EXPECT_FALSE(ring.pop(out));
}

TEST(SpscRing, PushFullReturnsFalse) {
    SPSCRingBuffer<int, 4> ring;
    for (int i = 0; i < 4; ++i) EXPECT_TRUE(ring.push(i));  // fill to capacity
    EXPECT_FALSE(ring.push(99));                            // full -> reject
}

TEST(SpscRing, CapacityOne) {
    SPSCRingBuffer<int, 1> ring;    // smallest power-of-2 capacity
    EXPECT_TRUE(ring.push(7));      // 1 slot now occupied -> full
    EXPECT_FALSE(ring.push(8));     // full after a single push
    int out = -1;
    EXPECT_TRUE(ring.pop(out));
    EXPECT_EQ(out, 7);
    EXPECT_FALSE(ring.pop(out));    // empty after a single pop
}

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

TEST(SpscRing, FifoOrder) {
    SPSCRingBuffer<int, 8> ring;
    for (int i = 0; i < 8; ++i) EXPECT_TRUE(ring.push(i));
    for (int i = 0; i < 8; ++i) {
        int out = -1;
        EXPECT_TRUE(ring.pop(out));
        EXPECT_EQ(out, i);
    }
}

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

TEST(OrderPool, AcquireFromFreshPoolReturnsNonNull) {
    OrderPool pool;
    EXPECT_NE(pool.acquire(), nullptr);
}

TEST(OrderPool, ReleasedNodeIsHandedBackOut) {
    OrderPool pool;
    OrderNode* a = pool.acquire();
    pool.release(a);
    OrderNode* b = pool.acquire();
    EXPECT_EQ(a, b);
}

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

static_assert(alignof(PriceLevel) == 128, "PriceLevel must start on a cache line");
static_assert(sizeof(PriceLevel) % 128 == 0, "PriceLevel must fill whole cache lines");


TEST(OrderIndex, InsertOneAndFindReturnsSameHandle) {
    OrderIndex<16> idx;
    OrderNode node{};  // the index stores the pointer; node contents don't matter
    EXPECT_TRUE(idx.insert(42, &node));
    auto found = idx.find(42);
    ASSERT_TRUE(found.has_value());
    EXPECT_EQ(*found, &node);
}

TEST(OrderIndex, FindMissingIdReturnsNullopt) {
    OrderIndex<16> idx;
    OrderNode node{};
    ASSERT_TRUE(idx.insert(42, &node));
    EXPECT_FALSE(idx.find(43).has_value());  // miss with the table non-empty
}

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

TEST(OrderIndex, EraseRemovesEntryAndRejectsMissingId) {
    OrderIndex<16> idx;
    OrderNode node{};
    EXPECT_FALSE(idx.erase(42));  // nothing inserted yet
    ASSERT_TRUE(idx.insert(42, &node));
    EXPECT_TRUE(idx.erase(42));
    EXPECT_FALSE(idx.find(42).has_value());
    EXPECT_FALSE(idx.erase(42));  // second erase: already gone
}


namespace {
constexpr std::uint64_t test_splitmix64(std::uint64_t x) {
    x = (x ^ (x >> 30)) * 0xbf58476d1ce4e5b9ULL;
    x = (x ^ (x >> 27)) * 0x94d049bb133111ebULL;
    return x ^ (x >> 31);
}

template <std::size_t Cap>
std::vector<OrderId> ids_with_home(std::size_t slot, std::size_t count) {
    std::vector<OrderId> ids;
    for (OrderId id = 1; ids.size() < count; ++id) {
        if ((test_splitmix64(id) & (Cap - 1)) == slot) ids.push_back(id);
    }
    return ids;
}
}  // namespace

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
    EXPECT_LE(max_probe, 32u) << "probe clustering exceeded expected bound";
}


TEST(LimitOrderBook, AddOneBidUpdatesBestBidCache) {
    LimitOrderBook book;
    EXPECT_TRUE(book.add_order(Side::Bid, 700, 10, 42));
    EXPECT_EQ(book.best_bid_cached(), 700);
}

TEST(LimitOrderBook, CancelOnlyOrderEmptiesBookAndResetsCache) {
    LimitOrderBook book;
    ASSERT_TRUE(book.add_order(Side::Bid, 700, 10, 42));
    EXPECT_TRUE(book.cancel_order(42));
    EXPECT_EQ(book.best_bid_cached(), LimitOrderBook::NO_BID);
}

TEST(LimitOrderBook, CancelBestBidWalksDownToSurvivor) {
    LimitOrderBook book;
    ASSERT_TRUE(book.add_order(Side::Bid, 650, 5, 1));
    ASSERT_TRUE(book.add_order(Side::Bid, 700, 10, 2));
    ASSERT_EQ(book.best_bid_cached(), 700);
    EXPECT_TRUE(book.cancel_order(2));
    EXPECT_EQ(book.best_bid_cached(), 650);  // walked 699..651 empty, found 650
}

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

TEST(LimitOrderBook, DuplicateIdAndExhaustedPoolAreRejected) {
    LimitOrderBook book;
    ASSERT_TRUE(book.add_order(Side::Bid, 700, 10, 42));
    EXPECT_FALSE(book.add_order(Side::Ask, 800, 5, 42));  // dup id -> reject
    EXPECT_EQ(book.best_bid_cached(), 700);   // original intact
    EXPECT_EQ(book.best_ask_cached(), LimitOrderBook::NO_ASK);  // no ghost ask

    for (OrderId id = 1; id < POOL_CAPACITY; ++id) {
        ASSERT_TRUE(book.add_order(Side::Bid, 100, 1, 1000000 + id));
    }
    EXPECT_FALSE(book.add_order(Side::Bid, 100, 1, 999));  // pool dry -> reject
    EXPECT_TRUE(book.cancel_order(42));        // book still fully functional
    EXPECT_TRUE(book.add_order(Side::Bid, 100, 1, 999));   // freed node reused
}

TEST(LimitOrderBook, OutOfRangePriceIdxIsRejectedInEveryBuild) {
    LimitOrderBook book;
    EXPECT_FALSE(book.add_order(Side::Bid, -1, 1, 1));
    EXPECT_FALSE(book.add_order(Side::Ask, LimitOrderBook::MAX_LEVELS, 1, 2));
}


TEST(LimitOrderBook, BidAtOrAboveBestAskIsRejected) {
    LimitOrderBook book;
    ASSERT_TRUE(book.add_order(Side::Ask, 500, 10, 1));
    EXPECT_FALSE(book.add_order(Side::Bid, 500, 5, 2));  // at the touch
    EXPECT_FALSE(book.add_order(Side::Bid, 501, 5, 3));  // through the book
    EXPECT_EQ(book.rejected_crossings(), 2u);
}

TEST(LimitOrderBook, AskAtOrBelowBestBidIsRejected) {
    LimitOrderBook book;
    ASSERT_TRUE(book.add_order(Side::Bid, 500, 10, 1));
    EXPECT_FALSE(book.add_order(Side::Ask, 500, 5, 2));  // at the touch
    EXPECT_FALSE(book.add_order(Side::Ask, 499, 5, 3));  // through the book
    EXPECT_EQ(book.rejected_crossings(), 2u);
}

TEST(LimitOrderBook, NonCrossingAndEmptySideAddsAreNotCounted) {
    LimitOrderBook book;
    EXPECT_TRUE(book.add_order(Side::Bid, 1023, 5, 1));  // vs empty ask side
    EXPECT_TRUE(book.cancel_order(1));
    EXPECT_TRUE(book.add_order(Side::Ask, 0, 5, 2));     // vs empty bid side
    EXPECT_TRUE(book.cancel_order(2));  // clear it: an ask resting at 0 would
    EXPECT_TRUE(book.add_order(Side::Ask, 500, 10, 3));
    EXPECT_TRUE(book.add_order(Side::Bid, 499, 10, 4));  // tightest legal spread
    EXPECT_EQ(book.rejected_crossings(), 0u);
}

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

    for (OrderId id = 0; id < POOL_CAPACITY; ++id) {
        ASSERT_FALSE(book.add_order(Side::Bid, 500, 5, 10000000 + id));
    }
    for (OrderId id = 0; id + 2 < POOL_CAPACITY; ++id) {
        ASSERT_TRUE(book.add_order(Side::Bid, 400, 1, 20000000 + id));
    }
    EXPECT_FALSE(book.add_order(Side::Bid, 400, 1, 999));  // dry, not crossing
    EXPECT_EQ(book.rejected_crossings(), 1u + POOL_CAPACITY);  // dry != crossing
}

TEST(LimitOrderBook, RejectCauseIsAttributableNotJustBoolean) {
    LimitOrderBook book;
    ASSERT_TRUE(book.add_order(Side::Ask, 500, 10, 1));

    EXPECT_FALSE(book.add_order(Side::Bid, 500, 5, 2));   // crossing
    EXPECT_FALSE(book.add_order(Side::Ask, 501, 5, 1));   // duplicate id
    EXPECT_EQ(book.rejected_crossings(), 1u);
    EXPECT_EQ(book.dup_id_rejects(), 1u);
    EXPECT_EQ(book.pool_exhausted_rejects(), 0u);         // pool untouched

    // Fill the pool, then one more: only that add is a capacity failure.
    for (OrderId id = 0; id + 1 < POOL_CAPACITY; ++id) {
        ASSERT_TRUE(book.add_order(Side::Ask, 600, 1, 1000 + id));
    }
    EXPECT_FALSE(book.add_order(Side::Ask, 600, 1, 999999));
    EXPECT_EQ(book.pool_exhausted_rejects(), 1u);
    EXPECT_EQ(book.dup_id_rejects(), 1u);                 // unchanged
    EXPECT_EQ(book.rejected_crossings(), 1u);             // unchanged
}

TEST(OrderPool, PeakAcquiredIsAHighWaterMarkNotLiveCount) {
    OrderPool pool;
    EXPECT_EQ(pool.peak_acquired_count(), 0u);

    std::vector<OrderNode*> held;
    for (int i = 0; i < 100; ++i) held.push_back(pool.acquire());
    EXPECT_EQ(pool.acquired_count(), 100u);
    EXPECT_EQ(pool.peak_acquired_count(), 100u);

    for (OrderNode* n : held) pool.release(n);
    EXPECT_EQ(pool.acquired_count(), 0u);
    EXPECT_EQ(pool.peak_acquired_count(), 100u);  // peak survives the drain
}

TEST(LimitOrderBook, FullPoolDuplicateDoesNotCountAsExhaustion) {
    auto book = std::make_unique<LimitOrderBook>();
    for (OrderId id = 0; id < POOL_CAPACITY; ++id) {
        ASSERT_TRUE(book->add_order(Side::Bid, 100, 1, id));
    }
    EXPECT_FALSE(book->add_order(Side::Bid, 100, 1, 0));
    EXPECT_EQ(book->dup_id_rejects(), 1u);
    EXPECT_EQ(book->pool_exhausted_rejects(), 0u);
    EXPECT_EQ(book->index_active_count(), POOL_CAPACITY);
    EXPECT_TRUE(book->cancel_order(0));
    EXPECT_TRUE(book->add_order(Side::Bid, 100, 1, POOL_CAPACITY));
}

TEST(LimitOrderBook, InvalidAddLeavesBookUnchanged) {
    LimitOrderBook book;
    for (const int price : {-1, LimitOrderBook::MAX_LEVELS}) {
        EXPECT_EQ(book.add_order_result(Side::Bid, price, 1, 1),
                  BookUpdateResult::InvalidInput);
    }
    for (const int qty : {-1, 0, LimitOrderBook::QTY_MAX + 1}) {
        EXPECT_EQ(book.add_order_result(Side::Bid, 100, qty, 1),
                  BookUpdateResult::InvalidInput);
    }
    EXPECT_EQ(book.add_order_result(static_cast<Side>(2), 100, 1, 1),
              BookUpdateResult::InvalidInput);
    EXPECT_EQ(book.index_active_count(), 0u);
    EXPECT_EQ(book.pool().acquired_count(), 0u);
    EXPECT_EQ(book.best_bid_cached(), LimitOrderBook::NO_BID);
    EXPECT_EQ(book.best_ask_cached(), LimitOrderBook::NO_ASK);
}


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

TEST(FuzzerHarness, DefaultAdversarialMixRunsCleanFor1MOps) {
    FuzzerHarness fuzz(42);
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


TEST(FuzzerHarness, ReplayLockstepSameSeedMatchesAtEveryIndex) {
    const ReplayReport rep = FuzzerHarness::replay(42, 1'000'000);
    EXPECT_TRUE(rep.ops_matched)
        << "first divergence at iteration " << rep.first_divergence;
    EXPECT_TRUE(rep.fingerprints_equal);
    EXPECT_TRUE(rep.invariants_held);
    EXPECT_EQ(rep.iterations, 1'000'000u);
}

TEST(FuzzerHarness, ReplayDifferentSeedsDivergeAndAreReported) {
    const ReplayReport rep = FuzzerHarness::lockstep(42, 999, 1'000'000);
    EXPECT_FALSE(rep.ops_matched);
    EXPECT_LT(rep.iterations, 1'000'000u);     // stopped at first mismatch
    EXPECT_EQ(rep.first_divergence, rep.iterations);  // index == where it stopped
}

TEST(FuzzerHarness, ReplayTruncatesAtNAndMatchesAFreshRun) {
    constexpr std::uint64_t N = 500'000;
    const ReplayReport rep = FuzzerHarness::replay(7, N);
    EXPECT_TRUE(rep.ops_matched);
    EXPECT_TRUE(rep.fingerprints_equal);
    EXPECT_TRUE(rep.invariants_held);
    EXPECT_EQ(rep.iterations, N);  // stopped exactly at the target iteration

    FuzzerHarness fresh(7);
    fresh.run(N);
    EXPECT_TRUE(rep.final_state == fresh.fingerprint());
}

struct BuggyLOB : LimitOrderBook {
    bool cancel_order(OrderId id) {
        if (!debug_find(id).has_value()) return false;  // unknown id: correct
        return true;                                    // known id: silently lost
    }
};

namespace {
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

TEST(FuzzerMetaTest, FuzzerCatchesSilentlyLostCancelFast) {
    FuzzerHarnessT<BuggyLOB> fuzz(42);
    const FuzzResult         r = fuzz.run(10'000);
    EXPECT_FALSE(r.clean) << "fuzzer missed the injected lost-cancel bug";
    EXPECT_LT(r.fail_iteration, 10'000u);
    ASSERT_NE(r.failed_invariant, nullptr);
}

TEST(FuzzerMetaTest, ReplayStopsWhenIdenticalRunsViolateAnInvariant) {
    const auto rep = FuzzerHarnessT<BuggyLOB>::replay(42, 1000);
    EXPECT_LT(rep.iterations, 1000u);
    EXPECT_FALSE(rep.invariants_held);
    EXPECT_NE(rep.failed_invariant, nullptr);
    EXPECT_EQ(rep.iterations, rep.fail_iteration + 1);
}

TEST(FuzzerMetaTest, ShrinkerMinimizesLostCancelToTinyTrace) {
    FuzzerHarnessT<BuggyLOB> fuzz(42);
    const FuzzResult         r = fuzz.run(10'000);
    ASSERT_FALSE(r.clean);

    const auto minimal = FuzzerHarnessT<BuggyLOB>::shrink(42, r.fail_iteration);
    EXPECT_FALSE(minimal.empty());
    EXPECT_LE(minimal.size(), 16u);
    EXPECT_NE(FuzzerHarnessT<BuggyLOB>::replay_trace(minimal), nullptr)
        << "minimal trace no longer reproduces the failure";

    const auto again = FuzzerHarnessT<BuggyLOB>::shrink(42, r.fail_iteration);
    ASSERT_EQ(minimal.size(), again.size());
    for (std::size_t i = 0; i < minimal.size(); ++i) {
        EXPECT_TRUE(same_op(minimal[i], again[i])) << "diverged at op " << i;
    }
}

TEST(FuzzerMetaTest, ShrinkerDoesNotFalseAlarmOnCorrectBook) {
    const auto trace = FuzzerHarness::shrink(42, 500);
    EXPECT_GT(trace.size(), 16u);  // returned intact (501 ops), not shrunk
}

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

TEST(SequenceTracker, DuplicateIsDroppedAndLeavesBookUnchanged) {
    LimitOrderBook  book;
    SequenceTracker tracker;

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

    feed(MarketEvent{.seq = 0, .order_id = 0, .send_tick = 0, .qty = 5,
                     .price_idx = 100, .op = MarketOp::Add, .side = Side::Bid});
    ASSERT_EQ(book.best_bid_cached(), 100);
    ASSERT_EQ(book.mirror_qty(Side::Bid, 100), 5);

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

TEST(ColdPathLogger, FullRingDropsAndCountsThenCatchesUp) {
    LogRing ring;
    for (std::uint64_t i = 0; i < LOG_RING_M; ++i) {
        ASSERT_TRUE(log_hot(ring, LogMessage{1, 0, i, 0, 0}));
    }
    std::uint64_t drops = 0;
    for (int i = 0; i < 100; ++i) {
        if (!log_hot(ring, LogMessage{1, 0, 0, 0, 0})) ++drops;
    }
    EXPECT_EQ(drops, 100u);
    LogMessage out;
    ASSERT_TRUE(ring.pop(out));
    EXPECT_TRUE(log_hot(ring, LogMessage{2, 0, 42, 0, 0}));
}

TEST(ColdPathLogger, RendersGapMessageFromTagAndNumbers) {
    ColdPathLogger logger;
    const std::string line = logger.render(LogMessage{
        static_cast<std::uint16_t>(LogTag::SeqGap), 0, /*expected=*/7, /*got=*/12, 0});
    EXPECT_NE(line.find("GAP"), std::string::npos);
    EXPECT_NE(line.find("7"), std::string::npos);
    EXPECT_NE(line.find("12"), std::string::npos);
}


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

TEST(Engine, EndToEndSmokeDeliversEveryEventLossless) {
    Engine engine(/*seed=*/42);
    const std::uint64_t N = 1'000'000;
    EngineResult r = engine.run(N);
    EXPECT_EQ(r.events_emitted, N);
    EXPECT_EQ(r.events_received, N);            // every event received
    EXPECT_EQ(r.status, EngineStatus::Completed);
    EXPECT_EQ(r.gap_count, 0u);                 // lossless => clean sequencing
    EXPECT_EQ(r.dup_count, 0u);
    EXPECT_EQ(r.rejected_crossings, 0u);
    EXPECT_EQ(r.events_applied, N);
}

TEST(Engine, FailedBookUpdateStopsBeforeLaterMutation) {
    const std::array<MarketEvent, 3> failures{{
        {.seq = 1, .order_id = 1, .send_tick = 0, .qty = 1, .price_idx = 100,
         .op = MarketOp::Add, .side = Side::Bid},
        {.seq = 1, .order_id = 2, .send_tick = 0, .qty = 1, .price_idx = 100,
         .op = MarketOp::Add, .side = Side::Ask},
        {.seq = 1, .order_id = 999, .send_tick = 0, .qty = 1, .price_idx = 0,
         .op = MarketOp::Cancel, .side = Side::Bid},
    }};
    for (const auto& failure : failures) {
        const std::array<MarketEvent, 3> events{{
            {.seq = 0, .order_id = 1, .send_tick = 0, .qty = 1, .price_idx = 100,
             .op = MarketOp::Add, .side = Side::Bid},
            failure,
            {.seq = 2, .order_id = 1, .send_tick = 0, .qty = 1, .price_idx = 0,
             .op = MarketOp::Cancel, .side = Side::Bid},
        }};
        const auto r = Engine(42).run_events(events);
        EXPECT_EQ(r.status, EngineStatus::BookApplyFailure);
        const auto expected = failure.op == MarketOp::Cancel
            ? BookUpdateResult::UnknownOrderId
            : (failure.side == Side::Ask ? BookUpdateResult::CrossingUnsupported
                                        : BookUpdateResult::DuplicateOrderId);
        EXPECT_EQ(r.book_failure, expected);
        EXPECT_EQ(r.failed_seq, 1u);
        EXPECT_EQ(r.failed_order_id, failure.order_id);
        EXPECT_EQ(r.events_applied, 1u);
        EXPECT_EQ(r.book_failure_lines, 1u);
        EXPECT_FALSE(benchmark_lossless(r, events.size()));
        EXPECT_EQ(r.events_received, 2u);
        EXPECT_EQ(r.final_active_orders, 1u);
    }
}

TEST(Engine, SimulatorEdgeSeedProducesOnlyApplicableEvents) {
    const auto r = Engine(80).run(1000);
    EXPECT_EQ(r.status, EngineStatus::Completed);
    EXPECT_EQ(r.rejected_crossings, 0u);
    EXPECT_EQ(r.events_received, 1000u);
    EXPECT_TRUE(benchmark_lossless(r, 1000));
}

TEST(BenchmarkValidation, ReceivedButRejectedEventsAreNotLossless) {
    auto r = Engine(80).run(1000);
    ASSERT_TRUE(benchmark_lossless(r, 1000));
    --r.events_applied;
    EXPECT_FALSE(benchmark_lossless(r, 1000));
    ++r.events_applied;
    r.status = EngineStatus::BookApplyFailure;
    EXPECT_FALSE(benchmark_lossless(r, 1000));
    r.status = EngineStatus::Completed;
    r.rejected_crossings = 1;
    EXPECT_FALSE(benchmark_lossless(r, 1000));
}

TEST(Engine, FullPoolDuplicateHasSpecificFailureReason) {
    std::vector<MarketEvent> events(POOL_CAPACITY + 2);
    for (std::size_t i = 0; i < events.size(); ++i) {
        events[i] = MarketEvent{.seq = i, .order_id = i, .send_tick = 0,
            .qty = 1, .price_idx = 100, .op = MarketOp::Add, .side = Side::Bid};
    }
    events[POOL_CAPACITY].order_id = 0;
    events.back().op = MarketOp::Cancel;
    events.back().order_id = 1;
    const auto r = Engine(42).run_events(events);
    EXPECT_EQ(r.status, EngineStatus::BookApplyFailure);
    EXPECT_EQ(r.book_failure, BookUpdateResult::DuplicateOrderId);
    EXPECT_EQ(r.events_received, POOL_CAPACITY + 1);
    EXPECT_EQ(r.events_applied, POOL_CAPACITY);
    EXPECT_EQ(r.pool_exhausted_drops, 0u);
    EXPECT_EQ(r.final_active_orders, POOL_CAPACITY);
}

#if defined(__aarch64__)
TEST(Engine, FailedFinalEventCannotProduceValidLatencyResults) {
    const std::array<MarketEvent, 2> events{{
        {.seq = 0, .order_id = 1, .send_tick = 0, .qty = 1, .price_idx = 100,
         .op = MarketOp::Add, .side = Side::Bid},
        {.seq = 1, .order_id = 999, .send_tick = 0, .qty = 1, .price_idx = 0,
         .op = MarketOp::Cancel, .side = Side::Bid},
    }};
    Engine engine(42);
    engine.set_paced_rate(1'000'000);
    engine.set_record_latency(true);
    const auto r = engine.run_events(events);
    EXPECT_EQ(r.events_received, events.size());
    EXPECT_EQ(r.events_applied, 1u);
    EXPECT_EQ(r.book_failure, BookUpdateResult::UnknownOrderId);
    EXPECT_FALSE(r.latency_valid);
    EXPECT_EQ(r.latency_samples, 0u);
    EXPECT_FALSE(benchmark_lossless(r, events.size()));
}
#endif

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
            .order_id = i,
            .send_tick = 0,
            .qty = 1,
            .price_idx = 0,
            .op = MarketOp::Add,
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


TEST(Engine, PoolExhaustionStopsTheRunInsteadOfDroppingOrders) {
    // POOL_CAPACITY non-crossing bids fill the book; the next add has nowhere
    // to go. Prior to this path it returned false and vanished silently.
    constexpr std::uint64_t TRAILING_CANCELS = 16;
    std::vector<MarketEvent> events;
    events.reserve(POOL_CAPACITY + 1 + TRAILING_CANCELS);
    for (std::uint64_t i = 0; i <= POOL_CAPACITY; ++i) {
        MarketEvent e{};
        e.seq       = i;
        e.op        = MarketOp::Add;
        e.side      = Side::Bid;
        e.price_idx = 400;
        e.qty       = 1;
        e.order_id  = i + 1;
        events.push_back(e);
    }
    // Cancels of ids that ARE live. If the engine kept consuming past the
    // capacity failure these would land and shrink the book.
    for (std::uint64_t k = 0; k < TRAILING_CANCELS; ++k) {
        MarketEvent e{};
        e.seq      = POOL_CAPACITY + 1 + k;
        e.op       = MarketOp::Cancel;
        e.order_id = k + 1;
        events.push_back(e);
    }

    Engine engine(/*seed=*/42);
    EngineResult r = engine.run_events(events);

    EXPECT_EQ(r.status, EngineStatus::BookApplyFailure);   // fatal, not silent
    EXPECT_EQ(r.events_applied, POOL_CAPACITY);
    EXPECT_EQ(r.book_failure, BookUpdateResult::PoolExhausted);
    EXPECT_EQ(r.pool_exhausted_drops, 1u);              // exactly the one add
    EXPECT_EQ(r.peak_pool_occupancy, POOL_CAPACITY);
    EXPECT_EQ(r.book_failure_lines, 1u);                     // operator saw a record
    EXPECT_EQ(r.gap_lines, 0u);                         // not a sequencing fault

    // No event after the failing add was applied: consumption stopped at it,
    // and the trailing cancels never reached the book.
    EXPECT_EQ(r.events_received, POOL_CAPACITY + 1);
    // The book holds exactly the adds it accepted -- the failed add left no
    // half-inserted node behind, and no later cancel removed one.
    EXPECT_EQ(r.final_active_orders, POOL_CAPACITY);
}

TEST(Engine, HealthyLongRunNeverExhaustsThePool) {
    Engine engine(/*seed=*/42);
    EngineResult r = engine.run(1'000'000);

    EXPECT_EQ(r.status, EngineStatus::Completed);
    EXPECT_EQ(r.pool_exhausted_drops, 0u);   // the silent-loss bug, regressed
    EXPECT_EQ(r.dup_id_drops, 0u);
    EXPECT_LT(r.peak_pool_occupancy, POOL_CAPACITY);  // headroom remained
}

TEST(MarketDataSim, LiveOrderCountReachesSteadyStateBelowCapacity) {
    // The generator used to mint orders faster than it could retire them, so
    // live count grew monotonically until any fixed pool ran dry.
    // 500k events crosses LIVE_TARGET many times over; keeps TSAN runs cheap.
    MarketDataSimulator sim(42);
    for (int i = 0; i < 500'000; ++i) {
        (void)sim.next();
        ASSERT_LE(sim.live_count(), MarketDataSimulator::LIVE_TARGET);
    }
    EXPECT_GT(sim.live_count(), 0u);
    EXPECT_LT(MarketDataSimulator::LIVE_TARGET, POOL_CAPACITY);  // headroom
}

TEST(Engine, EmitsPeriodicStatsAndShutdownSummary) {
    Engine engine(/*seed=*/42);
    EngineResult r = engine.run(1'000'000);
    EXPECT_GE(r.stats_lines, 1u);    // tick fired, T3 rendered it
    EXPECT_EQ(r.summary_lines, 2u);  // two-message shutdown summary
}


TEST(Harness, TicksToNsConvertsAtKnownFrequency) {
    EXPECT_NEAR(ticks_to_ns(1, 24'000'000ull), 41.6667, 1e-3);
    EXPECT_NEAR(ticks_to_ns(24, 24'000'000ull), 1000.0, 1e-6);
    EXPECT_NEAR(ticks_to_ns(1000, 1'000'000'000ull), 1000.0, 1e-6);
}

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

TEST(Harness, PercentileRecorderFlagsSubFloorMedian) {
    constexpr std::uint64_t MHZ24 = 24'000'000ull;
    constexpr std::size_t   N     = 50;
    PercentileRecorder rec(N);
    for (std::size_t k = 0; k < N; ++k) rec.record(2);  // ~83 ns < ~208 ns floor
    PercentileStats s = rec.finalize(MHZ24);
    EXPECT_TRUE(s.below_floor);
}

TEST(Harness, BatchStatsMeanAndStddev) {
    std::vector<double> per_op = {10.0, 20.0, 30.0, 40.0, 50.0};
    BatchStats b = batch_stats(per_op);
    EXPECT_NEAR(b.mean_per_op_ns, 30.0, 1e-9);
    EXPECT_NEAR(b.stddev_ns, std::sqrt(200.0), 1e-9);
}

TEST(Harness, BootstrapSpeedupSignificantWhenCiExcludesOne) {
    std::vector<double> base(30, 100.0), opt(30, 50.0);
    SpeedupResult s = bootstrap_speedup(base, opt, /*floor_ns=*/10.0);
    EXPECT_TRUE(s.significant);
    EXPECT_NEAR(s.median, 2.0, 1e-6);
    EXPECT_GT(s.ci_lo, 1.0);
}

TEST(Harness, BootstrapSpeedupNoMeasurableImpactWhenOverlapping) {
    std::vector<double> base(30, 100.0), opt(30, 100.0);
    SpeedupResult s = bootstrap_speedup(base, opt, /*floor_ns=*/10.0);
    EXPECT_FALSE(s.significant);
}

TEST(Harness, BootstrapSpeedupGatedWhenBaselineBelowFloor) {
    std::vector<double> base(30, 100.0), opt(30, 50.0);
    SpeedupResult s = bootstrap_speedup(base, opt, /*floor_ns=*/200.0);
    EXPECT_FALSE(s.significant);
}


TEST(TechniqueB, MaskAndModuloAgreeAcrossWraps) {
    constexpr std::size_t N = 1024;  // power of two (SPSC ring invariant)
    for (std::size_t s = 0; s < 200000; ++s) {
        EXPECT_EQ((ring_wrap<WrapMode::Mask>(s, N)),
                  (ring_wrap<WrapMode::Modulo>(s, N)));
    }
}

TEST(TechniqueC, HintedAndUnhintedAgreeOnMixedStream) {
    std::vector<std::int32_t> data(50000);
    for (std::size_t i = 0; i < data.size(); ++i) {
        data[i] = (i % 64 == 0) ? -static_cast<std::int32_t>(i)
                                : static_cast<std::int32_t>(i);
    }
    EXPECT_EQ((process_branch_stream<HintMode::None>(data.data(), data.size())),
              (process_branch_stream<HintMode::Hinted>(data.data(), data.size())));
}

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

TEST(TechniqueA, PaddingPolicySeparatesLinesAtCacheline) {
    EXPECT_EQ(CACHELINE, 128u);
    EXPECT_GE(alignof(TwoCounters<true>), CACHELINE);
    EXPECT_GE(sizeof(TwoCounters<true>), 2 * CACHELINE);   // a line each
    EXPECT_LT(sizeof(TwoCounters<false>), CACHELINE);      // packed: same line
    EXPECT_GE(alignof(PaddedSlot<true>), CACHELINE);
    EXPECT_GE(sizeof(PaddedSlot<true>), CACHELINE);        // one full line
    EXPECT_LT(sizeof(PaddedSlot<false>), CACHELINE);       // packed 24 B
}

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

#if defined(__aarch64__)
TEST(Harness, VirtualCounterAdvancesAndBatchGlueProducesNs) {
    const std::uint64_t cntfrq = read_counter_frequency();
    EXPECT_GT(cntfrq, 0u);

    const std::uint64_t a = read_virtual_count();
    volatile std::uint64_t spin = 0;
    for (int k = 0; k < 100000; ++k) spin = spin + static_cast<std::uint64_t>(k);
    const std::uint64_t b = read_virtual_count();
    EXPECT_GT(b, a);  // counter moved forward

    constexpr std::size_t K = 1000;
    volatile std::uint64_t acc = 0;
    BatchStats bs = run_batch_aggregate(K, /*R=*/30, cntfrq, [&] {
        for (std::size_t i = 0; i < K; ++i) acc = acc + i;
    });
    EXPECT_GT(bs.mean_per_op_ns, 0.0);
    EXPECT_TRUE(std::isfinite(bs.mean_per_op_ns));
    EXPECT_TRUE(std::isfinite(bs.stddev_ns));
}
#endif  // __aarch64__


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

    // Event 0 is due at the start, so N events span N - 1 pacing intervals.
    EXPECT_GE(secs, static_cast<double>(N - 1) / RATE);
    EXPECT_EQ(r.events_emitted, N);
    EXPECT_EQ(r.events_received, N);  // lossless under pacing
    EXPECT_EQ(r.gap_count, 0u);
    EXPECT_EQ(r.dup_count, 0u);
    EXPECT_GT(r.pipeline_ticks, 0u);
    const double pipeline_secs =
        ticks_to_ns(r.pipeline_ticks, read_counter_frequency()) / 1e9;
    EXPECT_LE(pipeline_secs, secs);
}
#endif  // __aarch64__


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
