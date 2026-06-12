#!/usr/bin/env bash
# Inner TDD loop: sync Mac -> VM, build, run a gtest filter in one shot.
#   ./loop.sh 'OrderIndex.*'      filtered run
#   ./loop.sh                     full hft_test
# macOS rsync 2.6.9 exits 23 on .DS_Store quirks after a successful transfer,
# so its exit code is deliberately ignored; the ssh build/test result is truth.
set -u
FILTER="${1:-*}"
rsync -aq --exclude .git --exclude "build*" \
    /Users/kelvinlee/Desktop/hft-engine-mvp/ kelvin@192.168.64.4:~/hft-engine-mvp/ || true
# Build must SUCCEED before tests run -- otherwise a broken build silently
# re-runs the previous (stale) binary and the result lies about the new code.
ssh hft "cd ~/hft-engine-mvp \
         && { { cmake --build build -j 2>&1 | grep -E 'error|warning:' ; \
                test \${PIPESTATUS[0]} -eq 0 ; } \
              || { echo 'BUILD FAILED -- tests not run'; exit 1; } ; } \
         && ./build/hft_test --gtest_filter='${FILTER}'"
