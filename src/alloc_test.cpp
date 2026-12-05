// Runtime check for the "allocation-free" claim: counts heap allocations made
// by the calling thread while the book and the book-owner path run. Separate
// binary because it replaces global operator new (and malloc on glibc).
#include <gtest/gtest.h>

#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <memory>
#include <new>
#include <random>
#include <unordered_map>
#include <vector>

#include "limit_order_book.hpp"
#include "log_message.hpp"
#include "market_data_simulator.hpp"
#include "market_event.hpp"
#include "sequence_tracker.hpp"

namespace {
thread_local bool          counting = false;
thread_local std::uint64_t allocs   = 0;
void note() noexcept { if (counting) ++allocs; }

void* checked(std::size_t n) {
    note();
    if (void* p = std::malloc(n == 0 ? 1 : n)) return p;
    throw std::bad_alloc();
}
void* checked_aligned(std::size_t n, std::align_val_t a) {
    note();
    void*             p     = nullptr;
    const std::size_t align = static_cast<std::size_t>(a) < sizeof(void*)
                                  ? sizeof(void*) : static_cast<std::size_t>(a);
    if (posix_memalign(&p, align, n == 0 ? 1 : n) == 0) return p;
    throw std::bad_alloc();
}

// Runs fn and returns how many allocations this thread made inside it.
template <class Fn>
std::uint64_t allocations_in(Fn&& fn) {
    allocs   = 0;
    counting = true;
    fn();
    counting = false;
    return allocs;
}
}  // namespace

void* operator new(std::size_t n) { return checked(n); }
void* operator new[](std::size_t n) { return checked(n); }
void* operator new(std::size_t n, std::align_val_t a) { return checked_aligned(n, a); }
void* operator new[](std::size_t n, std::align_val_t a) { return checked_aligned(n, a); }
void  operator delete(void* p) noexcept { std::free(p); }
void  operator delete[](void* p) noexcept { std::free(p); }
void  operator delete(void* p, std::size_t) noexcept { std::free(p); }
void  operator delete[](void* p, std::size_t) noexcept { std::free(p); }
void  operator delete(void* p, std::align_val_t) noexcept { std::free(p); }
void  operator delete[](void* p, std::align_val_t) noexcept { std::free(p); }
void  operator delete(void* p, std::size_t, std::align_val_t) noexcept { std::free(p); }
void  operator delete[](void* p, std::size_t, std::align_val_t) noexcept { std::free(p); }

// glibc only: also catch direct C allocations. Skipped under sanitizers, which
// own these symbols.
#if defined(__GLIBC__) && !defined(__SANITIZE_THREAD__) && !defined(__SANITIZE_ADDRESS__)
#define COUNTS_MALLOC 1
extern "C" {
void* __libc_malloc(std::size_t);
void* __libc_calloc(std::size_t, std::size_t);
void* __libc_realloc(void*, std::size_t);
void* malloc(std::size_t n) { note(); return __libc_malloc(n); }
void* calloc(std::size_t c, std::size_t n) { note(); return __libc_calloc(c, n); }
void* realloc(void* p, std::size_t n) { note(); return __libc_realloc(p, n); }
}
#else
#define COUNTS_MALLOC 0
#endif

// The counter must be able to fail, or a zero below means nothing.
TEST(AllocCounter, SeesOperatorNew) {
    // Direct calls: the compiler may elide a new-expression it can see through.
    void* volatile p = nullptr;
    EXPECT_GE(allocations_in([&] { p = ::operator new(8); }), 1u);
    ::operator delete(p);
    void* volatile q = nullptr;
    EXPECT_GE(allocations_in([&] { q = ::operator new(128, std::align_val_t{128}); }), 1u);
    ::operator delete(q, std::align_val_t{128});
}

TEST(AllocCounter, SeesMallocOnGlibc) {
    if (!COUNTS_MALLOC) GTEST_SKIP() << "malloc is only counted on plain glibc builds";
    void* volatile p = nullptr;
    EXPECT_GE(allocations_in([&] { p = std::malloc(64); }), 1u);
    std::free(p);
}

