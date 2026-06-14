// hft-engine-mvp — FuzzerHarness (T18)
//
// Seeded, deterministic, single-threaded property fuzzer for LimitOrderBook.
// Uniform-random add/cancel mix that never crosses by construction (prices are
// drawn inside the spread via best_*_cached()). Checks cheap invariants every
// op and full-sweep invariants every INVARIANT_FULL_SWEEP_INTERVAL ops.
// NOT hot-path code: the book it hammers is hot; the driver is not.
//
// Determinism contract (T20 replay depends on it): every random decision is a
// raw rng_() draw reduced by modulo -- std::uniform_int_distribution is NOT
// used because the standard pins the mt19937_64 stream but leaves the
// distribution's mapping implementation-defined. Modulo bias is irrelevant
// for fuzzing. Same seed => bit-identical run, any stdlib.
//
#pragma once

#include <algorithm>
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <memory>
#include <random>
#include <tuple>
#include <vector>

#include "limit_order_book.hpp"

// Everything a caller (gtest, hft_fuzz main, T20 replay) needs to judge a run.
// failed_invariant is a string literal -- no allocation on the failure path.
struct FuzzResult {
    bool          clean;             // true iff every invariant held
    std::uint64_t seed;              // echo: reproduce with this
    std::uint64_t iterations;        // ops actually executed
    std::uint64_t fail_iteration;    // valid only when !clean
    const char*   failed_invariant;  // nullptr when clean
    // Op-mix accounting: proves the run exercised every path it claims to.
    std::uint64_t adds_ok;           // successful adds
    std::uint64_t cancels_ok;        // successful cancels
    std::uint64_t dup_rejects;       // deliberate duplicate-id adds, rejected
    std::uint64_t unknown_rejects;   // deliberate unknown-id cancels, rejected
    std::uint64_t crossing_rejects;  // book's counter -- must stay 0 (never-cross)
};

// T19: adversarial 4-phase schedule. Percentages, must sum to 100; defaults
// are the spec mix. The scheduler is BLOCK-based: an independent per-op draw
// cannot express stateful programs like "drain the pool, THEN alternate" --
// a phase needs uninterrupted ownership of consecutive ops so other phases
// don't undo its progress.
struct PhaseWeights {
    int boundary = 20;  // cancel just-added orders (young state)
    int exhaust  = 15;  // park near POOL_CAPACITY (crowded state)
    int churn    = 15;  // add/cancel at the best (cache scan-down)
    int random   = 50;  // T18 uniform mix (carries the bad-input injection)
};

// T20: the spec's "final LOB state", capturable from a harness and
// bit-comparable against another. Live orders are sorted by id so equality
// does not depend on index walk order (debug_for_each_live walks in hash
// order). File scope so ReplayReport can hold one.
struct Fingerprint {
    int         best_bid;
    int         best_ask;
    std::size_t index_size;     // live (id -> handle) entries
    std::size_t pool_acquired;  // pool occupancy
    // (id, side, price_idx, qty) for every live order, sorted by id.
    std::vector<std::tuple<OrderId, Side, int, std::int32_t>> live;
    bool operator==(const Fingerprint&) const = default;
};

// T20: outcome of a lockstep replay comparison (FuzzerHarness::replay).
struct ReplayReport {
    bool          ops_matched;         // ops equal at every compared index
    std::uint64_t first_divergence;    // valid only when !ops_matched
    bool          fingerprints_equal;  // final book state bit-identical
    std::uint64_t iterations;          // indices actually compared
    Fingerprint   final_state;         // replay's resulting book (for cross-checks)
};

// T22: the harness is templated on the book type so the meta-test (T23) can
// run generation against a deliberately-broken book WITHOUT a vtable in the
// hot path -- add_order/cancel_order are non-virtual, so a base pointer would
// statically dispatch to the correct LimitOrderBook version; a template binds
// the broken type at compile time instead. The alias below keeps every
// existing caller (`FuzzerHarness`) unchanged.
template <class Book = LimitOrderBook>
class FuzzerHarnessT {
public:
    // Full-sweep FLOOR cadence. A sweep costs O(live orders) -- it re-walks
    // every node ((i), (vi)) -- so a fixed interval drowns the fuzzer once the
    // book is crowded (62k live made each sweep ~2M node visits; the isolated
    // exhaustion run took 107s). T19: sweep every max(FLOOR, live_count_) ops
    // instead -- audit period tracks audit cost, so audit overhead is a
    // constant fraction of total work (amortized O(1) per op) in every
    // regime. Small books keep the T18 cadence. Deterministic: the interval
    // is a function of book state only, no extra rng draws.
    static constexpr std::uint64_t INVARIANT_FULL_SWEEP_FLOOR = 1024;

