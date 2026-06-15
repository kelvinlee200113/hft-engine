#!/usr/bin/env bash
# T29b — banned-phrase honesty guard.
#
# Greps repo deliverables (README, MEMORY_ORDERING.md, bench_results.md, and the
# source tree) and FAILS the build on any honesty-rule violation. Spec:
# .scratch/hft-engine-mvp/29b-banned-phrase-ci-guard.md
#
# Negation-aware: a banned phrase that is denied on the same line (preceded by
# not / never / no / without) is an honest disclaimer, not a claim, and passes.
# The guard punishes claims, not honesty.
#
# Scope is the repo only. It CANNOT see the resume / LinkedIn / the PDF you send
# to recruiters — run the same checklist by hand against those before every send.
#
# Uses \b word boundaries (works with macOS/BSD and GNU grep); runs in b.sh
# and as a pre-push hook (githooks/pre-push).
set -uo pipefail

repo_root="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
cd "$repo_root"

# Deliverables in scope; skip any that don't exist yet (e.g. MEMORY_ORDERING.md).
scope=(README.md bench_results.md MEMORY_ORDERING.md)
for d in src include; do [ -d "$d" ] && scope+=("$d"); done
files=()
for p in "${scope[@]}"; do [ -e "$p" ] && files+=("$p"); done

# A same-line denial (negation word before the phrase) is allowed.
NEG='(\b(not|never|no|without)\b)'
status=0

report() { # $1 = heading, $2 = hits
  echo "$1"
  printf '%s\n' "$2" | sed 's/^/  ✗ /'
  status=1
}

# --- Repo-wide hard bans (negation-aware) ------------------------------------
for phrase in 'formal proof' 'publishable' 'matching engine' 'feed handler' 'rdtsc'; do
  hits="$(grep -rniE "$phrase" "${files[@]}" 2>/dev/null \
          | grep -viE "${NEG}.*${phrase}")" || true
  [ -n "$hits" ] && report "Banned phrase: \"$phrase\"" "$hits"
done

# --- "LMAX Disruptor" allowed only when preceded by "inspired by" ------------
hits="$(grep -rniE 'LMAX Disruptor' "${files[@]}" 2>/dev/null \
        | grep -viE 'inspired[- ]by[^A-Za-z0-9]{0,8}LMAX Disruptor')" || true
[ -n "$hits" ] && report 'Banned: "LMAX Disruptor" not preceded by "inspired by"' "$hits"

# --- Cycle-claim rule: bench_results.md only (negation-aware) -----------------
# Match the claim phrases; deliberately NOT bare \bcycles?\b (an honest
# "not cycles — virtual ticks" note must survive).
if [ -e bench_results.md ]; then
  CY='cycle counter|cycle-accurate|"cycles"'
  hits="$(grep -niE "$CY" bench_results.md \
          | grep -viE "${NEG}.*(${CY})")" || true
  [ -n "$hits" ] && report 'Cycle-claim in bench_results.md' "$hits"
fi

echo
if [ "$status" -ne 0 ]; then
  echo "FAIL: honesty-rule violation(s) above. (Negated/denied mentions are allowed.)"
  exit 1
fi
echo "OK: no banned phrases in ${files[*]}"