// Why the book does not use it: reserve() prepares buckets, not nodes.
TEST(AllocCounter, ReservedUnorderedMapStillAllocatesPerInsert) {
    std::unordered_map<OrderId, int> map;
    map.reserve(1000);
    EXPECT_GE(allocations_in([&] { for (OrderId i = 0; i < 1000; ++i) map.emplace(i, 0); }), 1000u);
    EXPECT_EQ(map.size(), 1000u);
}

TEST(HotPathAllocations, SimulatorStreamOnBookIsZero) {
    auto                book = std::make_unique<LimitOrderBook>();
    MarketDataSimulator sim(42);
    std::vector<MarketEvent> events;
    for (std::size_t i = 0; i < 1'000'000; ++i) events.push_back(sim.next());
    std::size_t applied = 0;
    const std::uint64_t n = allocations_in([&] {
        for (const MarketEvent& ev : events) {
            applied += static_cast<std::size_t>(
                ev.op == MarketOp::Add
                    ? book->add_order(ev.side, ev.price_idx, ev.qty, ev.order_id)
                    : book->cancel_order(ev.order_id));
        }
    });
    EXPECT_EQ(n, 0u);
    EXPECT_EQ(applied, events.size());
    EXPECT_EQ(book->index_active_count(), sim.live_count());
}

TEST(HotPathAllocations, EveryRejectionPathIsZero) {
    auto book = std::make_unique<LimitOrderBook>();
    ASSERT_TRUE(book->add_order(Side::Bid, 100, 1, 1));
    BookUpdateResult dup{}, cross{}, invalid{}, dry{}, dry_dup{};
    bool             unknown = true;
    EXPECT_EQ(allocations_in([&] {
        dup     = book->add_order_result(Side::Bid, 100, 1, 1);
        cross   = book->add_order_result(Side::Ask, 100, 1, 2);
        invalid = book->add_order_result(Side::Bid, -1, 1, 3);
        unknown = book->cancel_order(999'999);
        for (OrderId id = 2; id <= POOL_CAPACITY; ++id) book->add_order(Side::Bid, 100, 1, id);
        dry     = book->add_order_result(Side::Bid, 100, 1, POOL_CAPACITY + 1);
        dry_dup = book->add_order_result(Side::Bid, 100, 1, 1);
        for (OrderId id = 1; id <= POOL_CAPACITY; ++id) book->cancel_order(id);
    }), 0u);
    EXPECT_EQ(dup, BookUpdateResult::DuplicateOrderId);
    EXPECT_EQ(cross, BookUpdateResult::CrossingUnsupported);
    EXPECT_EQ(invalid, BookUpdateResult::InvalidInput);
    EXPECT_EQ(dry, BookUpdateResult::PoolExhausted);
    EXPECT_EQ(dry_dup, BookUpdateResult::DuplicateOrderId);
    EXPECT_FALSE(unknown);
    EXPECT_EQ(book->index_active_count(), 0u);
}

// The book-owner steps in order: event ring, sequence check, book, log ring.
// Driven by one thread so one counter sees the whole path.
TEST(HotPathAllocations, RingsSequenceBookAndLogAreZero) {
    auto            book   = std::make_unique<LimitOrderBook>();
    auto            market = std::make_unique<MarketRing>();
    auto            logr   = std::make_unique<LogRing>();
    SequenceTracker tracker;
    MarketDataSimulator sim(7);
    std::vector<MarketEvent> events;
    for (std::size_t i = 0; i < 200'000; ++i) events.push_back(sim.next());
    std::size_t applied = 0, logged = 0, dropped = 0;
    const std::uint64_t n = allocations_in([&] {
        for (const MarketEvent& in : events) {
            MarketEvent ev{};
            if (!market->push(in) || !market->pop(ev)) return;
            if (tracker.classify(ev.seq) != SequenceTracker::Action::Process) return;
            applied += static_cast<std::size_t>(
                ev.op == MarketOp::Add
                    ? book->add_order(ev.side, ev.price_idx, ev.qty, ev.order_id)
                    : book->cancel_order(ev.order_id));
            // Never drained, so this also covers the full-ring drop path.
            if (log_hot(*logr, LogMessage{1, 0, ev.seq, 0, 0})) ++logged;
            else ++dropped;
        }
    });
    EXPECT_EQ(n, 0u);
    EXPECT_EQ(applied, events.size());
    EXPECT_GT(logged, 0u);
    EXPECT_GT(dropped, 0u);
}