    // Probe-length tripwire (invariant vii). Calibrated against the MAX, not
    // the mean: the mean probe at load 0.5 is ~1.5, but (vii) samples chains
    // millions of times over a ~60k-entry table, so it observes the longest
    // chain -- which grows ~log n while the mean stays put. Measured healthy
    // max at 95% pool occupancy (T19 exhaustion regime): 37. The original 32
    // sat BELOW that and false-alarmed on a healthy book. 64 ~= 1.7x healthy
    // max; a real pathology (identity hash, cluster runaway) probes in the
    // hundreds, so the alarm still has an order of magnitude of signal.
    static constexpr std::size_t PROBE_LIMIT = 64;

    // Deliberate-bad-input rate: 1-in-20 (~5%) of adds re-use a live id and
    // 1-in-20 of cancels use a never-issued id. Bad input is fed DELIBERATELY
    // so the expected outcome (reject, book untouched) is known in advance.
    static constexpr std::uint64_t BAD_INPUT_ONE_IN = 20;

    // One weighted die roll owns this many consecutive ops (T19 block draw).
    static constexpr std::uint64_t PHASE_BLOCK_LEN = 1024;

    // Boundary phase: standing population target AND the "recent" horizon --
    // cancels victim only the last BOUNDARY_WINDOW slots of the ledger.
    static constexpr std::size_t BOUNDARY_WINDOW = 64;

    // Exhaustion phase parks the pool here: within 5% of POOL_CAPACITY (spec),
    // deliberately UNDER the forced-cancel ceiling so the phase's own else-
    // branch does the cancelling, not the global guard.
    static constexpr std::size_t EXHAUST_TARGET = POOL_CAPACITY * 95 / 100;

    // Churn phase: standing book built before pairing starts, so cancelling
    // the freshly-installed best has a real previous best to scan down to.
    static constexpr std::size_t CHURN_BASE = 64;

    // One op's description: enough for the failure report, for the
    // touched-state invariants (i', ii') to know where to look, and (T20)
    // for the lockstep replay comparator. Public since T20.
    struct Op {
        const char*  kind;            // "add" | "dup-add" | "cancel" | "cancel-unknown"
        Side         side;
        int          price_idx;       // -1 when no level was touched
        std::int32_t qty;
        OrderId      id;
        bool         touched_level;   // (i') applies at side/price_idx
        bool         check_id;        // (ii') applies to id
        bool         expect_present;  // (ii') direction: id should resolve?
        bool         verify_fields;   // fresh add: node fields must match op
    };

    // T20 deterministic replay. Two harnesses from the same seed + weights are
    // stepped in LOCKSTEP -- one op each per index, interleaved in this single
    // thread (threads would inject the nondeterminism we're trying to prove
    // absent). At each index the OP (the input) is compared field-by-field;
    // the first mismatch stops the run and is reported. Only after the op
    // sequences agree do we compare the final FINGERPRINT (the LOB state)
    // once: op-equality proves the inputs are deterministic, the fingerprint
    // proves the book is a pure function of them (catches a non-input
    // dependence -- uninitialized read, address-dependent logic, clock leak --
    // that op-equality is blind to). Lockstep keeps memory at O(1): we hold
    // the two current ops, never a 320 MB trace of all 10M.
    static ReplayReport replay(std::uint64_t seed, std::uint64_t iters,
                               PhaseWeights weights = {}) {
        return lockstep(seed, seed, iters, weights);
    }

    // The lockstep comparator, generalized to two seeds. replay() is the
    // same-seed case (must match); a different-seed call is how we prove the
    // detector can actually FIRE -- a comparator that can only ever return
    // "match" is untested. Two distinct seeds diverge almost immediately
    // (the iter-0 phase roll already draws differently), but coincidence at
    // index 0 is possible, so callers assert "diverged somewhere", not "at 0".
    static ReplayReport lockstep(std::uint64_t seed_a, std::uint64_t seed_b,
                                 std::uint64_t iters, PhaseWeights weights = {}) {
        FuzzerHarnessT a(seed_a, weights);
        FuzzerHarnessT b(seed_b, weights);
        FuzzResult ra{};
        FuzzResult rb{};
        ReplayReport rep{};
        rep.ops_matched = true;
        std::uint64_t i = 0;
        for (; i < iters; ++i) {
            Op op_a{};
            Op op_b{};
            a.step_iter(i, ra, op_a);
            b.step_iter(i, rb, op_b);
            if (!ops_equal(op_a, op_b)) {
                rep.ops_matched      = false;
                rep.first_divergence = i;
                std::fprintf(stderr,
                             "REPLAY DIVERGENCE seed_a=%llu seed_b=%llu "
                             "first_differing_iter=%llu\n",
                             static_cast<unsigned long long>(seed_a),
                             static_cast<unsigned long long>(seed_b),
                             static_cast<unsigned long long>(i));
                break;
            }
        }
        rep.iterations         = i;
        Fingerprint fa         = a.fingerprint();
        rep.fingerprints_equal = fa == b.fingerprint();
        rep.final_state        = std::move(fa);  // replay's book, for cross-checks
        return rep;
    }

