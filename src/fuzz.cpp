// hft-engine-mvp — deterministic fuzz harness entry point (T18).
//
// Drives FuzzerHarness with a seed and iteration count from the command line.
// Exit 0 = clean run; exit 1 = invariant violation (details on stderr);
// exit 2 = bad usage. The TSAN gate runs `hft_fuzz --iters=10000000`.
#include <cinttypes>
#include <cstdio>

#include "fuzzer_harness.hpp"

int main(int argc, char** argv) {
    std::uint64_t seed  = 42;
    std::uint64_t iters = 1'000'000;
    for (int i = 1; i < argc; ++i) {
        if (std::sscanf(argv[i], "--seed=%" SCNu64, &seed) == 1) continue;
        if (std::sscanf(argv[i], "--iters=%" SCNu64, &iters) == 1) continue;
        std::fprintf(stderr, "usage: %s [--seed=N] [--iters=N]\n", argv[0]);
        return 2;
    }
    FuzzerHarness  fuzz(seed);
    const FuzzResult r = fuzz.run(iters);
    std::printf("hft_fuzz seed=%" PRIu64 " iters=%" PRIu64 " %s | adds=%" PRIu64
                " cancels=%" PRIu64 " dup_rejects=%" PRIu64
                " unknown_rejects=%" PRIu64 " crossing_rejects=%" PRIu64 "\n",
                r.seed, r.iterations, r.clean ? "CLEAN" : "FAILED", r.adds_ok,
                r.cancels_ok, r.dup_rejects, r.unknown_rejects,
                r.crossing_rejects);
    return r.clean ? 0 : 1;
}
