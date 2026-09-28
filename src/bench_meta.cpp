// Emits benchmark metadata from the ARM virtual counter.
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
