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
# Negative tests: each tests/fail/*.cmm must be rejected, with the message named on its first line.
for f in "$HERE"/fail/*.cmm; do
  want=$(sed -n '1s|^// expect-error: ||p' "$f")
  out=$("$CMM" check "$f" 2>&1); rc=$?
  if [ $rc -ne 0 ] && echo "$out" | grep -qF "$want"; then echo "PASS fail/$(basename "$f")"; else echo "FAIL fail/$(basename "$f") (wanted: $want)"; fail=1; fi
done
# C-name safety on Windows: the generated C must still parse with <windows.h> macros in scope.
if python3 -m ziglang version >/dev/null 2>&1; then
  "$CMM" build "$HERE/CNames.cmm" --emit-c >/dev/null 2>&1
  if python3 -m ziglang cc -target x86_64-windows-gnu -c -o "${TMPDIR:-/tmp}/cnames.obj" -include windows.h -I"$HERE/../runtime" "$HERE/CNames.c" 2>/dev/null; then echo "PASS CNames windows.h"; else echo "FAIL CNames windows.h"; fail=1; fi
  rm -f "$HERE/CNames.c"
fi
exit $fail
