// Three-thread market-data pipeline:
//   T1 (core 0)  MarketDataSimulator  -> market ring
//   T2 (core 1)  market ring -> SequenceTracker -> LimitOrderBook -> log ring
//   T3 (core 2)  log ring -> ColdPathLogger::render -> stderr
//
// Each ring has one producer and one consumer. Normal completion uses
// release/acquire flags plus a final ring recheck; a fatal sequence or book error requests
// cooperative producer stop. CPU affinity is best-effort.
#pragma once

#include <atomic>
#include <array>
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

#include "bench_harness.hpp"
#include "cold_path_logger.hpp"
#include "limit_order_book.hpp"
#include "log_message.hpp"
#include "market_data_simulator.hpp"
#include "market_event.hpp"
#include "sequence_tracker.hpp"
#include "types.hpp"

enum class DrainState { Item, Retry, Drained };

// Recheck after observing completion: the final push may race with the first pop.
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

// Each field has one writer and is read only after join().
enum class EngineStatus { Completed, SequenceGap, BookApplyFailure };

struct EngineResult {
    EngineStatus  status             = EngineStatus::Completed;
    std::uint64_t events_emitted     = 0;
    std::uint64_t events_received    = 0;
    std::uint64_t events_applied     = 0;
    BookUpdateResult book_failure   = BookUpdateResult::Applied;
    std::uint64_t failed_seq         = 0;
    OrderId failed_order_id         = 0;
    std::array<bool, 3> thread_pinned{};  // T1/T2/T3; read after join
    std::uint64_t gap_count          = 0;
    std::uint64_t dup_count          = 0;
    std::uint64_t log_drops          = 0;
    std::size_t   rejected_crossings = 0;
    // Rejected adds by cause. Any rejection is fatal to this pipeline;
    // the standalone book still exposes its rejection policy to callers.
    std::size_t   pool_exhausted_drops = 0;
    std::size_t   dup_id_drops         = 0;
    std::size_t   peak_pool_occupancy  = 0;
    std::size_t   final_active_orders = 0;
    std::uint64_t gap_lines          = 0;
    std::uint64_t book_failure_lines      = 0;
    std::uint64_t stats_lines        = 0;
    std::uint64_t summary_lines      = 0;
    // Finalized after join; valid only for paced runs with recording enabled.
    bool            latency_valid   = false;
    std::uint64_t   latency_samples = 0;
    PercentileStats latency{};
    // First spawn to last join, excluding latency-recorder finalization.
    // ARM virtual-counter ticks; zero on other architectures.
    std::uint64_t pipeline_ticks = 0;
};

// Emit one stats snapshot per event-counted window.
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

    // On success, process n_events and drain both rings. On a sequence gap or rejected book update,
    // stop before further book mutation, drain logging, and return failure;
    // queued market events are abandoned.
    EngineResult run(std::uint64_t n_events);

    // Replay an explicit event sequence through the same three-thread pipeline.
    EngineResult run_events(std::span<const MarketEvent> events);

    // Pace by intended send time so producer backlog remains in the latency
    // measurement. Zero selects free-run mode. ARM-only when nonzero.
    void set_paced_rate(std::uint64_t events_per_sec) {
        paced_rate_ = events_per_sec;
    }

    // Record tick-to-book latency after book apply. This is a no-op in free-run.
    void set_record_latency(bool on) { record_latency_ = on; }

private:
    template <typename NextEvent>
    EngineResult run_source(std::uint64_t n_events, NextEvent next_event);

    // Best-effort pin of the CURRENT thread to one core. Linux-only
    // (pthread_setaffinity_np); a no-op elsewhere. Failure is non-fatal — the
    // pipeline is correct unpinned; pinning only affects cache locality.
    static bool pin_to_core(int core) {
#if defined(__linux__)
        cpu_set_t set;
        CPU_ZERO(&set);
        CPU_SET(core, &set);
        return pthread_setaffinity_np(pthread_self(), sizeof(set), &set) == 0;
#else
        (void)core;
        return false;
#endif
    }

    std::uint64_t seed_;
    std::uint64_t paced_rate_     = 0;
    bool          record_latency_ = false;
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

    // Allocate the recorder before starting threads; T2 performs indexed stores.