    explicit FuzzerHarnessT(std::uint64_t seed, PhaseWeights weights = {})
        : seed_(seed),
          rng_(seed),
          book_(std::make_unique<Book>()),
          live_(POOL_CAPACITY),  // pre-sized ONCE; the fuzz loop never allocates
          weights_(weights) {
        assert(weights.boundary + weights.exhaust + weights.churn +
                   weights.random == 100);
    }

    FuzzResult run(std::uint64_t iters) {
        FuzzResult r{};
        r.clean = true;
        r.seed  = seed_;
        for (std::uint64_t iter = 0; iter < iters; ++iter) {
            Op op{};
            if (!step_iter(iter, r, op)) return r;
        }
        r.crossing_rejects = book_->rejected_crossings();
        return r;
    }

    // One fuzz iteration (T20 extraction): exactly run()'s old loop body, so
    // a lockstep replay can interleave two harnesses op-by-op. `iter` is the
    // global index (it drives the block phase rolls). Returns false once a
    // failure is recorded in r; op_out describes the op either way
    // (kind == nullptr -> "skipped": empty legal price range).
    bool step_iter(std::uint64_t iter, FuzzResult& r, Op& op_out) {
        if (iter % PHASE_BLOCK_LEN == 0) {
            phase_             = roll_phase();
            churn_cancel_next_ = false;  // pairs don't span blocks
        }
        op_out = Op{};
        const char* bad = step(op_out, r);
        if (bad == nullptr) bad = check_cheap(op_out);
        ++ops_since_sweep_;
        if (bad == nullptr &&
            ops_since_sweep_ >=
                std::max<std::uint64_t>(INVARIANT_FULL_SWEEP_FLOOR,
                                        live_count_)) {
            bad              = check_full();
            ops_since_sweep_ = 0;
        }
        r.iterations = iter + 1;
        if (bad != nullptr) {
            r.clean            = false;
            r.fail_iteration   = iter;
            r.failed_invariant = bad;
            r.crossing_rejects = book_->rejected_crossings();
            report(r, op_out);
            return false;
        }
        return true;
    }

    // T20: capture the spec's "final LOB state" for bit-comparison.
    Fingerprint fingerprint() const {
        Fingerprint f{book_->best_bid_cached(), book_->best_ask_cached(),
                      book_->index_active_count(),
                      book_->pool().acquired_count(),
                      {}};
        f.live.reserve(live_count_);
        book_->debug_for_each_live([&f](OrderId id, const OrderNode* n) {
            f.live.emplace_back(id, n->side, n->price_idx, n->qty);
            return true;  // keep walking
        });
        std::sort(f.live.begin(), f.live.end());
        return f;
    }

    // ---- T22 shrinker (delta-debugging) ------------------------------------
    //
    // KEY INSIGHT: you cannot shrink a SEED. Dropping an op shifts every
    // `rng_() % live_count_` draw after it, so the generated trace is not
    // stable under deletion. So we shrink the CONCRETE op trace: record the
    // actual Op list, then replay that list DIRECTLY against a fresh book
    // (replay_trace), bypassing generation entirely. Delta-debugging then
    // drops ops and keeps any subset that still trips the SAME invariant.
    //
    // Returns the minimal reproducer (and dumps it to stderr). The PRD sketch
    // typed this `void`; returning the trace lets the meta-test (T23) assert
    // the <=16-op bound directly.
    static std::vector<Op> shrink(std::uint64_t seed,
                                  std::uint64_t failing_iteration,
                                  PhaseWeights weights = {}) {
        std::vector<Op> trace = record(seed, failing_iteration, weights);
        const char* want = replay_trace(trace);
        if (want == nullptr) {
            // The concrete replay must reproduce what generation caught, or
            // there is nothing honest to minimize. (Generation may catch a
            // bug via a ledger-relative invariant like (v) that replay sees
            // as its root-cause twin (ii') -- both fire on the same op.)
            std::fprintf(stderr,
                         "SHRINK: concrete replay did not reproduce the "
                         "failure for seed=%llu iter=%llu\n",
                         static_cast<unsigned long long>(seed),
                         static_cast<unsigned long long>(failing_iteration));
            return trace;
        }
        std::vector<Op> minimal = ddmin(std::move(trace), want);
        dump(minimal, want);
        return minimal;
    }

