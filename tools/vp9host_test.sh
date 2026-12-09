#!/bin/bash
# End-to-end test of [vp9host] (pkg/runtime/modules/libSceAnyPS5/nps5_vp9host.c) through the translator: a synthetic
# program (tests/vp9host/t_vp9host.c) with a libvpx-shaped VP9 decoder interface and the title's frame-buffer callback
# logic is translated with a -hle-replace table that wraps its four interface functions with the nps5_vp9host_* shims,
# built and run (tools/run_sandboxed.sh only) with NPS5_RY_VP9_HOST off and on. Off: the program's own functions run and
# nothing is decoded. On: the host libvpx decodes the clip (tests/vp9host/vp9clip.c encodes it and prints what a direct
# libvpx decode gives) into buffers the program's callbacks hand out (guest code called from the host decoder), and the
# frame count and the hash of every visible row must equal the direct decode; the same with NPS5_RY_VP9_HOST=vt
# (VideoToolbox). Needs the payload SDK, clang and libvpx.
#   tools/vp9host_test.sh [--timeout SECS]
# Nothing but the arm64 output of this repo's translator is executed (plus the host clip helper).
set -u
export NPS5_AUDIO_NULL="${NPS5_AUDIO_NULL:-1}"
ROOT="$(cd "$(dirname "$0")/.." && pwd)"; B="$ROOT/tests/ps5/build/vp9host"; TMO=60
[ "${1:-}" = "--timeout" ] && TMO="$2"
VP="${VPX_PREFIX:-/opt/homebrew}"
[ -f "$VP/include/vpx/vpx_decoder.h" ] || { echo "SKIP vp9host_test: no libvpx in $VP"; exit 0; }
SDK="${PS5_SDK_DIR:-${NPS5_ROOT:?set NPS5_ROOT (see BUILDING.md)}/testbed/bin/ps5-payload-sdk/extracted/ps5-payload-sdk}"
export PATH="/opt/homebrew/opt/llvm/bin:$PATH"
mkdir -p "$B"
BIN="${PS4RECOMP_BIN:-$B/ps4-recomp}"
[ -n "${PS4RECOMP_BIN:-}" ] || ( cd "$ROOT" && GOFLAGS=-mod=vendor go build -o "$BIN" ./cmd/ps4-recomp ) || { echo "translator build failed"; exit 2; }
clang -O1 -I"$VP/include" "$ROOT/tests/vp9host/vp9clip.c" -L"$VP/lib" -lvpx -o "$B/vp9clip" || { echo "clip helper build failed"; exit 2; }
"$B/vp9clip" 96 64 24 "$B/vp9clip.h" > "$B/ref.txt" || { echo "clip helper failed"; exit 2; }
ref() { sed -n "s/^$1=//p" "$B/ref.txt"; }
elf="$B/t_vp9host.elf"
"$SDK/bin/prospero-clang" -O1 -ffp-contract=off -Wno-everything -I"$B" "$ROOT/tests/vp9host/t_vp9host.c" -o "$elf" 2> "$elf.log" || { echo "ELF build failed, see $elf.log"; exit 2; }
fa() { local l; l=$(llvm-nm -S "$elf" | awk -v s="$1" '$4==s {print $1, $2; exit}'); [ -n "$l" ] || return
  printf '{"name":"%s","addr":"0x%s","size":%d,"shim":"%s","wrap":true}' "$1" "${l% *}" "$((16#${l#* }))" "$2"; }