#if defined(__aarch64__)
    const bool recording = record_latency_ && paced_rate_ > 0;
#else
    // Event stamps use the ARM virtual counter.
    [[maybe_unused]] const bool recording = false;
#endif
    std::unique_ptr<PercentileRecorder> latency_rec =
        recording ? std::make_unique<PercentileRecorder>(n_events) : nullptr;
    [[maybe_unused]] PercentileRecorder* const recp = latency_rec.get();

    // Open the pipeline window after cold allocations.
#if defined(__aarch64__)
    const std::uint64_t pipeline_start = read_virtual_count();
#endif

    // T1: retry full-ring pushes during normal completion; stop cooperatively
    // after a fatal sequence or book error. Publish completion after the final push.
    std::jthread t1([&](std::stop_token stop_token) {
        r.thread_pinned[0] = pin_to_core(0);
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

    // T2: classify each event before mutating the book, then drain through completion.
    std::jthread t2([&] {
        r.thread_pinned[1] = pin_to_core(1);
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
                    BookUpdateResult applied = BookUpdateResult::InvalidInput;
                    if (ev.op == MarketOp::Add) {
                        applied = book->add_order_result(ev.side, ev.price_idx,
                                                         ev.qty, ev.order_id);
                    } else if (ev.op == MarketOp::Cancel) {
                        applied = book->cancel_order(ev.order_id)
                            ? BookUpdateResult::Applied : BookUpdateResult::UnknownOrderId;
                    }
                    if (applied != BookUpdateResult::Applied) {
                        r.status = EngineStatus::BookApplyFailure;
                        r.book_failure = applied;
                        r.failed_seq = ev.seq;
                        r.failed_order_id = ev.order_id;
                        t1.request_stop();
                        terminal_log = LogMessage{
                            static_cast<std::uint16_t>(LogTag::BookApplyFailure), 0,
                            static_cast<std::uint64_t>(applied), ev.seq, ev.order_id};
                        break;
                    }
                    ++r.events_applied;
#if defined(__aarch64__)
                    // cntvct_el0 is synchronized across cores.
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
                // Pack one health snapshot per stats interval.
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
        // Publish both summaries before announcing completion to T3.
        const LogMessage summ0{static_cast<std::uint16_t>(LogTag::Summary), 0,
                               book->rejected_crossings(), log_drops,
                               tracker.gap_count()};
        const LogMessage summ1{static_cast<std::uint16_t>(LogTag::Summary), 1,
                               tracker.dup_count(), book->index_max_probe(),
                               book->pool().peak_acquired_count()};
        while (!log_hot(*logr, summ0)) { /* full: spin, lossless */ }
        while (!log_hot(*logr, summ1)) { /* full: spin, lossless */ }
        consuming_done.store(true, std::memory_order_release);
        r.events_received    = received;
        r.gap_count          = tracker.gap_count();
        r.dup_count          = tracker.dup_count();
        r.log_drops          = log_drops;
        r.rejected_crossings = book->rejected_crossings();
        r.pool_exhausted_drops = book->pool_exhausted_rejects();
        r.dup_id_drops         = book->dup_id_rejects();
        r.peak_pool_occupancy  = book->pool().peak_acquired_count();
        r.final_active_orders = book->index_active_count();
    });

    // T3: drain log records; sleep briefly when idle.
    std::jthread t3([&] {
        r.thread_pinned[2] = pin_to_core(2);
        LogMessage msg;
        while (true) {
            const DrainState state = pop_or_drained(*logr, consuming_done, msg);
            if (state == DrainState::Item) {
                std::fputs(logger.render(msg).c_str(), stderr);
                std::fputc('\n', stderr);
                // T3 is the sole writer of these counters.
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
                    // One terminal record per run; count it under its own tag.
                    if (static_cast<LogTag>(terminal_log->tag) == LogTag::SeqGap) {
                        ++r.gap_lines;
                    } else {
                        ++r.book_failure_lines;
                    }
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
    // Close the pipeline window before recorder finalization.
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
