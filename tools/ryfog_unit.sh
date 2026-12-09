#!/bin/bash
# Host test of the [ryfog] define-list rewrite (tests/ryfog/t_ryfog.c, nps5_ryfog_logic.h) + a compile check of the shim
# (nps5_ryfog.c) against the runtime headers.
set -eu
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
R="$ROOT/pkg/runtime"
T="$(mktemp -d)"; trap 'rm -rf "$T"' EXIT
clang -O1 -Wall -Wextra -Wno-unused-function "$ROOT/tests/ryfog/t_ryfog.c" -o "$T/rf" && "$T/rf"
INC="-I$R/core -I$R/kernel/syscalls -I$R/kernel/memory -I$R/kernel/threading -I$R/kernel/sync -I$R/modules/libc -I$R/modules/libSceUeMalloc -I$R/modules/libSceAnyPS5"
clang -O1 -Wall -Wno-unused-function $INC -c "$R/modules/libSceAnyPS5/nps5_ryfog.c" -o "$T/nps5_ryfog.o"
nm "$T/nps5_ryfog.o" | grep -q " T _nps5_ryfog_calc_job$" || { echo "ryfog_unit: shim symbol missing"; exit 1; }
echo "ryfog_unit: shim compiles"