I=$(fa vp9_dec_init nps5_vp9host_init); D=$(fa vp9_dec_destroy nps5_vp9host_destroy)
C=$(fa vp9_dec_decode nps5_vp9host_decode); G=$(fa vp9_dec_get_frame nps5_vp9host_get_frame)
[ -n "$I" ] && [ -n "$D" ] && [ -n "$C" ] && [ -n "$G" ] || { echo "symbols not found"; exit 2; }
cat > "$B/table.json" <<JSON
{"name":"t_vp9host","funcs":[ $I, $D, $C, $G ], "params":[{"key":"vp9host.libvpx","value":"0x10b00"},{"key":"vp9host.cfg_size","value":"0x30"}]}
JSON
d="$B/work"; rm -rf "$d"; mkdir -p "$d"
"$BIN" -compile=false -hle-replace "$B/table.json" -hle-replace-unverified -o "$d/out" "$elf" > "$d/translate.log" 2>&1 || { echo "TRANSLATE-FAIL ($(grep -m1 -iE 'error' "$d/translate.log" | cut -c1-200))"; exit 1; }
grep -q "Function replacements" "$d/translate.log" || { echo "translator did not report the replacements"; exit 1; }
"$ROOT/tools/m1_native_build.sh" "$d/out" "$d/native" > "$d/build.log" 2>&1 || { echo "BUILD-FAIL ($(tail -1 "$d/build.log" | cut -c1-150))"; exit 1; }
N=$(sed -n 's/^#define VP9CLIP_N //p' "$B/vp9clip.h")
fail=0
check() { # mode env expectations...
  local mode="$1" env="$2"; shift 2
  ( cd "$d/out" && NPS5_WORKDIR="$B" NPS5_EXTRA_ENV="$env" "$ROOT/tools/run_sandboxed.sh" "$TMO" "$d/native" > "$d/stdout.$mode" 2> "$d/stderr.$mode" ); local rc=$? bad=""
  grep -qx "result=DONE" "$d/stdout.$mode" || bad="no result line (rc=$rc)"
  for kv in "$@"; do
    k=${kv%%=*}; v=${kv#*=}; got=$(sed -n "s/^$k=//p" "$d/stdout.$mode")
    [ "$got" = "$v" ] || bad="$bad $k=$got(want $v)"
  done
  if [ -z "$bad" ]; then echo "$mode: PASS $(grep -m1 '^\[vp9host\] dec ' "$d/stderr.$mode" | cut -c1-160)"; else echo "$mode: FAIL$bad $(grep -m1 -E 'FATAL|fault|vp9host' "$d/stderr.$mode" | cut -c1-160)"; fail=1; fi
}
LIB="NPS5_LIBVPX=$VP/opt/libvpx/lib/libvpx.12.dylib"
[ -f "$VP/opt/libvpx/lib/libvpx.12.dylib" ] || LIB="NPS5_LIBVPX=$VP/lib/libvpx.dylib"
# the program opens the stream twice (probe: 1 packet, then all N): 2 inits, 2 destroys, N + 1 decodes
check off "NPS5_RY_VP9_HOST=0" init_rc=0 destroy_rc=0 frames=0 errors=0 fb_get=0 body_init=2 body_destroy=2 body_decode="$((N + 1))" body_get_frame="$((N + 1))"
# the control arm of an A/B: switch off with NPS5_RY_VP9_STATS=1 times the program's own decoder, output unchanged
check offstats "NPS5_RY_VP9_HOST=0 NPS5_RY_VP9_STATS=1" init_rc=0 destroy_rc=0 frames=0 fb_get=0 body_init=2 body_destroy=2 body_decode="$((N + 1))" body_get_frame="$((N + 1))"
[ "$(grep -c "^\[vp9host\] guest dec .* destroy: " "$d/stderr.offstats")" = 2 ] && grep -q "^\[vp9host\] guest dec .* destroy: .*, $N frames" "$d/stderr.offstats" && echo "guest timing: PASS" || { echo "guest timing: FAIL"; fail=1; }
on=(init_rc=0 destroy_rc=0 frames="$(ref frames)" errors="$(ref errors)" fnv="$(ref fnv)" iter_bad=0 outside=0 fb_in_use=0 body_init=0 body_destroy=0 body_decode=0 body_get_frame=0)
check on "NPS5_RY_VP9_HOST=1 $LIB" "${on[@]}"
check on1 "NPS5_RY_VP9_HOST=1 NPS5_RY_VP9_THREADS=1 $LIB" "${on[@]}"
# the guest's callbacks served every frame buffer and got every one back
g=$(sed -n 's/^fb_get=//p' "$d/stdout.on"); r=$(sed -n 's/^fb_rel=//p' "$d/stdout.on")
if [ -n "$g" ] && [ "$g" -gt 0 ] && [ "$g" = "$r" ]; then echo "guest callbacks: PASS (get $g = release $r)"; else echo "guest callbacks: FAIL (get $g release $r)"; fail=1; fi
# VideoToolbox (when the Mac has a VP9 hardware decoder): same picture, one guest buffer at a time, all returned
if [ "$(uname -m)" = arm64 ] && grep -q "VideoToolbox" "$d/out/build.ninja"; then
  check vt "NPS5_RY_VP9_HOST=vt $LIB" "${on[@]}"
  grep -q "decoder .*: VideoToolbox" "$d/stderr.vt" && echo "vt backend: PASS" || { echo "vt backend: FAIL (not used: $(grep -m1 'vp9host\] decoder' "$d/stderr.vt" | cut -c1-160))"; fail=1; }
fi
# probe + playback: two host decoders on the same ctx, each destroyed (the title's open sequence, ry_av1)
[ "$(grep -c '^\[vp9host\] dec .* destroy: ' "$d/stderr.on")" = 2 ] && [ "$(grep -c '^\[vp9host\] dec .* destroy: ' "$d/stderr.vt")" = 2 ] \
  && echo "probe + re-create: PASS" || { echo "probe + re-create: FAIL"; fail=1; }
# own buffers (callbacks ignored): same picture, the program's callbacks never called
check ownfb "NPS5_RY_VP9_HOST=1 NPS5_RY_VP9_OWNFB=1 $LIB" init_rc=0 frames="$(ref frames)" fnv="$(ref fnv)" fb_get=0 fb_rel=0 body_decode=0
exit $fail
