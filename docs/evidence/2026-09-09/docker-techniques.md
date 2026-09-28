- Platform: Linux 6.12.68-linuxkit aarch64
- Compiler: 11.4.0
- Record VM/host details separately; no absolute HFT latency claims.
- Required thread affinity: CPUs 0/1; failure aborts the driver.

| Technique | Mode | Baseline (ns/op) | Optimized (ns/op) | Speedup (bootstrap 95% CI) |
|---|---|---|---|---|
| (a1) false sharing: packed → `alignas(128)` counters | batch-aggregate (2-thread) | 4.33035 | 0.851844 | 5.08338× (95% CI 4.67727–5.49705) |
| (a2) false sharing: packed 24 B → 128 B padded slots | batch-aggregate (2-thread) | 0.252392 | 0.140566 | 1.79512× (95% CI 1.76726–1.82549) |
| (b) ring wrap: `%N` → `&(N-1)` | batch-aggregate | 0.471383 | 0.227542 | 2.07173× (95% CI 2.01422–2.12559) |
| (c) branch hints: none → `[[likely]]/[[unlikely]]` | batch-aggregate | 0.2468 | 0.251183 | no measurable impact in this VM environment |
| (d) prefetch: none → `__builtin_prefetch` | batch-aggregate | 238.822 | 687.842 | 0.347086× (95% CI 0.343364–0.351589) |
| (e) NEON: scalar → `vcgtq_s32` | batch-aggregate | 82.0233 | 81.6308 | no measurable impact in this VM environment |
| (f) cached-position under contention: off → on | batch-aggregate (2-thread) | 43.4011 | 2.8294 | 15.3357× (95% CI 15.1267–15.5713) |
