# ADR-0001: Dense per-side total_qty mirror

Date: 2026-06-12 (decided during T10)
Status: accepted

## Context

`scan_best(Side)` — the fuzz-time truth oracle and the T26e benchmark rival —
needs to scan one side's per-level quantities. The quantities already exist
inside `PriceLevel`, but each level is `alignas(128)`, so the embedded
counters sit at stride 128: a scan touches 128 KB/side (1024 lines), and NEON
cannot consume them at all (16-byte vector loads get 1 useful lane out of 4,
and ARM NEON has no gather instruction for strided lanes).

The PRD's T26e SIMD scan therefore needs a dense `int32_t[1024]` layout.
The open question (logged at T08): build that dense mirror now, or defer to
T26e?

## Decision

Each book side keeps a dense mirror `int32_t bid_qty_/ask_qty_[MAX_LEVELS]`
(4 KB/side, 32 cache lines), updated by exactly two stores: `add_order` does
`+= qty`, `cancel_order` does `-= qty` (before `pool_.release`, while the
node is still readable). `scan_best` and the future NEON scan read the
mirror; the `PriceLevel`'s own counter still serves `empty()` and per-level
invariants. Decided in T10 — **before** the fuzz gate freezes the hot path.

## Tradeoffs

Accepted costs:

- The same fact lives in two places; a future mutation path that updates one
  and forgets the other is a new silent-corruption bug class. Mitigation: the
  `best_*_cached() == scan_best()` oracle runs after every fuzz op, and the
  cache is maintained from *level* state while the scan reads the *mirror* —
  the two representations cross-check constantly, so drift cannot hide.
- One extra store per add/cancel, touching one extra cache line. Hot prices
  cluster near the best, so the mirror's hot lines stay L1-resident.
- 8 KB of state that exists for the scan/oracle path only.

Rejected alternative (defer to T26e): keeps T10 one store leaner, but the
oracle would scan stride-128 embedded counters (slow fuzz iterations exactly
when T18 needs throughput), and T26e would retrofit stores into add/cancel
*after* they passed the 100M-op fuzz and TSAN gates — re-opening certified
hot-path code is the worst time to touch it. Deferral bought no information:
"SIMD needs dense data" was already known.

## Consequences

- `scan_best` is a cheap dense scalar scan; T26e can add the NEON variant
  without touching `add_order`/`cancel_order`.
- Any future mutation entry point MUST update level, mirror, and cache
  together (today there are exactly two: add and cancel; the book is
  single-thread-owned by design).
- If T26e is ever cut, the mirror stays justified as the oracle's fast path.
