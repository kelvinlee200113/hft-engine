// hft-engine-mvp — T26 six-technique benchmark driver (virtual-counter harness).
//
// Consumes bench_harness.hpp (T25) and the templated kernels in
// bench_techniques.hpp. Each technique is timed baseline-vs-optimized; the
// bootstrap 95% CI gate decides whether the speedup is quotable or whether the
// honest verdict is "no measurable impact in this VM environment". Prints
// markdown rows to stdout; the real VM output is pasted into bench_results.md.
// NEVER invents numbers (CLAUDE.md). ARM-only: the timer is the virtual count
// register cntvct_el0.
#include "bench_harness.hpp"
#include "bench_techniques.hpp"
#include "spsc_ring.hpp"

#include <cstddef>
#include <cstdint>
#include <iostream>
#include <thread>
#include <utility>
#include <vector>

#if defined(__linux__)
#include <pthread.h>
#include <sched.h>
#endif

#if defined(__aarch64__)

namespace {

// Collect R raw BATCH timings (whole K-op batch, NOT divided by K). Feeding the
// gate the batch ns clears the resolution floor even when per-op is sub-floor;
// the baseline/optimized ratio is identical to the per-op ratio. Per-op for
// display is mean(batch_ns) / K.
template <class Fn>
std::vector<double> batch_ns_samples(std::size_t R, std::uint64_t cntfrq,
                                     Fn&& fn) {
    std::vector<double> v(R);
    for (std::size_t r = 0; r < R; ++r) {
        const std::uint64_t s = read_virtual_count();
        fn();  // must perform exactly K operations
        const std::uint64_t e = read_virtual_count();
        v[r] = ticks_to_ns(e - s, cntfrq);  // whole batch
    }
    return v;
}

// Spawn a thread pinned to a fixed core, so the contention benchmarks (a1, a2,
// f) place producer and consumer on separate physical cores deterministically —
// otherwise the false-sharing / cross-core signal is swamped by scheduler
// placement noise. Pinning happens at thread entry (Linux-only; the VM is
// Linux). The handful of pre-affinity iterations is negligible against K = 2M.
template <class Fn>
std::thread spawn_pinned(int core, Fn fn) {
    return std::thread([core, fn = std::move(fn)]() mutable {
#if defined(__linux__)
        cpu_set_t set;
        CPU_ZERO(&set);
        CPU_SET(static_cast<unsigned>(core), &set);
        pthread_setaffinity_np(pthread_self(), sizeof(set), &set);
#else
        (void)core;
#endif
        fn();
    });
}

// Collect R PER-OP timings: fn performs exactly one operation per call. Used
// for techniques whose single op already clears the resolution floor (per-op
// mode); the bootstrap gate runs directly on these per-op latencies.
template <class Fn>
std::vector<double> per_op_ns_samples(std::size_t R, std::uint64_t cntfrq,
                                      Fn&& fn) {
    std::vector<double> v(R);
    for (std::size_t r = 0; r < R; ++r) {
        const std::uint64_t s = read_virtual_count();
        fn();  // exactly ONE operation
        const std::uint64_t e = read_virtual_count();
        v[r] = ticks_to_ns(e - s, cntfrq);
    }
    return v;
}

double mean(const std::vector<double>& v) {
    double s = 0.0;
    for (double x : v) s += x;
    return s / static_cast<double>(v.size());
}

// Emit one markdown table row. baseline_ns/optimized_ns are per-BATCH vectors;
// per-op display = mean(batch) / K.
void emit_row(std::ostream& os, const char* name, const char* mode,
              std::size_t K, std::uint64_t cntfrq,
              const std::vector<double>& baseline_ns,
              const std::vector<double>& optimized_ns) {
    const double floor   = resolution_floor_ns(cntfrq);
    const SpeedupResult sp =
        bootstrap_speedup(baseline_ns, optimized_ns, floor);
    const double base_op = mean(baseline_ns) / static_cast<double>(K);
    const double opt_op  = mean(optimized_ns) / static_cast<double>(K);

    os << "| " << name << " | " << mode << " | " << base_op << " | " << opt_op
       << " | ";
    if (sp.significant) {
        os << sp.median << "× (95% CI " << sp.ci_lo << "–" << sp.ci_hi << ") |\n";
    } else {
        os << "no measurable impact in this VM environment |\n";
    }
}

// (b) constexpr MASK (seq & (n-1)) vs runtime modulo (seq % n). n is sourced
// through a volatile so the compiler cannot constant-fold `% n` into a mask and
// erase the very difference under test. Batch-aggregate: one wrap is far below
// the resolution floor, so we time K-op batches.
void run_technique_b(std::ostream& os, std::uint64_t cntfrq) {
    constexpr std::size_t K = 100000, R = 50;
    volatile std::size_t  vn = 1024;          // power of two, opaque to optimizer
    const std::size_t     n  = vn;
    volatile std::size_t  sink = 0;

    auto base = batch_ns_samples(R, cntfrq, [&] {
        std::size_t acc = 0;
        for (std::size_t i = 0; i < K; ++i) acc += ring_wrap<WrapMode::Modulo>(i, n);
        sink = acc;
    });
    auto opt = batch_ns_samples(R, cntfrq, [&] {
        std::size_t acc = 0;
        for (std::size_t i = 0; i < K; ++i) acc += ring_wrap<WrapMode::Mask>(i, n);
        sink = acc;
    });
    emit_row(os, "(b) ring wrap: `%N` → `&(N-1)`", "batch-aggregate", K, cntfrq,
             base, opt);
}

// (c) branch hints: [[likely]]/[[unlikely]] on a hot/cold stream vs no hints.
// Batch-aggregate: per-element work is below the floor, so we time K-element
// passes. ~1 in 64 elements take the rare cold path (deterministic).
void run_technique_c(std::ostream& os, std::uint64_t cntfrq) {
    constexpr std::size_t K = 100000, R = 50;
    std::vector<std::int32_t> data(K);
    for (std::size_t i = 0; i < K; ++i) {
        data[i] = (i % 64 == 0) ? -static_cast<std::int32_t>(i)
                                : static_cast<std::int32_t>(i);
    }
    volatile long sink = 0;
    const std::int32_t* p = data.data();

    auto base = batch_ns_samples(R, cntfrq, [&] {
        sink = process_branch_stream<HintMode::None>(p, K);
    });
    auto opt = batch_ns_samples(R, cntfrq, [&] {
        sink = process_branch_stream<HintMode::Hinted>(p, K);
    });
    emit_row(os, "(c) branch hints: none → `[[likely]]/[[unlikely]]`",
             "batch-aggregate", K, cntfrq, base, opt);
}

// (d) software prefetch in the best-bid scan vs none. The spec planned per-op
// mode, but a single full 1024-level scan measures ~160 ns on this VM — BELOW
// the 208 ns floor (the M4 is superscalar enough to retire >1 level/cycle), so
// per-op timing is not resolvable. Measured correction: batch-aggregate over K
// scans/batch (book all-zero → every call is a full worst-case traversal).
void run_technique_d(std::ostream& os, std::uint64_t cntfrq) {
    constexpr int         N = 1024;
    constexpr std::size_t K = 1000, R = 50;
    std::vector<std::int32_t> qty(N, 0);  // all empty → full traversal every call
    volatile int sink = 0;
    const std::int32_t* p = qty.data();

    auto base = batch_ns_samples(R, cntfrq, [&] {
        for (std::size_t i = 0; i < K; ++i) sink = scan_best_bid<PrefetchMode::None>(p, N);
    });
    auto opt = batch_ns_samples(R, cntfrq, [&] {
        for (std::size_t i = 0; i < K; ++i) sink = scan_best_bid<PrefetchMode::Prefetch>(p, N);
    });
    emit_row(os, "(d) prefetch: none → `__builtin_prefetch`", "batch-aggregate",
             K, cntfrq, base, opt);
}

// (e) NEON vcgtq_s32 depth-count vs scalar loop over the 1024-level mirror.
// Like (d), a single 1024-level count is sub-floor, so batch-aggregate over K
// counts/batch. Mixed book (~2/3 of levels non-empty) so the count is non-
// trivial. This is the cut-lever technique; (f) cached-position outranks it.
void run_technique_e(std::ostream& os, std::uint64_t cntfrq) {
    constexpr int         N = 1024;
    constexpr std::size_t K = 1000, R = 50;
    std::vector<std::int32_t> qty(N);
    for (int i = 0; i < N; ++i) qty[i] = (i % 3 == 0) ? 0 : (i + 1);
    volatile int sink = 0;
    const std::int32_t* p = qty.data();

    auto base = batch_ns_samples(R, cntfrq, [&] {
        for (std::size_t i = 0; i < K; ++i) sink = count_nonempty_levels<SimdMode::Scalar>(p, N);
    });
    auto opt = batch_ns_samples(R, cntfrq, [&] {
        for (std::size_t i = 0; i < K; ++i) sink = count_nonempty_levels<SimdMode::Neon>(p, N);
    });
    emit_row(os, "(e) NEON: scalar → `vcgtq_s32`", "batch-aggregate", K, cntfrq,
             base, opt);
}

// (f) cached-position counters under sustained SPSC contention — the signature
// Disruptor number (core, never cut). A producer and consumer thread are BOTH
// busy: each spins on push/pop until it has transferred K items. With the cache
// off, every push/pop pays a cross-core acquire-load of the other side's
// sequence; with it on, that load is paid only on a cache miss. The whole
// K-item transfer is timed on the main thread (spawn→join); per-item =
// total / K. Batch-aggregate over R transfers; bootstrap on the totals.
template <bool UseCache>
double time_spsc_transfer_ns(std::size_t K, std::uint64_t cntfrq) {
    SPSCRingBuffer<std::uint64_t, 1024, UseCache> ring;
    const std::uint64_t s = read_virtual_count();
    std::thread prod = spawn_pinned(0, [&] {
        for (std::size_t i = 0; i < K;) {
            if (ring.push(i)) ++i;  // busy-spin on full
        }
    });
    std::thread cons = spawn_pinned(1, [&] {
        std::uint64_t out = 0;
        for (std::size_t i = 0; i < K;) {
            if (ring.pop(out)) ++i;  // busy-spin on empty
        }
    });
    prod.join();
    cons.join();
    const std::uint64_t e = read_virtual_count();
    return ticks_to_ns(e - s, cntfrq);
}

void run_technique_f(std::ostream& os, std::uint64_t cntfrq) {
    constexpr std::size_t K = 2'000'000, R = 30;
    std::vector<double> base(R), opt(R);
    for (std::size_t r = 0; r < R; ++r) base[r] = time_spsc_transfer_ns<false>(K, cntfrq);
    for (std::size_t r = 0; r < R; ++r) opt[r]  = time_spsc_transfer_ns<true>(K, cntfrq);
    emit_row(os, "(f) cached-position under contention: off → on",
             "batch-aggregate (2-thread)", K, cntfrq, base, opt);
}

// (a1) false sharing on two atomic counters. Packed = same line (cores
// ping-pong ownership on every RMW); Aligned = a line each. Two threads each
// hammer their own counter; the whole run is timed (spawn→join), per-op =
// total / (2K) (both threads do K RMWs). Batch-aggregate over R runs.
template <bool Aligned>
double time_two_counters_ns(std::size_t K, std::uint64_t cntfrq) {
    TwoCounters<Aligned> c;
    const std::uint64_t s = read_virtual_count();
    std::thread t1 = spawn_pinned(0, [&] {
        for (std::size_t i = 0; i < K; ++i) c.a.fetch_add(1, std::memory_order_relaxed);
    });
    std::thread t2 = spawn_pinned(1, [&] {
        for (std::size_t i = 0; i < K; ++i) c.b.fetch_add(1, std::memory_order_relaxed);
    });
    t1.join();
    t2.join();
    const std::uint64_t e = read_virtual_count();
    return ticks_to_ns(e - s, cntfrq);
}

// (a2) false sharing on adjacent array slots. Two threads each write their own
// slot in a tight loop; packed slots share a line, padded slots do not. Stores
// go through a volatile pointer so they actually hit memory each iteration.
template <bool Padded>
double time_slot_writes_ns(std::size_t K, std::uint64_t cntfrq) {
    PaddedSlot<Padded> slots[2];
    auto writer = [&](int idx) {
        volatile std::uint64_t* vp = &slots[idx].p.x;
        for (std::size_t i = 0; i < K; ++i) *vp = i;
    };
    const std::uint64_t s = read_virtual_count();
    std::thread t1 = spawn_pinned(0, [&] { writer(0); });
    std::thread t2 = spawn_pinned(1, [&] { writer(1); });
    t1.join();
    t2.join();
    const std::uint64_t e = read_virtual_count();
    return ticks_to_ns(e - s, cntfrq);
}

void run_technique_a(std::ostream& os, std::uint64_t cntfrq) {
    constexpr std::size_t K = 2'000'000, R = 30;
    std::vector<double> a1_base(R), a1_opt(R), a2_base(R), a2_opt(R);
    for (std::size_t r = 0; r < R; ++r) {
        a1_base[r] = time_two_counters_ns<false>(K, cntfrq);  // packed
        a1_opt[r]  = time_two_counters_ns<true>(K, cntfrq);   // aligned
        a2_base[r] = time_slot_writes_ns<false>(K, cntfrq);   // packed
        a2_opt[r]  = time_slot_writes_ns<true>(K, cntfrq);    // padded
    }
    // 2K RMWs per a1 run, 2K stores per a2 run → per-op divisor 2*K.
    emit_row(os, "(a1) false sharing: packed → `alignas(128)` counters",
             "batch-aggregate (2-thread)", 2 * K, cntfrq, a1_base, a1_opt);
    emit_row(os, "(a2) false sharing: packed 24 B → 128 B padded slots",
             "batch-aggregate (2-thread)", 2 * K, cntfrq, a2_base, a2_opt);
}

}  // namespace

int main() {
    const std::uint64_t cntfrq = read_counter_frequency();
    std::cout << "| Technique | Mode | Baseline (ns/op) | Optimized (ns/op) | "
                 "Speedup (bootstrap 95% CI) |\n";
    std::cout << "|---|---|---|---|---|\n";
    run_technique_a(std::cout, cntfrq);
    run_technique_b(std::cout, cntfrq);
    run_technique_c(std::cout, cntfrq);
    run_technique_d(std::cout, cntfrq);
    run_technique_e(std::cout, cntfrq);
    run_technique_f(std::cout, cntfrq);
    return 0;
}

#else   // !__aarch64__
int main() {
    std::cerr << "hft_bench_tech: ARM-only (needs cntvct_el0)\n";
    return 1;
}
#endif  // __aarch64__
