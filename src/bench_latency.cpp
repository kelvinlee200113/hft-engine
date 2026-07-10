// hft-engine-mvp — T36 tick-to-book tail-latency driver.
//
// Three stages, one binary:
//   1. Calibration: (a) free-run passes measure the uninstrumented pipeline's
//      max throughput; (b) saturation passes — recording ON, paced at an
//      unattainable rate (2x free-run max), so the producer is permanently
//      behind schedule and the pipeline free-runs WITH the probe in place —
//      measure the max sustainable throughput of the system actually being
//      measured. The ladder keys off (b): the per-event isb+counter read on
//      T2 is not free, and deriving rungs from the uninstrumented max would
//      quietly saturate the upper rungs (CO-aware stamps then correctly
//      report a diverging backlog, not steady-state latency). The (a)/(b)
//      gap is reported as the disclosed probe effect. Best of --cal-passes
//      each; the first pass eats warmup.
//   2. Ladder: paced runs at ~25/50/80% of the measured-system max, per-event
//      tick-to-book recording on. Rates are DERIVED from the calibration
//      measurement, never hard-coded.
//   3. Report: the p50/p99/p99.9/max table and the tail-to-median shape
//      ratios. Everything README.md / bench_results.md quotes about tail
//      latency is this binary's stdout, regenerated, never hand-edited —
//      same doctrine as hft_bench_meta / hft_bench_tech.
//
// Any pipeline-invariant violation (lost events, gaps, dups, missing samples)
// makes the numbers unquotable, so the driver exits 1 instead of printing a
// table. T3's cold-path stats/summary lines go to stderr; stdout is the report.
//
// The paced producer and the tick-to-book stamp read the ARM virtual counter,
// so the driver is aarch64-only; elsewhere it explains itself and exits 2.
#include <cinttypes>
#include <cstdint>
#include <cstdio>

#include "bench_harness.hpp"
#include "engine.hpp"

#if !defined(__aarch64__)
int main() {
    std::fprintf(stderr,
                 "hft_bench_latency: the paced ladder needs the ARM virtual "
                 "counter (cntvct_el0); this build is not aarch64.\n");
    return 2;
}
#else

namespace {

// A nominal run must be lossless end to end: every event emitted, received,
// in order, exactly once. (log_drops is NOT gated: Option A stats messages
// may drop by design; the driver reports them instead.)
bool lossless(const EngineResult& r, std::uint64_t n) {
    return r.events_emitted == n && r.events_received == n &&
           r.gap_count == 0 && r.dup_count == 0;
}

}  // namespace

