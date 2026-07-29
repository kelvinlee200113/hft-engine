// hft-engine-mvp — Engine: the 3-thread pipeline wiring + CPU pinning (T16).
//
// Wires the seams built in T13–T15 into one live pipeline:
//   T1 (core 0)  MarketDataSimulator  -> market ring
//   T2 (core 1)  market ring -> SequenceTracker -> LimitOrderBook -> log ring
//   T3 (core 2)  log ring -> ColdPathLogger::render -> stderr
//
// Concurrency model:
//   - Two SPSC rings; each ring has exactly one producer and one consumer
//     (T2 wears both hats: consumer of the market ring, producer of the log
//     ring). Single-writer counters => cheap acquire/release, no CAS.
//   - Normal completion is data-driven: each producer publishes a release-store
//     done flag after its last push; each
//     consumer drains until (ring empty AND predecessor done), reading the flag
//     with acquire and then rechecking the ring. The post-acquire recheck makes
//     the producer's final publication visible before declaring the ring drained.
//   - A fatal sequence gap requests cooperative producer stop before shutdown.
//   - Threads pinned to cores 0/1/2 via pthread_setaffinity_np (Linux/VM only);
//     pinning makes the rings' cache-line padding pay off (no false sharing
//     across cores). Best-effort: correctness does not depend on it.
//
// Hot-path loop bodies (T1 produce, T2 consume) are user-dictated per the PRD
// "builder owns the hot path" rule; the lifecycle/pinning/aggregation plumbing
// and the cold T3 drain loop are scaffolding.
#pragma once

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <memory>
#include <optional>
#include <span>
#include <stop_token>
#include <thread>

#if defined(__linux__)
#include <pthread.h>
#include <sched.h>
#endif

#include "bench_harness.hpp"  // read_virtual_count, intended_send_tick (T34)
#include "cold_path_logger.hpp"
#include "limit_order_book.hpp"
#include "log_message.hpp"
#include "market_data_simulator.hpp"
#include "market_event.hpp"
#include "sequence_tracker.hpp"
#include "types.hpp"

enum class DrainState { Item, Retry, Drained };

// Try to pop one item from an SPSC ring whose producer publishes `done` only
// after its final successful push. A failed pop before the acquire-load cannot
// prove the ring is drained: the final push may land between those operations.
// After observing done=true, recheck once. The acquire synchronizes with the
// producer's release and makes every earlier ring publication visible to that
// second pop.
template <typename Ring, typename Item>
DrainState pop_or_drained(Ring& ring, const std::atomic<bool>& done, Item& out) {
    if (ring.pop(out)) {
        return DrainState::Item;
    }
    if (!done.load(std::memory_order_acquire)) {
        return DrainState::Retry;
    }
    return ring.pop(out) ? DrainState::Item : DrainState::Drained;
}

// Per-run tallies. Each field is written by exactly one thread and read only
// after join() establishes happens-before, and distinct fields are distinct
// memory locations — so plain (non-atomic) members are race-free here.
enum class EngineStatus { Completed, SequenceGap };

struct EngineResult {
    EngineStatus  status             = EngineStatus::Completed;
    std::uint64_t events_emitted     = 0;  // T1: pushes into the market ring
    std::uint64_t events_received    = 0;  // T2: pops from the market ring
    std::uint64_t gap_count          = 0;  // T2: SequenceTracker gaps
    std::uint64_t dup_count          = 0;  // T2: SequenceTracker duplicates
    std::uint64_t log_drops          = 0;  // T2: log_hot returned false (Option A)
    std::size_t   rejected_crossings = 0;  // book: crossing add_orders bounced
    std::size_t   final_active_orders = 0;
    std::uint64_t gap_lines          = 0;
    std::uint64_t stats_lines        = 0;  // T3: Stats messages rendered
    std::uint64_t summary_lines      = 0;  // T3: Summary messages rendered
    // T35 tick-to-book latency (paced + recording runs only). Finalized on the
    // main thread after join — never on the hot path. latency_valid gates the
    // stats: false means "no samples were recorded" (recording off, or no
    // paced rate), NOT "latency was zero".
    bool            latency_valid   = false;
    std::uint64_t   latency_samples = 0;
    PercentileStats latency{};
    // T36: pipeline active window in raw virtual-counter ticks — first thread
    // spawned to last thread joined, EXCLUDING run()'s recorder finalization
    // (a multi-million-sample sort). Callers deriving throughput must use
    // this, not wall time around run(): timing around run() charges the
    // finalize epilogue to the pipeline and understates throughput. ARM-only
    // (virtual counter); stays 0 elsewhere.
    std::uint64_t pipeline_ticks = 0;
};

