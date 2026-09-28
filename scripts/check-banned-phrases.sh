#!/usr/bin/env bash
# Reject unsupported claims in public project files. Negated phrases are allowed.
set -uo pipefail

repo_root="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
cd "$repo_root"

# Public files in scope; skip files that do not exist.
scope=(README.md bench_results.md docs/memory-ordering.md)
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

# Repo-wide claim restrictions.
for phrase in 'formal proof' 'publishable' 'matching engine' 'feed handler' 'rdtsc'; do
  hits="$(grep -rniE "$phrase" "${files[@]}" 2>/dev/null \
          | grep -viE "${NEG}.*${phrase}")" || true
  [ -n "$hits" ] && report "Banned phrase: \"$phrase\"" "$hits"
done

# "LMAX Disruptor" requires "inspired by".
hits="$(grep -rniE 'LMAX Disruptor' "${files[@]}" 2>/dev/null \
        | grep -viE 'inspired[- ]by[^A-Za-z0-9]{0,8}LMAX Disruptor')" || true
[ -n "$hits" ] && report 'Banned: "LMAX Disruptor" not preceded by "inspired by"' "$hits"

# Restrict cycle claims in benchmark results; bare "cycles" remains allowed.
if [ -e bench_results.md ]; then
  CY='cycle counter|cycle-accurate|"cycles"'
  hits="$(grep -niE "$CY" bench_results.md \
          | grep -viE "${NEG}.*(${CY})")" || true
  [ -n "$hits" ] && report 'Cycle-claim in bench_results.md' "$hits"
fi

echo
if [ "$status" -ne 0 ]; then
  echo "FAIL: unsupported claim(s) found. Negated mentions are allowed."
  exit 1
fi
echo "OK: no banned phrases in ${files[*]}"