int main(int argc, char** argv) {
    std::uint64_t seed   = 42;
    std::uint64_t events = 4'000'000;
    std::uint64_t passes = 3;
    for (int i = 1; i < argc; ++i) {
        if (std::sscanf(argv[i], "--seed=%" SCNu64, &seed) == 1) continue;
        if (std::sscanf(argv[i], "--events=%" SCNu64, &events) == 1) continue;
        if (std::sscanf(argv[i], "--cal-passes=%" SCNu64, &passes) == 1) continue;
        std::fprintf(stderr, "usage: %s [--seed=N] [--events=N] [--cal-passes=N]\n",
                     argv[0]);
        return 2;
    }
    if (events == 0 || passes == 0) {
        std::fprintf(stderr, "hft_bench_latency: --events and --cal-passes must be > 0\n");
        return 2;
    }

    const std::uint64_t cntfrq = read_counter_frequency();
    std::printf("# Tick-to-book tail latency — paced-ladder driver (T36)\n\n");
    std::printf("- Timer: ARM `cntvct_el0` virtual count register — not a CPU cycle "
                "counter; raw ticks converted via ticks_to_ns.\n");
    std::printf("- `cntfrq_el0`: %" PRIu64 " Hz — %.4g ns/tick period, %.4g ns "
                "resolution floor (5x).\n",
                cntfrq, timer_period_ns(cntfrq), resolution_floor_ns(cntfrq));
    std::printf("- Every sample is tick-quantized: a multiple of the %.4g ns period.\n",
                timer_period_ns(cntfrq));
    std::printf("- Span: intended send time (T1, coordinated-omission-aware stamp) -> "
                "book-apply complete (T2). Cold path (T3) excluded by design.\n");
    std::printf("- Event stream deterministic per seed (seed=%" PRIu64 ", %" PRIu64
                " events/run); timing values are physical and vary run to run.\n",
                seed, events);
    std::printf("- Environment: UTM Ubuntu 26.04 arm64 VM on Apple M4 — shape-based "
                "claims only, no absolute-latency claims.\n\n");

    // --- Stage 1: calibration ----------------------------------------------
    // One timed pass; rate==0 -> free-run recording off, rate>0 -> paced with
    // recording on (latency samples from saturated passes are discarded —
    // only the wall time is used). Returns events/s, or 0 on invariant fail.
    auto timed_pass = [&](std::uint64_t rate, const char* label,
                          std::uint64_t p) -> double {
        Engine engine(seed, /*strict=*/true);
        if (rate > 0) {
            engine.set_paced_rate(rate);
            engine.set_record_latency(true);
        }
        const EngineResult r = engine.run(events);
        if (!lossless(r, events) || r.pipeline_ticks == 0) {
            std::fprintf(stderr,
                         "FAIL: %s pass %" PRIu64 " violated pipeline "
                         "invariants (emitted=%" PRIu64 " received=%" PRIu64
                         " gaps=%" PRIu64 " dups=%" PRIu64 ")\n",
                         label, p, r.events_emitted, r.events_received,
                         r.gap_count, r.dup_count);
            return 0.0;
        }
        // Throughput from the engine's own pipeline window (spawn -> last
        // join), NOT wall time around run(): run()'s epilogue finalizes the
        // recorder (a multi-million-sample sort), and charging that to the
        // pipeline understated saturated throughput by ~30% when first tried.
        const double secs = ticks_to_ns(r.pipeline_ticks, cntfrq) / 1e9;
        const double tp   = static_cast<double>(events) / secs;
        std::printf("- %s pass %" PRIu64 ": %" PRIu64
                    " events in %.3f s -> %.0f events/s\n",
                    label, p, events, secs, tp);
        return tp;
    };

    std::printf("## Calibration — max sustainable throughput\n\n");
    double freerun_tp = 0.0;
    for (std::uint64_t p = 1; p <= passes; ++p) {
        const double tp = timed_pass(0, "free-run (recording off)", p);
        if (tp == 0.0) return 1;
        if (tp > freerun_tp) freerun_tp = tp;
    }
    // Saturation: offered rate deliberately unattainable, so the pipeline
    // free-runs with the full measurement probe (T1 pace check + T2 record).
    const std::uint64_t sat_rate =
        static_cast<std::uint64_t>(2.0 * freerun_tp);
    double max_tp = 0.0;
    for (std::uint64_t p = 1; p <= passes; ++p) {
        const double tp = timed_pass(sat_rate, "saturated (recording on)", p);
        if (tp == 0.0) return 1;
        if (tp > max_tp) max_tp = tp;
    }
    std::printf("\n- Free-run max (uninstrumented): %.0f events/s\n", freerun_tp);
    std::printf("- Max sustainable throughput of the measured system "
                "(recording on; ladder base): %.0f events/s\n", max_tp);
    std::printf("- Disclosed probe effect (isb + counter read per event): "
                "%.0f%% of free-run throughput retained\n\n",
                100.0 * max_tp / freerun_tp);

    // --- Stage 2: paced ladder, recording on ------------------------------
    constexpr int   N_LOADS       = 3;
    constexpr int   PCTS[N_LOADS] = {25, 50, 80};
    PercentileStats stats[N_LOADS];
    std::uint64_t   rates[N_LOADS];

    std::printf("## Paced ladder — tick-to-book latency by offered load\n\n");
    std::printf("| Offered load | Rate (events/s) | Samples | p50 (ns) | p99 (ns) | "
                "p99.9 (ns) | max (ns) |\n");
    std::printf("|---|---|---|---|---|---|---|\n");
    for (int k = 0; k < N_LOADS; ++k) {
        const std::uint64_t rate = static_cast<std::uint64_t>(
            max_tp * static_cast<double>(PCTS[k]) / 100.0);
        Engine engine(seed, /*strict=*/true);
        engine.set_paced_rate(rate);
        engine.set_record_latency(true);
        const EngineResult r = engine.run(events);
        if (!lossless(r, events) || !r.latency_valid ||
            r.latency_samples != events) {
            std::fprintf(stderr,
                         "FAIL: %d%% rung violated invariants (emitted=%" PRIu64
                         " received=%" PRIu64 " gaps=%" PRIu64 " dups=%" PRIu64
                         " latency_valid=%d samples=%" PRIu64 ")\n",
                         PCTS[k], r.events_emitted, r.events_received,
                         r.gap_count, r.dup_count, static_cast<int>(r.latency_valid),
                         r.latency_samples);
            return 1;
        }
        if (r.log_drops != 0) {
            std::fprintf(stderr,
                         "note: %d%% rung dropped %" PRIu64 " cold-path stats "
                         "messages (Option A, by design)\n",
                         PCTS[k], r.log_drops);
        }
        rates[k] = rate;
        stats[k] = r.latency;
        std::printf("| %d%% | %" PRIu64 " | %" PRIu64 " | %.0f | %.0f | %.0f | %.0f |\n",
                    PCTS[k], rate, r.latency_samples, r.latency.median_ns,
                    r.latency.p99_ns, r.latency.p999_ns, r.latency.max_ns);
    }

    // Floor honesty: an idle consumer pops within a couple of ticks, so low-
    // load medians can sit below the 5x resolution floor. Those medians are
    // "unresolvably small", not precise values; the tail (well above the
    // floor) is what is quotable per-value.
    for (int k = 0; k < N_LOADS; ++k) {
        if (stats[k].below_floor) {
            std::printf("\nNote: %d%% rung p50 (%.0f ns) is below the %.4g ns "
                        "resolution floor — read it as \"<= a few ticks\", "
                        "not a resolved value.\n",
                        PCTS[k], stats[k].median_ns, resolution_floor_ns(cntfrq));
        }
    }

    // --- Stage 3: shape ratios (what the docs may quote) -------------------
    std::printf("\n## Shape — tail-to-median ratios\n\n");
    for (int k = 0; k < N_LOADS; ++k) {
        if (stats[k].median_ns <= 0.0) {
            // >= half the deltas landed in tick 0: no ratio is computable.
            std::printf("- %d%% load (%" PRIu64 " events/s): p50 rounded to 0 "
                        "ticks — tail-to-median ratios not computable\n",
                        PCTS[k], rates[k]);
            continue;
        }
        std::printf("- %d%% load (%" PRIu64 " events/s): p99 = %.1fx p50, "
                    "p99.9 = %.1fx p50, max = %.0fx p50\n",
                    PCTS[k], rates[k], stats[k].p99_ns / stats[k].median_ns,
                    stats[k].p999_ns / stats[k].median_ns,
                    stats[k].max_ns / stats[k].median_ns);
    }
    std::printf("- p99.9 trend across 25%% -> 50%% -> 80%% load: "
                "%.0f -> %.0f -> %.0f ns\n",
                stats[0].p999_ns, stats[1].p999_ns, stats[2].p999_ns);
    return 0;
}
#endif  // __aarch64__