    // Replay a CONCRETE op trace against a fresh book, returning the first
    // invariant it trips (or nullptr if clean). Static entry point; the
    // instance does the work so it can reuse check_level/check_full.
    static const char* replay_trace(const std::vector<Op>& trace) {
        FuzzerHarnessT h(0);  // fresh book; seed is unused -- no generation here
        return h.run_trace(trace);
    }

private:
    enum class Phase { Boundary, Exhaust, Churn, Random };

    std::uint64_t draw_below(std::uint64_t n) { return rng_() % n; }

    // Weighted die, one roll per block. Cumulative walk over the weights:
    // d in [0,20) -> boundary, [20,35) -> exhaust, [35,50) -> churn,
    // [50,100) -> random (at the default 20/15/15/50). Draws from the same
    // single rng stream as everything else -- determinism contract.
    Phase roll_phase() {
        std::uint64_t d = draw_below(100);
        if (d < static_cast<std::uint64_t>(weights_.boundary)) {
            return Phase::Boundary;
        }
        d -= static_cast<std::uint64_t>(weights_.boundary);
        if (d < static_cast<std::uint64_t>(weights_.exhaust)) {
            return Phase::Exhaust;
        }
        d -= static_cast<std::uint64_t>(weights_.exhaust);
        if (d < static_cast<std::uint64_t>(weights_.churn)) {
            return Phase::Churn;
        }
        return Phase::Random;
    }

    // One op of whatever phase owns the current block.
    const char* step(Op& op, FuzzResult& r) {
        switch (phase_) {
            case Phase::Boundary:
                return step_boundary(op, r);
            case Phase::Exhaust:
                return step_exhaust(op, r);
            case Phase::Churn:
                return step_churn(op, r);
            default:
                return step_random(op, r);
        }
    }

    // Best-churn phase (T19): add at best_bid+1 / best_ask-1, then cancel
    // that same id on the next op -- every pair installs a new best and
    // immediately kills it, hammering the cache update and the scan-down
    // path. The pair's victim needs no search: a fresh add always sits at
    // the ledger tail. A 64-id base book is built first so the scan-down
    // has a real previous best to land on; when the spread is too tight
    // (best_bid+1 == best_ask) the op skips rather than cross. Pure phase.
    const char* step_churn(Op& op, FuzzResult& r) {
        Book& book = *book_;
        if (churn_cancel_next_) {  // second half of a pair: kill our add
            churn_cancel_next_ = false;
            return exec_cancel_at(op, r, live_count_ - 1);
        }
        if (live_count_ < CHURN_BASE) {  // standing book to scan down to
            return exec_add(op, r, /*inject_bad=*/false);
        }
        if (live_count_ == POOL_CAPACITY) {  // forced cancel: pool full
            return exec_cancel_at(op, r, draw_below(live_count_));
        }
        const Side side = (rng_() & 1u) ? Side::Bid : Side::Ask;
        int px;
        // Tight spread (best_bid+1 == best_ask) blocks the pair-add, and the
        // book here is otherwise static -- skipping would stall the phase for
        // the rest of the run. Relief valve: cancel a random victim instead;
        // if it rested at a best, the spread reopens.
        if (side == Side::Bid) {
            px = book.best_bid_cached() + 1;  // NO_BID=-1 widens to px 0
            if (px >= book.best_ask_cached()) {
                return exec_cancel_at(op, r, draw_below(live_count_));
            }
        } else {
            px = book.best_ask_cached() - 1;  // NO_ASK=1024 widens to px 1023
            if (px <= book.best_bid_cached()) {
                return exec_cancel_at(op, r, draw_below(live_count_));
            }
        }
        const char* bad = exec_add_at(op, r, side, px, /*inject_bad=*/false);
        if (bad == nullptr) churn_cancel_next_ = true;
        return bad;
    }

    // Exhaustion phase (T19): stateless oscillator -- live_count_ IS the
    // state. Below TARGET it climbs (adds); the op that touches TARGET flips
    // the condition and cancels, dropping to TARGET-1, so the threshold
    // alternates add/cancel with no coin and no mode flag. Near-full pool =
    // free list nearly dry (LIFO recycles the same few nodes) and the index
    // at its highest load factor. Pure phase: no bad-input injection.
    const char* step_exhaust(Op& op, FuzzResult& r) {
        if (live_count_ < EXHAUST_TARGET) {
            return exec_add(op, r, /*inject_bad=*/false);
        }
        return exec_cancel_at(op, r, draw_below(live_count_));
    }

