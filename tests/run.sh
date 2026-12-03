#!/usr/bin/env bash
# Runtime/compiler regression tests: each tests/*.cmm prints PASS/FAIL lines.
#   CMM=path/to/cmm tests/run.sh
set -u
HERE="$(cd "$(dirname "$0")" && pwd)"
CMM="${CMM:-$HERE/../bootstrap/cmm}"
fail=0
for f in "$HERE"/*.cmm; do
  out=$("$CMM" run "$f" 2>&1); rc=$?
  echo "$out" | grep -E '^(PASS|FAIL)'
  if [ $rc -ne 0 ] || echo "$out" | grep -q '^FAIL' || ! echo "$out" | grep -q '^PASS'; then echo "FAIL $(basename "$f") rc=$rc"; fail=1; fi
done
exit $fail
