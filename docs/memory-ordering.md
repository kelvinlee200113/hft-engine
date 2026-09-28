# SPSC memory ordering

This describes the current [ring implementation](../include/spsc_ring.hpp).
Exactly one producer calls `push` and one consumer calls `pop`. The order book
has one owner and uses no atomics for its own state.

## Publication and reuse

The producer writes a slot, then release-stores the new `producer_seq_`.
The consumer acquire-loads that sequence before reading the published slot.
When the acquire observes the publication (or a later publication from the
same producer), the slot write happens before the consumer's read.

The reverse edge is equally necessary. The consumer finishes reading the slot,
then release-stores the new `consumer_seq_`. The producer acquire-loads that
sequence before reusing the slot. This orders the previous read before the next
write and prevents reuse while the consumer is still reading.

| Operation | Ordering | Reason |
|---|---|---|
| Read own sequence | relaxed | One writer; no peer payload is published by this load |
| Read peer sequence | acquire | Observe completed peer writes or reads |
| Publish producer sequence | release | Make the slot contents visible |
| Publish consumer sequence | release | Announce that the slot can be reused |

Weakening either publication/reuse pair to relaxed removes the corresponding
happens-before edge, even if a functional test still passes on one machine.

## Cached peer positions

Each thread owns its own plain cached peer sequence. A stale value is
conservative: the producer can underestimate free space, and the consumer can
underestimate available items. The producer refreshes on apparent full; the
consumer refreshes on apparent empty. This is a software queue-state check,
not detection of a hardware cache miss.

A cached acquire can authorize several slots: the observed producer sequence
covers earlier writes by that producer, and the observed consumer sequence
covers earlier reads by that consumer. A later operation does not need another
acquire until it exhausts that observed progress. Unsigned sequence differences
and power-of-two masking handle ring wraparound; there is no multi-producer or
multi-consumer reservation protocol.

## Completion and failure

The [engine](../include/engine.hpp) publishes completion flags with release stores.
After observing completion with acquire, the consumer rechecks its ring: the
producer's final push may have raced with an earlier empty observation. The log
consumer follows the same rule. Terminal diagnostics are written before the
consumer completion flag and read after its acquire.

A sequence gap or rejected book update requests cooperative producer stop.
The engine reports a failed result, leaves later market events unapplied, and
drains its diagnostic log. Result fields have one writer each and are read by
the caller only after all threads join.

## Evidence and limits

Run `./build.sh` for Release tests and `./build.sh tsan` on Linux for the
ThreadSanitizer gate. The multithreaded SPSC tests exercise publication and slot
reuse; the order-book fuzzer is single-threaded and adds no race coverage.
The fuzzer checks invariants, while replay separately reports operation equality,
state equality, and invariant failures. Identical executions can both be wrong.

This is a reasoning argument supported by tests, not a machine-checked proof.
A clean TSAN run covers executed schedules only. Historical results and their
measurement environments are recorded in [benchmark notes](../bench_results.md);
rerun the gates for the exact revision being presented.