    // Boundary phase (T19): build the ledger to BOUNDARY_WINDOW, then bounce
    // off it -- every cancel victims an id added within the last ~W ops, so
    // the book is hammered on YOUNG state (fresh hash cluster erases, unlink
    // of just-linked nodes, LIFO pool recycling). The tail window stays fresh
    // by construction: appends write at live_count_, and swap-and-pop only
    // ever moves the tail element, itself a recent add. Pure phase: no
    // bad-input injection (that belongs to the random phase).
    const char* step_boundary(Op& op, FuzzResult& r) {
        if (live_count_ < BOUNDARY_WINDOW) {
            return exec_add(op, r, /*inject_bad=*/false);
        }
        // count >= W here, so the window subtraction cannot underflow; at
        // POOL_CAPACITY this branch is the forced cancel.
        const std::size_t pick = live_count_ - 1 - draw_below(BOUNDARY_WINDOW);
        return exec_cancel_at(op, r, pick);
    }

    // The T18 uniform mix, unchanged. Coin: add vs cancel. Forced add when
    // the ledger is empty (nothing to cancel); forced cancel when it's full
    // (a fresh add would hit a legitimately dry pool and break "expect true").
    const char* step_random(Op& op, FuzzResult& r) {
        const bool do_add =
            live_count_ == 0 ||
            (live_count_ < POOL_CAPACITY && (rng_() & 1u));
        return do_add ? exec_add(op, r) : exec_cancel(op, r);
    }

    const char* exec_add(Op& op, FuzzResult& r, bool inject_bad = true) {
        Book& book = *book_;
        const Side side = (rng_() & 1u) ? Side::Bid : Side::Ask;
        // Legal = the crossing check cannot fire. Sentinels widen these to the
        // full axis when the other side is empty (NO_ASK=1024, NO_BID=-1).
        const int lo = (side == Side::Bid) ? 0 : book.best_bid_cached() + 1;
        const int hi = (side == Side::Bid) ? book.best_ask_cached() - 1
                                           : LimitOrderBook::MAX_LEVELS - 1;
        if (lo > hi) return nullptr;  // empty range (e.g. ask resting at 0): skip op
        const int px = lo + static_cast<int>(draw_below(
                                static_cast<std::uint64_t>(hi - lo + 1)));
        return exec_add_at(op, r, side, px, inject_bad);
    }

    // Add at a caller-chosen side/price (must be non-crossing -- callers own
    // the guard). The churn phase aims at best+-1; the random/build paths
    // draw a price above and delegate here.
    const char* exec_add_at(Op& op, FuzzResult& r, Side side, int px,
                            bool inject_bad) {
        Book& book = *book_;
        const auto qty = static_cast<std::int32_t>(
            1 + draw_below(LimitOrderBook::QTY_MAX));
        const bool dup =
            inject_bad && live_count_ > 0 && draw_below(BAD_INPUT_ONE_IN) == 0;
        if (dup) {
            const OrderId id = live_[draw_below(live_count_)];
            op = Op{"dup-add", side, px, qty, id, true, true, true, false};
            if (book.add_order(side, px, qty, id)) {
                return "duplicate-id add was accepted";
            }
            ++r.dup_rejects;
            return nullptr;
        }
        const OrderId id = next_id_++;
        op = Op{"add", side, px, qty, id, true, true, true, true};
        if (!book.add_order(side, px, qty, id)) {
            return "legal fresh add was rejected";
        }
        live_[live_count_++] = id;
        ++r.adds_ok;
        return nullptr;
    }

    const char* exec_cancel(Op& op, FuzzResult& r) {
        Book& book = *book_;
        if (draw_below(BAD_INPUT_ONE_IN) == 0) {
            // ids >= next_id_ have never been issued at this moment.
            const OrderId id = next_id_ + 1 + draw_below(1u << 20);
            op = Op{"cancel-unknown", Side::Bid, -1, 0, id,
                    false, true, false, false};
            if (book.cancel_order(id)) {
                return "unknown-id cancel was accepted";
            }
            ++r.unknown_rejects;
            return nullptr;
        }
        return exec_cancel_at(op, r, draw_below(live_count_));
    }

    // Cancel the live id at a caller-chosen ledger slot. The directed phases
    // pick their own victims (e.g. boundary's tail window); the random phase
    // picks uniformly above.
    const char* exec_cancel_at(Op& op, FuzzResult& r, std::size_t pick) {
        Book& book = *book_;
        const OrderId   id   = live_[pick];
        // Capture the node's level BEFORE the cancel destroys it -- (i') needs
        // to know which level to re-sum afterwards.
        const auto found = book.debug_find(id);
        if (!found.has_value()) {
            op = Op{"cancel", Side::Bid, -1, 0, id, false, true, false, false};
            return "ledger live id missing from index before cancel";
        }
        const Side side = (*found)->side;
        const int  px   = (*found)->price_idx;
        op = Op{"cancel", side, px, 0, id, true, true, false, false};
        if (!book.cancel_order(id)) {
            return "live cancel was rejected";
        }
        live_[pick] = live_[--live_count_];  // swap-and-pop
        ++r.cancels_ok;
        return nullptr;
    }

