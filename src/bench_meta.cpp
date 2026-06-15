// hft-engine-mvp — T25 benchmark metadata emitter.
//
// Prints the `bench_results.md` measurement-environment header from the LIVE
// ARM virtual counter (cntfrq_el0). Reproducible artifact generator:
//   ./build/hft_bench_meta > bench_results.md
// All numbers are read from hardware here; the six T26 results are appended.
#include <iostream>

#include "bench_harness.hpp"

int main() {
#if defined(__aarch64__)
    emit_timer_metadata(std::cout);
#else
    std::cerr << "hft_bench_meta requires an aarch64 host (cntvct_el0).\n";
    return 1;
#endif
    return 0;
}
