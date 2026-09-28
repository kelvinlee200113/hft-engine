// Tick-to-book latency under paced load. Calibration includes the measurement
// probe, ladder rates are derived from measured capacity, and any loss,
// duplicate, gap, or missing sample invalidates the run.
#include <algorithm>
#include <cinttypes>
#include <cstdint>
#include <cstdio>
#include <iostream>
#include <vector>

#include "bench_harness.hpp"
#include "benchmark_validation.hpp"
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

double median(std::vector<double> samples) {
    std::sort(samples.begin(), samples.end());
    const std::size_t mid = samples.size() / 2;
    if (samples.size() % 2 == 1) return samples[mid];
    return (samples[mid - 1] + samples[mid]) / 2.0;
}

}  // namespace

int main(int argc, char** argv) {
#if !defined(__linux__)
    std::fprintf(stderr, "hft_bench_latency: measured runs require Linux ARM64 CPU affinity.\n");
    return 2;
#endif
    std::uint64_t seed   = 42;
    std::uint64_t events = 4'000'000;
    std::uint64_t passes = 5;
    std::uint64_t latency_passes = 3;
    for (int i = 1; i < argc; ++i) {
        if (std::sscanf(argv[i], "--seed=%" SCNu64, &seed) == 1) continue;
        if (std::sscanf(argv[i], "--events=%" SCNu64, &events) == 1) continue;
        if (std::sscanf(argv[i], "--cal-passes=%" SCNu64, &passes) == 1) continue;
        if (std::sscanf(argv[i], "--latency-passes=%" SCNu64,
                        &latency_passes) == 1) continue;
        std::fprintf(stderr,
                     "usage: %s [--seed=N] [--events=N] [--cal-passes=N] "
                     "[--latency-passes=N]\n",
                     argv[0]);
        return 2;
    }
    if (events == 0 || passes == 0 || latency_passes == 0) {
        std::fprintf(stderr,
                     "hft_bench_latency: --events, --cal-passes, and "
                     "--latency-passes must be > 0\n");
        return 2;
    }

    const std::uint64_t cntfrq = read_counter_frequency();
    std::printf("# Tick-to-book tail latency — paced-ladder driver\n\n");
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
    emit_platform_metadata(std::cout);
    std::printf("- CPU affinity: each run requires successful pinning to CPUs 0/1/2.\n\n");

    // rate == 0 measures free-run throughput; rate > 0 includes the probe.
    auto timed_pass = [&](std::uint64_t rate, const char* label,
                          std::uint64_t p) -> double {
        Engine engine(seed);
        if (rate > 0) {
            engine.set_paced_rate(rate);
            engine.set_record_latency(true);
        }
        const EngineResult r = engine.run(events);
        if (!std::all_of(r.thread_pinned.begin(), r.thread_pinned.end(),
                         [](bool pinned) { return pinned; })) {
            std::fprintf(stderr, "FAIL: required CPU affinity was not established.\n");
            return 0.0;
        }
        if (!benchmark_lossless(r, events) || r.pipeline_ticks == 0) {
            std::fprintf(stderr,
                         "FAIL: %s pass %" PRIu64 " violated pipeline "
                         "invariants (emitted=%" PRIu64 " received=%" PRIu64
                         " applied=%" PRIu64 " reason=%s gaps=%" PRIu64 " dups=%" PRIu64 ")\n",
                         label, p, r.events_emitted, r.events_received,
                         r.events_applied, book_update_result_name(r.book_failure),
                         r.gap_count, r.dup_count);
            return 0.0;
        }
        // Exclude post-run percentile sorting from pipeline throughput.
        const double secs = ticks_to_ns(r.pipeline_ticks, cntfrq) / 1e9;
        const double tp   = static_cast<double>(r.events_applied) / secs;
        std::printf("- %s pass %" PRIu64 ": %" PRIu64
                    " events in %.3f s -> %.0f events/s\n",
                    label, p, events, secs, tp);
        return tp;
    };

    std::printf("## Calibration — median sustained throughput\n\n");
    std::vector<double> freerun_samples;
    freerun_samples.reserve(passes);
    for (std::uint64_t p = 1; p <= passes; ++p) {
        const double tp = timed_pass(0, "free-run (recording off)", p);
        if (tp == 0.0) return 1;
        freerun_samples.push_back(tp);
    }
    const double freerun_tp = median(freerun_samples);

    // An unattainable rate measures full-probe throughput at saturation.
    const std::uint64_t sat_rate =
        static_cast<std::uint64_t>(2.0 * freerun_tp);
    std::vector<double> measured_samples;
    measured_samples.reserve(passes);
    for (std::uint64_t p = 1; p <= passes; ++p) {
        const double tp = timed_pass(sat_rate, "saturated (recording on)", p);
        if (tp == 0.0) return 1;
        measured_samples.push_back(tp);
    }
    const double measured_tp = median(measured_samples);

    std::printf("\n- Free-run median (uninstrumented): %.0f events/s\n", freerun_tp);
    std::printf("- Median sustained throughput of the measured system "
                "(recording on; ladder base): %.0f events/s\n", measured_tp);
    std::printf("- Disclosed probe effect (isb + counter read per event): "
                "%.0f%% of free-run throughput retained\n\n",
                100.0 * measured_tp / freerun_tp);

    // Paced ladder with latency recording enabled.
    constexpr int   N_LOADS       = 3;
    constexpr int   PCTS[N_LOADS] = {25, 50, 80};
    PercentileStats stats[N_LOADS];
    std::uint64_t   rates[N_LOADS];

    std::printf("## Paced ladder — median tick-to-book percentiles by offered load\n\n");
    std::printf("Each reported percentile is the median of %" PRIu64
                " lossless runs at the same rate; max is the worst observed "
                "sample across those runs.\n\n", latency_passes);
    std::printf("| Offered load | Rate (events/s) | Runs | Samples/run | p50 (ns) | "
                "p99 (ns) | p99.9 (ns) | max (ns) |\n");
    std::printf("|---|---|---|---|---|---|---|---|\n");
    for (int k = 0; k < N_LOADS; ++k) {
        const std::uint64_t rate = static_cast<std::uint64_t>(
            measured_tp * static_cast<double>(PCTS[k]) / 100.0);
        std::vector<double> min_samples;
        std::vector<double> median_samples;
        std::vector<double> p99_samples;
        std::vector<double> p999_samples;
        std::vector<double> max_samples;
        std::vector<double> stddev_samples;
        for (std::uint64_t p = 1; p <= latency_passes; ++p) {
            Engine engine(seed);
            engine.set_paced_rate(rate);
            engine.set_record_latency(true);
            const EngineResult r = engine.run(events);
            if (!std::all_of(r.thread_pinned.begin(), r.thread_pinned.end(),
                             [](bool pinned) { return pinned; })) {
                std::fprintf(stderr, "FAIL: required CPU affinity was not established.\n");
                return 1;
            }
            if (!benchmark_lossless(r, events) || !r.latency_valid ||
                r.latency_samples != events) {
                std::fprintf(stderr,
                             "FAIL: %d%% rung pass %" PRIu64
                             " violated invariants (emitted=%" PRIu64
                             " received=%" PRIu64 " gaps=%" PRIu64
                             " dups=%" PRIu64 " latency_valid=%d samples=%" PRIu64
                             ")\n",
                             PCTS[k], p, r.events_emitted, r.events_received,
                             r.gap_count, r.dup_count,
                             static_cast<int>(r.latency_valid), r.latency_samples);
                return 1;
            }
            if (r.log_drops != 0) {
                std::fprintf(stderr,
                             "note: %d%% rung pass %" PRIu64 " dropped %" PRIu64
                             " cold-path stats messages (Option A, by design)\n",
                             PCTS[k], p, r.log_drops);
            }
            min_samples.push_back(r.latency.min_ns);
            median_samples.push_back(r.latency.median_ns);
            p99_samples.push_back(r.latency.p99_ns);
            p999_samples.push_back(r.latency.p999_ns);
            max_samples.push_back(r.latency.max_ns);
            stddev_samples.push_back(r.latency.stddev_ns);
        }

        rates[k] = rate;
        stats[k] = PercentileStats{
            median(min_samples),
            median(median_samples),
            median(p99_samples),
            median(p999_samples),
            *std::max_element(max_samples.begin(), max_samples.end()),
            median(stddev_samples),
            median(median_samples) < resolution_floor_ns(cntfrq),
        };
        std::printf("| %d%% | %" PRIu64 " | %" PRIu64 " | %" PRIu64
                    " | %.0f | %.0f | %.0f | %.0f |\n",
                    PCTS[k], rate, latency_passes, events, stats[k].median_ns,
                    stats[k].p99_ns, stats[k].p999_ns, stats[k].max_ns);
    }

    // Low-load medians below the resolution floor are not precise values.
    for (int k = 0; k < N_LOADS; ++k) {
        if (stats[k].below_floor) {
            std::printf("\nNote: %d%% rung p50 (%.0f ns) is below the %.4g ns "
                        "resolution floor — read it as \"<= a few ticks\", "
                        "not a resolved value.\n",
                        PCTS[k], stats[k].median_ns, resolution_floor_ns(cntfrq));
        }
    }

    // Tail shape by offered load.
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