    // ---- cheap invariants: every op, O(1) or scoped to touched state -------

    const char* check_cheap(const Op& op) {
        const Book& book = *book_;
        // (iv) cached best ordering whenever both sides exist.
        const int bb = book.best_bid_cached();
        const int ba = book.best_ask_cached();
        if (bb != LimitOrderBook::NO_BID && ba != LimitOrderBook::NO_ASK &&
            bb >= ba) {
            return "(iv) best_bid_cached >= best_ask_cached";
        }
        // (v) counter form: three independent bookkeepers must agree -- the
        // pool's acquired count, the index's active count, and the fuzzer's
        // own ledger. The honest free-list walk lives in the full sweep.
        if (book.pool().acquired_count() != live_count_) {
            return "(v) pool acquired_count != fuzzer live count";
        }
        if (book.index_active_count() != live_count_) {
            return "(v) index active_count != fuzzer live count";
        }
        // (i') just-touched level re-summed independently.
        if (op.touched_level) {
            const char* bad = check_level(op.side, op.price_idx);
            if (bad != nullptr) return bad;
        }
        // (ii') just-affected id resolves the expected way.
        if (op.check_id) {
            const auto found = book.debug_find(op.id);
            if (op.expect_present) {
                if (!found.has_value()) {
                    return "(ii') touched id missing from index";
                }
                if ((*found)->id != op.id) {
                    return "(ii') index handle id mismatch";
                }
                if (op.verify_fields &&
                    ((*found)->qty != op.qty ||
                     (*found)->price_idx != op.price_idx ||
                     (*found)->side != op.side)) {
                    return "(ii') node fields differ from the add that made them";
                }
                // (vii) probe tripwire on the id we know is present.
                if (book.debug_probe_length(op.id) > PROBE_LIMIT) {
                    return "(vii) probe length > PROBE_LIMIT on touched id";
                }
            } else if (found.has_value()) {
                return "(ii') cancelled/unknown id still resolves";
            }
        }
        // (ii') plus one additional random live id sampled (spec).
        if (live_count_ > 0) {
            const OrderId sample = live_[draw_below(live_count_)];
            const auto    found  = book.debug_find(sample);
            if (!found.has_value() || (*found)->id != sample) {
                return "(ii') sampled live id does not resolve";
            }
            if (book.debug_probe_length(sample) > PROBE_LIMIT) {
                return "(vii) probe length > PROBE_LIMIT on sampled id";
            }
        }
        return nullptr;
    }

    // (i'): the touched level's linked list, summed independently, must agree
    // with the level's cached total AND the dense mirror (ADR-0001: cache is
    // maintained from LEVEL state, scans read the MIRROR -- comparing all
    // three catches drift in any one representation).
    const char* check_level(Side side, int px) const {
        const PriceLevel& lvl = book_->level(side, px);
        std::int64_t sum = 0;
        for (const OrderNode* n = lvl.head(); n != nullptr; n = n->next) {
            sum += n->qty;
        }
        if (sum != lvl.total_qty()) {
            return "(i') level list sum != total_qty";
        }
        if (lvl.total_qty() != book_->mirror_qty(side, px)) {
            return "(i') level total_qty != dense mirror";
        }
        return nullptr;
    }

    // ---- full-sweep invariants: every 1024 ops ------------------------------

    const char* check_full() const {
        const Book& book = *book_;
        // (iii) cache vs scan oracle, BOTH sides -- non-negotiable (spec).
        if (book.best_bid_cached() != book.best_bid_scan()) {
            return "(iii) best_bid_cached != scan_best(Bid)";
        }
        if (book.best_ask_cached() != book.best_ask_scan()) {
            return "(iii) best_ask_cached != scan_best(Ask)";
        }
        // (i) full sum invariant: every level, both sides.
        for (int s = 0; s < 2; ++s) {
            const Side side = (s == 0) ? Side::Bid : Side::Ask;
            for (int px = 0; px < LimitOrderBook::MAX_LEVELS; ++px) {
                if (check_level(side, px) != nullptr) {
                    return "(i) full level sum sweep failed";
                }
            }
        }
        // (vi) every live (id -> handle) resolves to a node actually resting
        // in a PriceLevel's list on the side the node records. THE executable
        // form of "no silent order loss": an order cannot half-exist.
        const bool all_resting = book.debug_for_each_live(
            [&book](OrderId id, const OrderNode* handle) {
                if (handle->id != id) return false;
                const PriceLevel& lvl = book.level(handle->side, handle->price_idx);
                for (const OrderNode* n = lvl.head(); n != nullptr; n = n->next) {
                    if (n == handle) return true;
                }
                return false;  // in the index but resting nowhere: half-lost
            });
        if (!all_resting) {
            return "(vi) live id does not resolve to a resting node";
        }
        // (v) walk form: the honest free-list audit the counters can't do.
        if (book.pool().acquired_count() + book.pool().free_list_length() !=
            POOL_CAPACITY) {
            return "(v) acquired_count + free_list_length != POOL_CAPACITY";
        }
        return nullptr;
    }

