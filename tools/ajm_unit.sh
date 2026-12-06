#!/bin/bash
# Build and run tests/hlesys/ajm_unit.c: the Ajm batch builder and worker over the real minimp3
# decoder (3rdparty submodules must be initialised; in a plain worktree pass NPS5_3RDPARTY=<checkout>/3rdparty).
# The unit includes ps4_ajm.c itself (its static resampler / gapless helpers are tested directly).
# Native arm64 only; no guest code runs.
set -eu
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
R="$ROOT/pkg/runtime"
TP="${NPS5_3RDPARTY:-$ROOT/3rdparty}" # submodule dir (a plain worktree has them empty)
OUT="${TMPDIR:-/tmp}/ajm_unit.$$"
INC="-I$R/core -I$R/kernel/syscalls -I$R/kernel/memory -I$R/kernel/threading -I$R/kernel/sync -I$R/modules/libSceAjm -I$TP/minimp3 -I$TP/libatrac9/C/src"
clang -O1 -g -Wall -Wno-unused-function -Wno-unused-variable $INC \
  "$ROOT/tests/hlesys/ajm_unit.c" "$TP"/libatrac9/C/src/*.c -lm -o "$OUT"
"$OUT"; rc=$?; rm -f "$OUT"; exit $rc
