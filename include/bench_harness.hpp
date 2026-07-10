#pragma once
// hft-engine-mvp — T25 benchmark harness.
//
// Measurement substrate for the six T26 relative benchmarks. Units are
// NANOSECONDS, not cycles: the clock is the ARM virtual count register
// `cntvct_el0` ticking at `cntfrq_el0` (~24 MHz on Apple Silicon, ~41 ns
// period) — a virtual *count* register, NOT a CPU cycle counter. See
// CONTEXT.md ("Virtual Counter", "Percentile Recorder", "Resolution Floor").
//
// Naming is CI-enforced (T29b): the timer helper is `read_virtual_count()`,
// never `read_cycle_counter()` / `rdtsc()`; readings are ticks/ns, never cycles.
#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <ostream>
#include <vector>

// --- Timer ------------------------------------------------------------------
// ARM-only. The pure conversion helpers below take cntfrq as a parameter so
// unit tests are deterministic and do not touch hardware registers.
#if defined(__aarch64__)
// Raw virtual count. Leading `isb` is an instruction barrier: it stops
// out-of-order execution from floating the counter read outside the region
// being timed. The separator must be "\n\t", NOT ";": Darwin's assembler
// treats ';' as a comment start in AArch64 asm, which silently drops the
// `mrs` and leaves the output register unwritten (garbage reads on macOS
// builds); GNU as accepts both, so "\n\t" is the portable spelling.
inline std::uint64_t read_virtual_count() {
    std::uint64_t v;
    asm volatile("isb\n\tmrs %0, cntvct_el0" : "=r"(v));
    return v;
}

// Counter frequency (Hz). Constant for the life of the process.
inline std::uint64_t read_counter_frequency() {
    std::uint64_t f;
    asm volatile("mrs %0, cntfrq_el0" : "=r"(f));
    return f;
}
#endif  // __aarch64__

// --- Pure conversion (deterministic; cntfrq injected) -----------------------
// Convert a raw tick delta to nanoseconds: ticks * 1e9 / cntfrq.
inline double ticks_to_ns(std::uint64_t ticks, std::uint64_t cntfrq) {
    return static_cast<double>(ticks) * 1e9 / static_cast<double>(cntfrq);
}

// --- Paced-producer schedule (T34) -------------------------------------------
// Event i's intended send tick at a fixed offered rate (events/sec):
// start + i*cntfrq/rate. Pure and deterministic — the schedule depends only on
// (start, i, rate), never on when earlier pushes actually landed; stamping
// this value (not the actual push time) is the coordinated-omission fix.
// PRECONDITION: rate > 0 (integer division) — rate 0 means "free-run, no
// schedule" and is the CALLER's branch (see Engine::set_paced_rate), never a
// value to pass here. Overflow bound: i*cntfrq stays under 2^64 for i up to
// ~7.7e11 at 24 MHz (~1.8e10 at the 1 GHz macOS cntfrq) — far beyond any run
// size here.
inline std::uint64_t intended_send_tick(std::uint64_t start_tick,
                                        std::uint64_t i,
                                        std::uint64_t cntfrq,
                                        std::uint64_t rate) {
    return start_tick + (i * cntfrq) / rate;
}

// --- Resolution floor -------------------------------------------------------
// One tick in ns. The counter cannot resolve anything finer than this.
inline double timer_period_ns(std::uint64_t cntfrq) {
    return ticks_to_ns(1, cntfrq);
}

// The 5x rule of thumb: only trust a per-op number when the op takes >= 5
// ticks, so +/-1-tick quantization error is <= 20%. Below this, per-op timing
// is meaningless and the technique belongs in batch-aggregate mode.
inline double resolution_floor_ns(std::uint64_t cntfrq) {
    return 5.0 * timer_period_ns(cntfrq);
}