    // ---- T22 shrinker internals --------------------------------------------

    // Re-run generation from the seed, capturing the concrete op at every
    // index through `upto` (inclusive). Same step_iter sequence as run(), so
    // the captured ops are exactly what the original failing run executed.
    static std::vector<Op> record(std::uint64_t seed, std::uint64_t upto,
                                  PhaseWeights weights) {
        FuzzerHarnessT  h(seed, weights);
        std::vector<Op> trace;
        trace.reserve(static_cast<std::size_t>(upto) + 1);
        FuzzResult r{};
        r.clean = true;
        r.seed  = seed;
        for (std::uint64_t i = 0; i <= upto; ++i) {
            Op op{};
            const bool ok = h.step_iter(i, r, op);
            trace.push_back(op);
            if (!ok) break;  // recorded the failing op; stop
        }
        return trace;
    }

    // Apply ONE recorded op to book_ exactly as recorded; return the book's
    // actual boolean result. Skipped ops (kind == nullptr: empty legal price
    // range at record time) leave the book untouched.
    bool apply_op(const Op& op) {
        if (op.kind == nullptr) return true;
        const bool is_add = std::strcmp(op.kind, "add") == 0 ||
                            std::strcmp(op.kind, "dup-add") == 0;
        return is_add ? book_->add_order(op.side, op.price_idx, op.qty, op.id)
                      : book_->cancel_order(op.id);
    }

    // The result a correct book MUST return for this op kind. add / known-
    // cancel succeed; dup-add / unknown-cancel are rejected.
    static bool expected_return(const Op& op) {
        return std::strcmp(op.kind, "add") == 0 ||
               std::strcmp(op.kind, "cancel") == 0;
    }

    // Invariant check for a REPLAYED op. Book-internal invariants ((iv), (i'))
    // hold regardless of trace mutation, so they always run. Op-relative
    // checks ((ii'), field/probe) only apply when the op behaved as recorded:
    // a reduced trace can turn a real add into a crossing reject or a real
    // duplicate into a fresh id, and those mismatches are trace artifacts, not
    // bugs -- skip them rather than false-alarm.
    const char* check_replay(const Op& op, bool actual) {
        const Book& book = *book_;
        const int   bb   = book.best_bid_cached();
        const int   ba   = book.best_ask_cached();
        if (bb != LimitOrderBook::NO_BID && ba != LimitOrderBook::NO_ASK &&
            bb >= ba) {
            return "(iv) best_bid_cached >= best_ask_cached";
        }
        if (op.kind == nullptr) return nullptr;
        const bool as_recorded = (actual == expected_return(op));
        if (op.touched_level && as_recorded) {
            const char* bad = check_level(op.side, op.price_idx);
            if (bad != nullptr) return bad;
        }
        if (op.check_id && as_recorded) {
            const auto found = book.debug_find(op.id);
            if (op.expect_present) {
                if (!found.has_value()) {
                    return "(ii') touched id missing from index";
                }
                if ((*found)->id != op.id) {
                    return "(ii') index handle id mismatch";
                }
                if (op.verify_fields &&
                    ((*found)->qty != op.qty ||
                     (*found)->price_idx != op.price_idx ||
                     (*found)->side != op.side)) {
                    return "(ii') node fields differ from the add that made them";
                }
                if (book.debug_probe_length(op.id) > PROBE_LIMIT) {
                    return "(vii) probe length > PROBE_LIMIT on touched id";
                }
            } else if (found.has_value()) {
                return "(ii') cancelled/unknown id still resolves";
            }
        }
        return nullptr;
    }

    // Drive a concrete trace through book_ (fresh), checking after every op.
    const char* run_trace(const std::vector<Op>& trace) {
        std::uint64_t applied = 0;
        for (const Op& op : trace) {
            const bool  actual = apply_op(op);
            const char* bad    = check_replay(op, actual);
            ++applied;
            if (bad == nullptr && applied % INVARIANT_FULL_SWEEP_FLOOR == 0) {
                bad = check_full();
            }
            if (bad != nullptr) return bad;
        }
        return check_full();  // final sweep regardless of length
    }

