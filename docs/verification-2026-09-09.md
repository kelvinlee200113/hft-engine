# Verification — 2026-09-09

This verifies the repaired working tree based on `e6a5d55`, including existing
uncommitted changes. It is not a claim that the remote branch contains these
files. [Source SHA-256 manifest](evidence/2026-09-09/source.sha256) identifies the
CMake configuration, build script, headers, and translation units used.

## Correctness results

| Environment | Check | Result |
|---|---|---|
| macOS ARM64, GCC 15.2 | Release build, unit/regression suite, smoke | 101 tests passed; smoke passed |
| macOS ARM64, GCC 15.2 | Seed-42 non-TSAN fuzz | 100,000,000 operations clean |
| Docker Linux ARM64, GCC 11.4 | Release build, suite, seed-42 fuzz | 101 tests passed; 10,000,000 operations clean |
| Docker Linux ARM64, GCC 11.4 | TSAN suite with `SPSC_MT_ITERS=10000000` | 101 tests passed; no TSAN warnings |
| Docker Linux ARM64, GCC 11.4 | TSAN seed-42 fuzz | 10,000,000 operations clean; no TSAN warnings |

Outputs: [macOS](evidence/2026-09-09/macos-release.txt),
[Linux Release](evidence/2026-09-09/linux-release.txt),
[Linux TSAN](evidence/2026-09-09/linux-tsan.txt).

The four initial regression tests failed before the fixes: full-capacity
duplicate attribution, replay invariant failure, rejected-update shutdown,
and simulator seed 80. The final suite also covers typed invalid-input rejection,
failed-final-event latency rejection, and successful-update benchmark accounting.
A one-CPU Docker run made the latency driver exit 1 with
`FAIL: required CPU affinity was not established.`

The native Linux image uses kernel `6.12.68-linuxkit`, aarch64, GCC 11.4.0.
The configured UTM VM was unreachable. Docker's default seccomp policy blocked
TSAN's startup `personality(ADDR_NO_RANDOMIZE)` call, reproduced with a minimal
thread program. TSAN ran successfully in a disposable container with
`--network none --read-only --tmpfs /tmp --security-opt seccomp=unconfined`,
read-only source and temporary writable build output. No host settings changed.
This container setup is part of the evidence's environment, not a project runtime
requirement. The order-book fuzzer is single-threaded; concurrency coverage
comes from the threaded queue and engine tests.

## Reproducing the gates

On a supported Linux host with a functioning TSAN runtime:

```sh
./build.sh
./build.sh tsan
./build/hft_fuzz --seed=42 --iters=100000000
```

When `build.sh` selects `g++-15`, its Release directory is `build-gcc` instead.
For these container runs, CMake used existing pinned dependency source trees
through `FETCHCONTENT_SOURCE_DIR_GOOGLETEST` and
`FETCHCONTENT_SOURCE_DIR_BENCHMARK`; first-time network fetching was not tested.
The GCC 11 build kept the project's warning-as-error settings enabled.

## New benchmark evidence

These results use Docker Linux ARM64 and GCC 11.4, distinct from the historical
UTM/GCC-15 tables. The drivers report platform/compiler and require successful
thread pinning. CPU affinity pins guest CPUs; host scheduling remains variable.

- [Technique output](evidence/2026-09-09/docker-techniques.md): one driver invocation,
  30 batches per variant for the threaded comparisons. Cached queue transfer:
  **15.34x** (bootstrap 95% CI 15.13–15.57); isolated padded atomic counters:
  **5.08x** (4.68–5.50). These are isolated relative comparisons, not engine speedups.
  The guarded prefetch variant was slower in this run (baseline/variant ratio 0.35).
- [Latency output](evidence/2026-09-09/docker-latency.md): seed 42, five free-run
  and five instrumented calibration passes, then three 4M-event runs at each
  of 25/50/80% instrumented capacity. Median free-run capacity was **30.55M**
  successfully applied events/s; instrumented capacity **18.32M**.
  All accepted runs satisfied `emitted == received == applied == N`, no book
  rejection, no sequence gap or duplicate, and complete latency sampling.
- This run does **not** establish a stable latency knee: p99 was approximately
  816.5 / 3.8 / 8.7 microseconds at 25/50/80% load. Scheduling noise dominated
  the lowest rung. All 125ns medians were below the 208ns resolution floor;
  the raw driver's tail/median ratios should not be used as quantitative claims.

These checks provide evidence for this source snapshot. They do not establish
bug-free behavior across all inputs or thread schedules.
Publication still requires including all intended new files in a reviewed commit.