// --- PercentileRecorder (per-op mode) ---------------------------------------
// Records RAW TICKS into pre-sized storage via indexed assignment (no
// allocation, no push_back inside the timed loop). After the timed region,
// finalize() sorts, converts to ns, and computes stats by index.
struct PercentileStats {
    double min_ns;
    double median_ns;
    double p99_ns;
    double p999_ns;      // T35: tail beyond p99
    double max_ns;       // T35: the single worst sample
    double stddev_ns;
    bool   below_floor;  // median < resolution_floor_ns(cntfrq): reject per-op
};

class PercentileRecorder {
public:
    explicit PercentileRecorder(std::size_t n) : samples_(n), i_(0) {}

    // Hot: indexed assignment of a raw tick delta. No size check, no growth.
    inline void record(std::uint64_t tick_delta) { samples_[i_++] = tick_delta; }

    // Cold: how many samples were recorded (finalize honors the same count).
    std::size_t count() const { return i_; }

    // Cold: called once after timing. Sorts raw ticks, converts to ns, and
    // computes percentiles by index = floor(p * (n - 1)).
    PercentileStats finalize(std::uint64_t cntfrq) {
        const std::size_t n = i_;  // honor only what was recorded
        std::sort(samples_.begin(), samples_.begin() + static_cast<std::ptrdiff_t>(n));

        auto at = [&](double p) {
            const std::size_t idx =
                static_cast<std::size_t>(p * static_cast<double>(n - 1));
            return ticks_to_ns(samples_[idx], cntfrq);
        };

        double sum = 0.0, sum_sq = 0.0;
        for (std::size_t k = 0; k < n; ++k) {
            const double ns = ticks_to_ns(samples_[k], cntfrq);
            sum += ns;
            sum_sq += ns * ns;
        }
        const double mean   = sum / static_cast<double>(n);
        const double var    = sum_sq / static_cast<double>(n) - mean * mean;
        const double median = at(0.50);

        return PercentileStats{
            /*min_ns=*/ticks_to_ns(samples_[0], cntfrq),
            /*median_ns=*/median,
            /*p99_ns=*/at(0.99),
            /*p999_ns=*/at(0.999),
            /*max_ns=*/ticks_to_ns(samples_[n - 1], cntfrq),
            /*stddev_ns=*/std::sqrt(var < 0.0 ? 0.0 : var),
            /*below_floor=*/median < resolution_floor_ns(cntfrq),
        };
    }

private:
    std::vector<std::uint64_t> samples_;  // raw ticks
    std::size_t                i_;
};

// --- Batch-aggregate mode (per-op latency below the floor) -------------------
// Time a batch of K ops, divide by K for per-op ns, repeat R times. The caller
// supplies the R per-op samples; this reduces them to mean + population
// (run-to-run) stddev.
struct BatchStats {
    double mean_per_op_ns;
    double stddev_ns;
};

inline BatchStats batch_stats(const std::vector<double>& per_op_ns) {
    const std::size_t r = per_op_ns.size();
    double sum = 0.0, sum_sq = 0.0;
    for (double x : per_op_ns) {
        sum += x;
        sum_sq += x * x;
    }
    const double mean = sum / static_cast<double>(r);
    const double var  = sum_sq / static_cast<double>(r) - mean * mean;
    return BatchStats{mean, std::sqrt(var < 0.0 ? 0.0 : var)};
}

// --- Significance gate: bootstrap 95% CI (NOT sigma-multiples) ---------------
// A ratio of two noisy means is not Gaussian, so we resample nonparametrically
// instead of quoting mean +/- k*sigma. A speedup is quotable only if BOTH:
//   (1) baseline per-op is above the resolution floor, AND
//   (2) the bootstrap 95% CI for baseline/optimized excludes 1.0.
// Otherwise the honest result is "no measurable impact in this VM environment".
struct SpeedupResult {
    double median;       // median bootstrap speedup ratio (baseline / optimized)
    double ci_lo;        // 2.5th percentile of the ratio distribution
    double ci_hi;        // 97.5th percentile
    bool   significant;  // baseline > floor AND CI excludes 1.0
};