// T17: emit one stats snapshot every this many processed events. Event-counted
// window (not time-based): the per-event cost is a counter bump + compare, and
// we read the clock exactly once per window to derive ops/sec.
inline constexpr std::uint64_t STATS_INTERVAL = 1u << 16;  // 65536
inline constexpr std::uint64_t PRODUCER_BATCH_SIZE = 64;

inline constexpr std::uint64_t producer_batch_end(std::uint64_t batch_begin,
                                                  std::uint64_t n_events) {
    const std::uint64_t remaining = n_events - batch_begin;
    return batch_begin +
           (remaining < PRODUCER_BATCH_SIZE ? remaining : PRODUCER_BATCH_SIZE);
}

class Engine {
public:
    explicit Engine(std::uint64_t seed) : seed_(seed) {}

    // On success, process n_events and drain both rings. On a sequence gap,
    // stop before further book mutation, drain logging, and return failure;
    // queued market events are abandoned.
    EngineResult run(std::uint64_t n_events);

    // Replay an explicit event sequence through the same three-thread pipeline.
    EngineResult run_events(std::span<const MarketEvent> events);

    // T34: pace the producer at a fixed offered rate (events/sec). Event i is
    // pushed no earlier than its intended send tick (start + i*cntfrq/rate)
    // and stamped with that INTENDED time — never the actual push time — so a
    // producer that falls behind schedule accrues the backlog into every
    // affected event's measured latency (the coordinated-omission fix).
    // 0 (default) = free-run: no schedule, no counter reads, stamp 0 —
    // behavior identical to the pre-T34 engine. ARM-only when nonzero (the
    // pacer reads the hardware virtual counter).
    void set_paced_rate(std::uint64_t events_per_sec) {
        paced_rate_ = events_per_sec;
    }

    // T35: record per-event tick-to-book latency (now - send_tick, measured on
    // T2 after the book apply) into a pre-sized recorder. Requires a paced
    // rate: free-run stamps are 0, so "now - 0" would be garbage — without
    // pacing this is a documented no-op (latency_valid stays false). Off by
    // default: default runs take the exact pre-T35 consumer path.
    void set_record_latency(bool on) { record_latency_ = on; }

private:
    template <typename NextEvent>
    EngineResult run_source(std::uint64_t n_events, NextEvent next_event);

    // Best-effort pin of the CURRENT thread to one core. Linux-only
    // (pthread_setaffinity_np); a no-op elsewhere. Failure is non-fatal — the
    // pipeline is correct unpinned; pinning only affects cache locality.
    static void pin_to_core(int core) {
#if defined(__linux__)
        cpu_set_t set;
        CPU_ZERO(&set);
        CPU_SET(core, &set);
        pthread_setaffinity_np(pthread_self(), sizeof(set), &set);
#else
        (void)core;
#endif
    }

    std::uint64_t seed_;
    std::uint64_t paced_rate_     = 0;      // events/sec; 0 = free-run (T34)
    bool          record_latency_ = false;  // tick-to-book recording (T35)
};

inline EngineResult Engine::run(std::uint64_t n_events) {
    MarketDataSimulator sim(seed_);
    return run_source(n_events, [&sim] { return sim.next(); });
}

inline EngineResult Engine::run_events(std::span<const MarketEvent> events) {
    return run_source(events.size(),
                      [events, cursor = std::size_t{0}]() mutable {
                          return events[cursor++];
                      });
}

