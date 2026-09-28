#!/usr/bin/env bash
# One-command build and verification.
# Usage:
#   ./build.sh         # Release build, tests, smoke test, and short fuzz run
#   ./build.sh latency # Also run the canonical latency benchmark on Linux
#   ./build.sh tsan    # Also run the slower ThreadSanitizer checks
set -euo pipefail

if (( $# > 1 )); then
    echo "Usage: ./build.sh [latency|tsan]" >&2
    exit 2
fi

mode="${1:-}"
case "$mode" in
    ""|latency|tsan) ;;
    *)
        echo "Usage: ./build.sh [latency|tsan]" >&2
        exit 2
        ;;
esac

if [[ "$mode" == "latency" && "$(uname -s)" != "Linux" ]]; then
    echo "Latency benchmark mode requires the Linux benchmark environment." >&2
    exit 2
fi

if command -v g++-15 >/dev/null 2>&1; then
    compiler="g++-15"
    build_dir="build-gcc"
elif [[ "$(uname -s)" == "Darwin" ]]; then
    echo "GCC 15 is required on macOS. Install it with: brew install gcc" >&2
    exit 2
else
    compiler="g++"
    build_dir="build"
fi

echo "== claim check =="
bash scripts/check-banned-phrases.sh

echo "== release build ($compiler) =="
cmake -S . -B "$build_dir" -DCMAKE_BUILD_TYPE=Release -DCMAKE_CXX_COMPILER="$compiler" >/dev/null
cmake --build "$build_dir" -j

echo "== tests =="
if test_output=$("./$build_dir/hft_test" --gtest_brief=1 2>&1); then
    printf '%s\n' "$test_output" | tail -n 2
else
    printf '%s\n' "$test_output"
    exit 1
fi

echo "== smoke test =="
"./$build_dir/hft_main"

echo "== deterministic fuzz: 100,000 operations =="
"./$build_dir/hft_fuzz" --iters=100000

if [[ "$mode" == "latency" ]]; then
    echo "== latency benchmark =="
    "./$build_dir/hft_bench_latency"
fi

if [[ "$mode" == "tsan" ]]; then
    if [[ "$(uname -s)" != "Linux" ]]; then
        echo "ThreadSanitizer mode requires the Linux build environment." >&2
        exit 2
    fi

    echo "== ThreadSanitizer build =="
    cmake -S . -B build-tsan -DENABLE_TSAN=ON -DCMAKE_CXX_COMPILER=g++ >/dev/null
    cmake --build build-tsan -j

    echo "== tests under ThreadSanitizer =="
    SPSC_MT_ITERS=10000000 ./build-tsan/hft_test --gtest_brief=1

    echo "== fuzz under ThreadSanitizer: 10,000,000 operations =="
    ./build-tsan/hft_fuzz --iters=10000000
fi

echo "ALL GREEN"
