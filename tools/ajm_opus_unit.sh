#!/bin/bash
# Build and run tests/hlesys/ajm_opus_unit.c: the Ajm Opus decoder (NPS5_AJM_OPUS=1) against libopus.
# The test links libopus (headers + library from Homebrew, or OPUS_PREFIX) to encode its synthetic
# input; the runtime itself only dlopens it. Skips (exit 0, message) when libopus is not installed.
set -eu
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
R="$ROOT/pkg/runtime"
TP="${NPS5_3RDPARTY:-$ROOT/3rdparty}" # submodule dir (a plain worktree has them empty)
OP="${OPUS_PREFIX:-/opt/homebrew}"
if [ ! -f "$OP/include/opus/opus.h" ]; then echo "SKIP ajm_opus_unit: no libopus in $OP"; exit 0; fi
OUT="${TMPDIR:-/tmp}/ajm_opus_unit.$$"
INC="-I$R/core -I$R/kernel/syscalls -I$R/kernel/memory -I$R/kernel/threading -I$R/kernel/sync -I$R/modules/libSceAjm -I$TP/minimp3 -I$TP/libatrac9/C/src -I$OP/include"
clang -O1 -g -Wall -Wno-unused-function -Wno-unused-variable $INC \
  "$ROOT/tests/hlesys/ajm_opus_unit.c" "$TP"/libatrac9/C/src/*.c -L"$OP/lib" -lopus -lm -o "$OUT"
NPS5_LIBOPUS="$OP/lib/libopus.dylib" "$OUT"; rc=$?; rm -f "$OUT"; exit $rc
