#!/bin/bash
# Host unit test of the libSceUlt HLE (tests/ult/ult_unit.c): work-area sizes, runtime/pool records, mutex
# exclusion across threads, recursion, TryLock, owner and destroy rules, the shims on a fake GuestContext and
# the NPS5_ULT / NPS5_UNRESOLVED_RET0 gate. Synthetic objects only; native arm64; only temp files.
# Runs twice: a plain build, then a -fsanitize=thread build, so a data race in the module fails the test.
set -u
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
R="$ROOT/pkg/runtime"
OUT="${TMPDIR:-/tmp}/ult_unit.$$"
INC="-I$R/core -I$R/modules/libSceUlt"
SRC=("$ROOT/tests/ult/ult_unit.c" "$R/modules/libSceUlt/nps5_ult.c" "$R/modules/libSceUlt/nps5_ult_shims.c")
clang -O1 -g -Wall -Wextra -Wno-unused-parameter -Werror $INC "${SRC[@]}" -o "$OUT" || exit 1
"$OUT" 2>/dev/null
rc=$?
rm -f "$OUT"
[ "$rc" = 0 ] || exit "$rc"
clang -O1 -g -fsanitize=thread $INC "${SRC[@]}" -o "$OUT.tsan" || exit 1
TSAN_OPTIONS="halt_on_error=1 exitcode=66" "$OUT.tsan" >/dev/null 2>"$OUT.err"
rc=$?
grep -v '^\[nps5-ult\]\|^\[ps4-recomp\] WARN' "$OUT.err"
rm -f "$OUT.tsan" "$OUT.err"
[ "$rc" = 0 ] && echo "ult_unit (thread sanitizer): passed"
exit "$rc"
