#!/bin/bash
# Build and run tests/vp9host/vp9host_unit.c: the [vp9host] VP9 decoder-interface shims (NPS5_RY_VP9_HOST=1) against
# direct host libvpx decodes of synthetic clips the test encodes. The test links libvpx (headers + library from Homebrew,
# or VPX_PREFIX) to encode and to decode the reference; the runtime itself only dlopens it. Skips (exit 0, message) when
# libvpx is not installed. The VideoToolbox cases (NPS5_RY_VP9_HOST=vt) run when the Mac has a hardware VP9 decoder.
set -eu
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
R="$ROOT/pkg/runtime"
VP="${VPX_PREFIX:-/opt/homebrew}"
if [ ! -f "$VP/include/vpx/vpx_decoder.h" ]; then echo "SKIP vp9host_unit: no libvpx in $VP"; exit 0; fi
OUT="${TMPDIR:-/tmp}/vp9host_unit.$$"
INC="-I$R/core -I$R/kernel/syscalls -I$R/kernel/memory -I$R/kernel/threading -I$R/kernel/sync -I$R/modules/libc -I$R/modules/libSceUeMalloc -I$R/modules/libSceAnyPS5 -I$VP/include"
clang -O1 -g -Wall -Wno-unused-function -Wno-deprecated-declarations $INC "$ROOT/tests/vp9host/vp9host_unit.c" \
  "$R/modules/libSceAnyPS5/nps5_vp9host_vt.c" -L"$VP/lib" -lvpx -framework VideoToolbox -framework CoreMedia -framework CoreVideo \
  -framework CoreFoundation -o "$OUT"
NPS5_LIBVPX="${NPS5_LIBVPX:-$VP/lib/libvpx.dylib}" "$OUT"; rc=$?; rm -f "$OUT"; rm -rf "$OUT.dSYM"; exit $rc
