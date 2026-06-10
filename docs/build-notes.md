# Build Environment Notes

Reproducible build/measurement environment for `hft-engine-mvp`.

## Host

- Machine: Apple M4 Pro (macOS)
- Host L1 data cache line: **128 bytes** (`sysctl hw.cachelinesize` → `128`)

## Guest (build/test VM)

- UTM QEMU ARM64 VM (QEMU 10.0 `virt`), 4 vCPU, 8 GB RAM, 64 GB disk
- OS: **Ubuntu 26.04 LTS arm64** (server). NOTE: PRD pins 24.04; this is an accepted
  deviation — see `.scratch/hft-engine-mvp/01-provision-utm-vm.md` deviation log.
- Kernel: 7.0.0-22-generic aarch64
- Compiler: g++ 15.2.0
- Guest L1 data cache line: **64 bytes** (`getconf LEVEL1_DCACHE_LINESIZE` → `64`)

## Cache-line decision (T00)

The project pads to the **host** line (`CACHELINE = 128`), not the guest's reported 64
and not `std::hardware_destructive_interference_size`. Padding to 64 would leave
half-line false sharing, turning "eliminated" into an overclaim. The guest under-reports
because the virtualized CPU does not expose Apple's true line size. Host = source of truth.

(This guest-vs-host disclosure must also be carried into `README.md` and
`MEMORY_ORDERING.md` when those are written — tracked in T27 / T28.)

## Verified toolchain (T01)

- `g++ --version` → 15.2.0
- `int main(){}` compiles + runs with `g++ -O3 -march=native -std=c++20`. PASS.
- Installed: cmake, build-essential, libgtest-dev, libbenchmark-dev, g++, linux-tools-generic.
- Remote access: OpenSSH server enabled; dev via `ssh kelvin@<vm-ip>` from host.
