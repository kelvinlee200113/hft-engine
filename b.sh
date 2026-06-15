#!/usr/bin/env bash
# Build+run helper (CMake-backed; supersedes the Day-1 hand-rolled g++ version).
# The `hftbuild` alias still calls this, so the one-word edit->test loop is unchanged.
#
# Usage (on the VM):
#   bash b.sh         # fast loop: configure + build + run functional targets
#   bash b.sh tsan    # also run the TSAN ordering gate (hft_test, 10M MT stress)
set -euo pipefail

echo "== honesty gate (T29b banned-phrase guard) =="
bash scripts/check-banned-phrases.sh

echo "== configure + build (Release) =="
cmake -B build -DCMAKE_CXX_COMPILER=g++ >/dev/null
cmake --build build -j

echo "== hft_test (GoogleTest suite) =="
./build/hft_test

echo "== hft_main (single-thread self-test) =="
./build/hft_main

echo "== hft_fuzz =="
./build/hft_fuzz

if [[ "${1:-}" == "tsan" ]]; then
    echo "== TSAN gate: configure + build =="
    cmake -B build-tsan -DENABLE_TSAN=ON -DCMAKE_CXX_COMPILER=g++ >/dev/null
    cmake --build build-tsan -j
    echo "== hft_test under TSAN (10M MT stress) =="
    SPSC_MT_ITERS=10000000 ./build-tsan/hft_test
    echo "== hft_fuzz under TSAN (10M-op gate) =="
    ./build-tsan/hft_fuzz --iters=10000000
fi

echo "ALL GREEN"