// Deterministic PRNG for reproducible resampling (same family as OrderIndex).
inline std::uint64_t bench_splitmix64(std::uint64_t& s) {
    std::uint64_t z = (s += 0x9E3779B97F4A7C15ull);
    z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ull;
    z = (z ^ (z >> 27)) * 0x94D049BB133111EBull;
    return z ^ (z >> 31);
}

inline SpeedupResult bootstrap_speedup(const std::vector<double>& baseline_ns,
                                       const std::vector<double>& optimized_ns,
                                       double                     floor_ns,
                                       std::uint64_t  seed      = 0xC0FFEEull,
                                       std::size_t    resamples = 10000) {
    auto mean = [](const std::vector<double>& v) {
        double s = 0.0;
        for (double x : v) s += x;
        return s / static_cast<double>(v.size());
    };

    // Resampled mean: draw v.size() samples with replacement.
    auto resampled_mean = [](const std::vector<double>& v, std::uint64_t& rng) {
        double s = 0.0;
        const std::size_t n = v.size();
        for (std::size_t k = 0; k < n; ++k) {
            s += v[bench_splitmix64(rng) % n];
        }
        return s / static_cast<double>(n);
    };

    std::uint64_t       rng = seed;
    std::vector<double> ratios(resamples);
    for (std::size_t b = 0; b < resamples; ++b) {
        const double bm = resampled_mean(baseline_ns, rng);
        const double om = resampled_mean(optimized_ns, rng);
        ratios[b]       = bm / om;
    }
    std::sort(ratios.begin(), ratios.end());

    auto at = [&](double p) {
        return ratios[static_cast<std::size_t>(p * static_cast<double>(resamples - 1))];
    };
    const double ci_lo  = at(0.025);
    const double ci_hi  = at(0.975);
    const double median = at(0.50);

    const bool above_floor  = mean(baseline_ns) > floor_ns;
    const bool excludes_one = (ci_lo > 1.0) || (ci_hi < 1.0);
    return SpeedupResult{median, ci_lo, ci_hi, above_floor && excludes_one};
}

// --- Timing glue (ARM-only; smoke-tested, not value-tested) ------------------
// Time R batches of K ops via the virtual counter; per-op = batch_ns / K.
// fn is invoked once per batch and must perform exactly K operations.
#if defined(__aarch64__)
template <class Fn>
BatchStats run_batch_aggregate(std::size_t K, std::size_t R, std::uint64_t cntfrq,
                               Fn&& fn) {
    std::vector<double> per_op_ns(R);
    for (std::size_t r = 0; r < R; ++r) {
        const std::uint64_t start = read_virtual_count();
        fn();
        const std::uint64_t end = read_virtual_count();
        per_op_ns[r] = ticks_to_ns(end - start, cntfrq) / static_cast<double>(K);
    }
    return batch_stats(per_op_ns);
}

// Write the `bench_results.md` metadata header from the LIVE counter frequency.
// All numbers are read from hardware, never invented.
inline void emit_timer_metadata(std::ostream& os) {
    const std::uint64_t cntfrq = read_counter_frequency();
    os << "# Benchmark results — hft-engine-mvp\n\n";
    os << "## Measurement environment\n\n";
    os << "- Timer: ARM `cntvct_el0` virtual count register — a virtual *count* "
          "register, **not** a CPU cycle counter. Units are nanoseconds; raw "
          "ticks are converted via `ticks_to_ns`, never reported as cycles.\n";
    os << "- `cntfrq_el0`: " << cntfrq << " Hz\n";
    os << "- Timer period: " << timer_period_ns(cntfrq) << " ns/tick\n";
    os << "- Resolution floor (5× period): " << resolution_floor_ns(cntfrq)
       << " ns — per-op latencies below this cannot be resolved per-op and are "
          "measured in batch-aggregate mode.\n";
    os << "- Environment: UTM Ubuntu 26.04 arm64 VM on Apple M4. Relative "
          "speedups only; no absolute latency claims. The guest may report a "
          "different `cntfrq` than the host.\n";
}
#endif  // __aarch64__