template <typename NextEvent>
inline EngineResult Engine::run_source(std::uint64_t n_events,
                                       NextEvent next_event) {
    // These objects are large and must outlive all worker threads.
    auto market = std::make_unique<MarketRing>();
    auto logr   = std::make_unique<LogRing>();
    auto book   = std::make_unique<LimitOrderBook>();

    SequenceTracker     tracker;
    ColdPathLogger      logger;

    std::atomic<bool> producing_done{false};  // T1 announces -> T2 reads
    std::atomic<bool> consuming_done{false};  // T2 announces -> T3 reads
    // T2 publishes this before consuming_done; T3 reads it only after acquire.
    std::optional<LogMessage> terminal_log;

    EngineResult r;

    // T35: tick-to-book recorder, pre-sized to n_events and allocated HERE
    // (cold, before any thread starts) so T2's record() is a single indexed
    // store. Only exists when recording is on AND the run is paced — free-run
    // stamps are 0 and would yield garbage deltas (see set_record_latency).
    // Null recorder = recording off; T2 checks one hoisted pointer.
#if defined(__aarch64__)
    const bool recording = record_latency_ && paced_rate_ > 0;
#else
    // Stamps need the ARM virtual counter; [[maybe_unused]] because every use
    // below sits behind #if __aarch64__.
    [[maybe_unused]] const bool recording = false;
#endif
    std::unique_ptr<PercentileRecorder> latency_rec =
        recording ? std::make_unique<PercentileRecorder>(n_events) : nullptr;
    [[maybe_unused]] PercentileRecorder* const recp = latency_rec.get();

    // T36: pipeline window opens here — after the cold allocations above,
    // before the first thread spawns.
#if defined(__aarch64__)
    const std::uint64_t pipeline_start = read_virtual_count();
#endif

    // --- T1: producer (core 0) — USER-DICTATED hot path -------------------
    // Outer loop bounded by the event count N; inner loop spins on a full ring
    // during normal completion. A fatal sequence gap requests cooperative stop;
    // the done flag is published after the producer's final successful push.
    //
    // T34 paced mode (paced_rate_ > 0): spin until event i's intended send
    // tick, then stamp that intended time into the event. Free-run keeps the
    // pre-T34 loop body exactly: no counter reads, stamp stays 0.
    std::jthread t1([&](std::stop_token stop_token) {
        pin_to_core(0);
        std::uint64_t emitted = 0;
#if defined(__aarch64__)
        if (paced_rate_ > 0) {
            const std::uint64_t cntfrq = read_counter_frequency();
            const std::uint64_t start  = read_virtual_count();
            for (std::uint64_t i = 0; i < n_events; ++i) {
                if (stop_token.stop_requested()) break;
                MarketEvent ev = next_event();
                const std::uint64_t due =
                    intended_send_tick(start, i, cntfrq, paced_rate_);
                while (read_virtual_count() < due) {
                    if (stop_token.stop_requested()) break;
                }
                if (stop_token.stop_requested()) break;
                ev.send_tick = due;
                bool pushed = market->push(ev);
                while (!pushed) {
                    if (stop_token.stop_requested()) break;
                    pushed = market->push(ev);
                }
                if (!pushed) break;
                ++emitted;
            }
        } else
#endif  // __aarch64__
        {
            std::uint64_t i = 0;
            bool stop_producing = false;
            while (i < n_events && !stop_producing) {
                if (stop_token.stop_requested()) break;
                const std::uint64_t batch_end = producer_batch_end(i, n_events);
                while (i < batch_end) {
                    MarketEvent ev = next_event();
                    bool pushed = market->push(ev);
                    while (!pushed) {
                        if (stop_token.stop_requested()) {
                            stop_producing = true;
                            break;
                        }
                        pushed = market->push(ev);
                    }
                    if (!pushed) break;
                    ++emitted;
                    ++i;
                }
            }
        }
        producing_done.store(true, std::memory_order_release);
        r.events_emitted = emitted;
    });

    // --- T2: LOB owner (core 1) — USER-DICTATED hot path ------------------
    // Drain-after-done: keep going while (has stuff) OR (not done); break only
    // on (empty AND done). Classify before touching the book — only Process
    // mutates the LOB; the two anomalies (Dup, Gap) log to the cold path and
    // never fire on a lossless in-order ring. expected_seq is snapshotted
    // BEFORE classify (classify may advance it).
    std::jthread t2([&] {
        pin_to_core(1);
        std::uint64_t received = 0;
        std::uint64_t log_drops = 0;
        std::uint64_t since_stats = 0;                       // events this window
        auto last_tick = std::chrono::steady_clock::now();   // window start
        while (true) {
            MarketEvent ev;
            const DrainState state = pop_or_drained(*market, producing_done, ev);
            if (state == DrainState::Item) {
                ++received;
                const std::uint64_t expected = tracker.expected_seq();
                const SequenceTracker::Action action = tracker.classify(ev.seq);
                if (action == SequenceTracker::Action::Process) {
                    if (ev.op == MarketOp::Add) {
                        book->add_order(ev.side, ev.price_idx, ev.qty, ev.order_id);
                    } else {
                        book->cancel_order(ev.order_id);
                    }
#if defined(__aarch64__)
                    // T35: tick-to-book delta, recorded AFTER the book apply.
                    // Valid cross-thread: cntvct_el0 is architecturally
                    // synchronized across cores, and T1 stamped before the
                    // ring push, so now >= send_tick always. One predicted
                    // branch when off (recp == nullptr, never taken).
                    if (recp) {
                        recp->record(read_virtual_count() - ev.send_tick);
                    }
#endif  // __aarch64__
                } else if (action == SequenceTracker::Action::DropDuplicate) {
                    if (!log_hot(*logr, LogMessage{
                            static_cast<std::uint16_t>(LogTag::SeqDuplicate),
                            0, expected, ev.seq, 0})) {
                        ++log_drops;
                    }
                } else {  // Gap
                    r.status = EngineStatus::SequenceGap;
                    t1.request_stop();
                    terminal_log = LogMessage{
                        static_cast<std::uint16_t>(LogTag::SeqGap),
                        0, expected, ev.seq, 0};
                    break;
                }
                // T17 stats tick: once per STATS_INTERVAL processed events,
                // snapshot book/index health into one bit-packed Stats message.
                // One steady_clock read per window keeps the hot path cheap.
                if (++since_stats >= STATS_INTERVAL) {
                    since_stats = 0;
                    const auto now = std::chrono::steady_clock::now();
                    const std::uint64_t ns = static_cast<std::uint64_t>(
                        std::chrono::duration_cast<std::chrono::nanoseconds>(
                            now - last_tick).count());
                    last_tick = now;
                    const std::uint64_t ops =
                        ns ? STATS_INTERVAL * 1'000'000'000ull / ns : 0;
                    // b: two signed int32 halves (NO_BID=-1 sign-extends back).
                    const std::uint64_t b =
                        static_cast<std::uint32_t>(book->best_bid_cached()) |
                        (static_cast<std::uint64_t>(static_cast<std::uint32_t>(
                             book->best_ask_cached())) << 32);
                    // c: three 21-bit lanes; mask confines each to its lane.
                    const std::uint64_t c =
                        (static_cast<std::uint64_t>(book->pool().acquired_count()) & 0x1FFFFFull) |
                        ((static_cast<std::uint64_t>(book->index_active_count()) & 0x1FFFFFull) << 21) |
                        ((static_cast<std::uint64_t>(book->index_max_probe()) & 0x1FFFFFull) << 42);
                    if (!log_hot(*logr, LogMessage{
                            static_cast<std::uint16_t>(LogTag::Stats),
                            0, ops, b, c})) {
                        ++log_drops;
                    }
                }
                continue;
            }
            if (state == DrainState::Drained) {
                break;
            }
        }
        // T17 shutdown summary: two messages of unbounded counters (NOT packed
        // -- each gets full 64-bit slots). Pushed BEFORE consuming_done so T3
        // can never break the drain before rendering them; spin-push so neither
        // is lost to a transiently-full ring (lossless, like T1's producer).
        const LogMessage summ0{static_cast<std::uint16_t>(LogTag::Summary), 0,
                               book->rejected_crossings(), log_drops,
                               tracker.gap_count()};
        const LogMessage summ1{static_cast<std::uint16_t>(LogTag::Summary), 1,
                               tracker.dup_count(), book->index_max_probe(), 0};
        while (!log_hot(*logr, summ0)) { /* full: spin, lossless */ }
        while (!log_hot(*logr, summ1)) { /* full: spin, lossless */ }
        consuming_done.store(true, std::memory_order_release);
        r.events_received    = received;
        r.gap_count          = tracker.gap_count();
        r.dup_count          = tracker.dup_count();
        r.log_drops          = log_drops;
        r.rejected_crossings = book->rejected_crossings();
        r.final_active_orders = book->index_active_count();
    });

    // --- T3: cold-path logger (core 2) — scaffolding ----------------------
    // Spin-then-sleep drain: render each message to stderr; when the ring is
    // idle, back off so the cold thread doesn't burn a core. Same drain-after-
    // done shape as T2, against the log ring + consuming_done.
    std::jthread t3([&] {
        pin_to_core(2);
        LogMessage msg;
        while (true) {
            const DrainState state = pop_or_drained(*logr, consuming_done, msg);
            if (state == DrainState::Item) {
                std::fputs(logger.render(msg).c_str(), stderr);
                std::fputc('\n', stderr);
                // T17: tally what we rendered, by tag. T3 is the sole writer of
                // these fields and they're read only after join -> race-free.
                if (static_cast<LogTag>(msg.tag) == LogTag::Stats) {
                    ++r.stats_lines;
                } else if (static_cast<LogTag>(msg.tag) == LogTag::Summary) {
                    ++r.summary_lines;
                } else if (static_cast<LogTag>(msg.tag) == LogTag::SeqGap) {
                    ++r.gap_lines;
                }
                continue;
            }
            if (state == DrainState::Drained) {
                if (terminal_log) {
                    std::fputs(logger.render(*terminal_log).c_str(), stderr);
                    std::fputc('\n', stderr);
                    ++r.gap_lines;
                }
                break;
            }
            std::this_thread::sleep_for(std::chrono::microseconds(50));
        }
    });

    t1.join();
    t2.join();
    t3.join();

#if defined(__aarch64__)
    // T36: pipeline window closes at last join — finalize below is excluded.
    r.pipeline_ticks = read_virtual_count() - pipeline_start;

    // Sort and convert samples after all threads have joined.
    if (r.status == EngineStatus::Completed && recording &&
        latency_rec->count() > 0) {
        r.latency_samples = latency_rec->count();
        r.latency         = latency_rec->finalize(read_counter_frequency());
        r.latency_valid   = true;
    }
#endif  // __aarch64__
    return r;
}
