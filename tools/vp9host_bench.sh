#!/bin/bash
# Offline cost of [vp9host]: tests/vp9host/vp9host_bench.c (synthetic 1080p / 4K VP9 clips, host libvpx direct by
# thread count and through the shims). CPU only; run on a quiet machine for numbers worth quoting.
#   tools/vp9host_bench.sh [frames]
set -eu
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
R="$ROOT/pkg/runtime"
VP="${VPX_PREFIX:-/opt/homebrew}"
[ -f "$VP/include/vpx/vpx_decoder.h" ] || { echo "SKIP vp9host_bench: no libvpx in $VP"; exit 0; }
OUT="${TMPDIR:-/tmp}/vp9host_bench.$$"
INC="-I$R/core -I$R/kernel/syscalls -I$R/kernel/memory -I$R/kernel/threading -I$R/kernel/sync -I$R/modules/libc -I$R/modules/libSceUeMalloc -I$R/modules/libSceAnyPS5 -I$VP/include"
clang -O2 -Wall -Wno-unused-function $INC "$ROOT/tests/vp9host/vp9host_bench.c" "$R/modules/libSceAnyPS5/nps5_vp9host_vt.c" \
  -L"$VP/lib" -lvpx -framework VideoToolbox -framework CoreMedia -framework CoreVideo -framework CoreFoundation -o "$OUT"
NPS5_LIBVPX="${NPS5_LIBVPX:-$VP/lib/libvpx.dylib}" "$OUT" "${1:-60}"; rc=$?; rm -f "$OUT"; exit $rc