    // Does this candidate trace still trip the SAME invariant we are shrinking
    // toward? Requiring the exact invariant string keeps ddmin from "shrinking"
    // into a different failure.
    static bool triggers(const std::vector<Op>& cand, const char* want) {
        const char* got = replay_trace(cand);
        return got != nullptr && std::strcmp(got, want) == 0;
    }

    // Zeller-style delta-debugging: at each granularity, try removing one
    // chunk; if the remainder still triggers, keep it and coarsen; otherwise
    // refine (double the chunk count) until chunk size 1. Converges to a
    // 1-minimal trace. Deterministic: replay_trace draws no randomness.
    static std::vector<Op> ddmin(std::vector<Op> trace, const char* want) {
        std::size_t n = 2;
        while (trace.size() >= 2) {
            const std::size_t chunk =
                std::max<std::size_t>(1, trace.size() / n);
            bool reduced = false;
            for (std::size_t start = 0; start < trace.size(); start += chunk) {
                std::vector<Op> cand;
                cand.reserve(trace.size());
                for (std::size_t k = 0; k < trace.size(); ++k) {
                    if (k < start || k >= start + chunk) cand.push_back(trace[k]);
                }
                if (cand.size() < trace.size() && triggers(cand, want)) {
                    trace   = std::move(cand);
                    n       = std::max<std::size_t>(n - 1, 2);
                    reduced = true;
                    break;
                }
            }
            if (!reduced) {
                if (n >= trace.size()) break;
                n = std::min(trace.size(), n * 2);
            }
        }
        return trace;
    }

    // Human-readable failure report (spec): one line per surviving op.
    static void dump(const std::vector<Op>& trace, const char* want) {
        std::fprintf(stderr, "SHRINK minimal=%zu ops invariant=\"%s\"\n",
                     trace.size(), want);
        for (std::size_t i = 0; i < trace.size(); ++i) {
            const Op& op = trace[i];
            std::fprintf(stderr,
                         "  [%zu] %-14s side=%s px=%d qty=%d id=%llu\n", i,
                         op.kind != nullptr ? op.kind : "(skipped)",
                         op.side == Side::Bid ? "bid" : "ask", op.price_idx,
                         op.qty, static_cast<unsigned long long>(op.id));
        }
    }

    // T20: op-sequence equality at one index -- the "identical op sequence"
    // the replay contract checks. kind is a string literal, NULL on a skipped
    // op (empty legal price range); compare it null-safely so two skips match.
    static bool ops_equal(const Op& x, const Op& y) {
        if ((x.kind == nullptr) != (y.kind == nullptr)) return false;
        if (x.kind != nullptr && std::strcmp(x.kind, y.kind) != 0) return false;
        return x.side == y.side && x.price_idx == y.price_idx &&
               x.qty == y.qty && x.id == y.id;
    }

    // Failure report (spec): seed, iteration, op, invariant name. stderr is
    // fine here -- the failure path is allowed to be slow.
    static void report(const FuzzResult& r, const Op& op) {
        std::fprintf(stderr,
                     "FUZZ FAILURE seed=%llu iter=%llu op=%s side=%s px=%d "
                     "qty=%d id=%llu invariant=\"%s\"\n",
                     static_cast<unsigned long long>(r.seed),
                     static_cast<unsigned long long>(r.fail_iteration),
                     op.kind != nullptr ? op.kind : "(skipped)",
                     op.side == Side::Bid ? "bid" : "ask", op.price_idx, op.qty,
                     static_cast<unsigned long long>(op.id),
                     r.failed_invariant);
    }

    std::uint64_t                   seed_;
    std::mt19937_64                 rng_;
    std::unique_ptr<Book>           book_;  // ~3.3 MB -> heap, not stack
    std::vector<OrderId>            live_;  // swap-and-pop ledger of live ids
    std::size_t                     live_count_ = 0;
    OrderId                         next_id_    = 1;  // ids >= next_id_ never issued
    PhaseWeights                    weights_;
    Phase                           phase_ = Phase::Random;  // re-rolled per block
    std::uint64_t                   ops_since_sweep_ = 0;
    bool                            churn_cancel_next_ = false;
};

// The production harness: every existing caller (gtest, hft_fuzz, T20 replay)
// uses this name unchanged. T23 instantiates FuzzerHarnessT<BuggyLOB> directly.
using FuzzerHarness = FuzzerHarnessT<LimitOrderBook>;
