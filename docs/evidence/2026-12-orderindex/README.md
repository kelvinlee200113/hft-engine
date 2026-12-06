# OrderIndex measurements, December 2026

Raw results and experiment code behind the `OrderIndex` section of
[bench_results.md](../../../bench_results.md). Files are kept as produced.

Machines:

- **ARM VM**: UTM Ubuntu arm64 VM on an Apple M4 Pro host (`host_name: hft-engine`).
- **macOS**: the same M4 Pro host, native (`host_name: Mac`).
- **x86**: AWS `c7i-flex.large` (Intel Xeon 8488C), a shared machine, pinned to
  one CPU. Hardware counters were not available.

| File | Machine | What it is |
|---|---|---|
| `first-run/` | macOS | First comparison: 1,024 live IDs in 131,072 slots (0.8% load). |
| `vm.json`, `mac.json` | ARM VM, macOS | `hft_bench_index`: hash table only; size × load × cancel order, find hit/miss, consecutive-homes worst case. |
| `book-vm.json`, `book-vm-repeat.json`, `book-mac.json` | ARM VM, macOS | `hft_bench_book`: full book, three ID lookups. |
| `variants-vm.json`, `variants-vm-repeat.json` | ARM VM | Full book with the experimental variants (`bench_variants.cpp`). |
| `oldest-first-vm.json` | ARM VM | Full book, oldest-first cancels, all variants. |
| `x86/book-{1,2}.json` | x86 | `hft_bench_book`, two runs. |
| `x86/variants-{1,2}.json` | x86 | Experimental variants, two runs. |
| `x86/p99.txt` | x86 | Per-event percentiles, 7 interleaved rounds (`x86/p99.cpp`). |
| `x86/predict.txt` | x86 | Random vs. repeated cancel order at equal slot checks (`predict.cpp`). |
| `x86/sweep-partial.log` | x86 | `hft_bench_index`, all sizes and loads. Missing: the 48 MB runs at 95% for oldest-first and find, and the consecutive-homes worst case. |
| `x86/check.txt` | x86 | Variant correctness check (`variants/check.cpp`). |

Variant code: `bench_variants.cpp` is an extended copy of `src/bench_book.cpp`
with the same traces. It selects a book with `BOOK_VARIANT` (1 `unordered_map`, 2 `OrderIndex`,
3 direct array, 4 bigger table, 5 search once, 6 SIMD, 7–8 combinations,
9 Robin Hood, 10 Robin Hood + search once). `variants/build.sh` builds all ten
from a directory that holds `include/`, `variants/` and `bench_variants.cpp`.
