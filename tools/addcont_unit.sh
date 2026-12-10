#!/bin/bash
# Build and run the host unit test of the add-on (downloadable content) entitlements (tests/addcont/addcont_unit.c):
# the nps5addcont/1 manifest parser and the libSceNpEntitlementAccess add-on queries over a fake GuestContext.
# Native arm64 only; no guest/x86 code is executed; manifests are synthetic and live under a temp dir.
set -eu
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
R="$ROOT/pkg/runtime"
OUT="${TMPDIR:-/tmp}/addcont_unit.$$"
clang -O1 -g -Wall -Wextra -Wno-unused-parameter -I"$R/core" -I"$R/modules/libSceAppContent" \
  "$ROOT/tests/addcont/addcont_unit.c" "$R/modules/libSceAppContent/nps5_addcont.c" -o "$OUT"
"$OUT"; rc=$?; rm -rf "$OUT" "$OUT.dSYM"; exit $rc
