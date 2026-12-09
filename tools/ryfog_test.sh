#!/bin/bash
# End-to-end test of [ryfog] (pkg/runtime/modules/libSceAnyPS5/nps5_ryfog.c) through the translator: the synthetic program
# tests/ryfog/t_ryfog_prog.c (a shader-request factory shaped like the wrapped one + a builder) is translated with a -hle-replace
# table that wraps the factory with nps5_ryfog_calc_job, built, and run (tools/run_sandboxed.sh only) with the switch off, the log
# only, a rule built from the addresses the program prints, and a rule with a wrong block address (refused). Checks the jobs'
# lists, the move path (stolen = owned array taken over, copied = not-owned list), what the request destructor freed, that every
# request came back with its own words, and the stack canary. Needs the payload SDK and clang.
#   tools/ryfog_test.sh [--timeout SECS]
# Nothing but the arm64 output of this repo's translator is executed.
set -u
export NPS5_AUDIO_NULL="${NPS5_AUDIO_NULL:-1}"
ROOT="$(cd "$(dirname "$0")/.." && pwd)"; B="$ROOT/tests/ps5/build/ryfog"; TMO=60
[ "${1:-}" = "--timeout" ] && TMO="$2"
SDK="${PS5_SDK_DIR:-${NPS5_ROOT:?set NPS5_ROOT (see BUILDING.md)}/testbed/bin/ps5-payload-sdk/extracted/ps5-payload-sdk}"
export PATH="/opt/homebrew/opt/llvm/bin:$PATH"
mkdir -p "$B"
BIN="${PS4RECOMP_BIN:-$B/ps4-recomp}"
[ -n "${PS4RECOMP_BIN:-}" ] || ( cd "$ROOT" && GOFLAGS=-mod=vendor go build -o "$BIN" ./cmd/ps4-recomp ) || { echo "translator build failed"; exit 2; }
elf="$B/t_ryfog_prog.elf"
"$SDK/bin/prospero-clang" -O1 -Wno-everything "$ROOT/tests/ryfog/t_ryfog_prog.c" -o "$elf" 2> "$elf.log" || { echo "ELF build failed, see $elf.log"; exit 2; }
l=$(llvm-nm -S "$elf" | awk '$4=="calc_job" {print $1, $2; exit}'); [ -n "$l" ] || { echo "calc_job not found"; exit 2; }
printf '{"name":"t_ryfog","funcs":[{"name":"calc_job","addr":"0x%s","size":%d,"shim":"nps5_ryfog_calc_job","wrap":true}]}\n' "${l% *}" "$((16#${l#* }))" > "$B/table.json"
d="$B/work"; rm -rf "$d"; mkdir -p "$d"
"$BIN" -compile=false -hle-replace "$B/table.json" -hle-replace-unverified -o "$d/out" "$elf" > "$d/translate.log" 2>&1 || { echo "TRANSLATE-FAIL ($(grep -m1 -iE 'error' "$d/translate.log" | cut -c1-200))"; exit 1; }
grep -q "Function replacements t_ryfog: 1 guest functions" "$d/translate.log" || { echo "translator did not report the replacement"; exit 1; }
# CPU-only build: the GPU seam symbols the runtime references weakly (defined only with NPS5_HAVE_ANYPS5_AGC) as "no GPU"
cp "$ROOT/tests/ryfog/no_gpu_seam.c" "$d/out/nps5_test_no_gpu_seam.c"
"$ROOT/tools/m1_native_build.sh" "$d/out" "$d/native" > "$d/build.log" 2>&1 || { echo "BUILD-FAIL ($(tail -1 "$d/build.log" | cut -c1-150))"; exit 1; }
fail=0
runp() { ( cd "$d/out" && NPS5_WORKDIR="$B" NPS5_EXTRA_ENV="$2" "$ROOT/tools/run_sandboxed.sh" "$TMO" "$d/native" > "$d/stdout.$1" 2> "$d/stderr.$1" ); }
check() { # mode env expectations...
  local mode="$1" env="$2"; shift 2
  runp "$mode" "$env"; local rc=$? bad=""
  grep -qx "result=DONE" "$d/stdout.$mode" || bad="no result line (rc=$rc)"
  for kv in "$@"; do
    k=${kv%%=*}; v=${kv#*=}; got=$(sed -n "s/^$k=//p" "$d/stdout.$mode")
    [ "$got" = "$v" ] || bad="$bad $k=$got(want $v)"
  done
  if [ -z "$bad" ]; then echo "$mode: PASS"; else echo "$mode: FAIL$bad $(grep -m1 -E 'FATAL|fault|ryfog' "$d/stderr.$mode" | cut -c1-160)"; fail=1; fi
}
M0=GFX_DEFERRED_COMPUTE,TEST_NO_INDOOR,TEST_NO_WAVE,TEST_CUSTOM,TEST_CUSTOM_SW,TEST_PORTAL,TEST_FOG_ONLY
REF=GFX_DEFERRED_COMPUTE,TEST_NO_INDOOR,TEST_CUSTOM,TEST_CELLS,TEST_PORTAL,TEST_CLOUD_PASS
NONE=TEST_NO_INDOOR,GFX_DEFERRED_COMPUTE,TEST_FOG_ONLY
off=(job1=$M0 job2=$M0 job3=$REF job4=$NONE keys=$((0x11 + 0x12 + 0x13 + 0x14)) stolen=4 copied=0 freed=0 badfree=0 requests_ok=1)
check off "NPS5_RY_FOG_INJECT=0" "${off[@]}"
check log "NPS5_RY_FOG_INJECT_LOG=1" "${off[@]}"
[ "$(grep -c '^\[ryfog\] req .* before(' "$d/stderr.log")" = 4 ] && grep -q "key 0x11 cnt 7 cap 0x7 before(7): GFX_DEFERRED_COMPUTE@0x" "$d/stderr.log" && echo "log lines: PASS" || { echo "log lines: FAIL"; fail=1; }
a() { sed -n "s/^addr_$1=//p" "$d/stdout.off"; }
RULE="-TEST_NO_WAVE,-TEST_CUSTOM_SW,-TEST_CUSTOM,-TEST_CELLS,-TEST_PORTAL,+TEST_CUSTOM@$(a cust),+TEST_CELLS@$(a cells),+TEST_PORTAL@$(a portal),@GFX_DEFERRED_COMPUTE"
NEW=GFX_DEFERRED_COMPUTE,TEST_NO_INDOOR,TEST_CUSTOM,TEST_CELLS,TEST_PORTAL,TEST_FOG_ONLY
NEW4=TEST_NO_INDOOR,GFX_DEFERRED_COMPUTE,TEST_CUSTOM,TEST_CELLS,TEST_PORTAL,TEST_FOG_ONLY
on=(job1=$NEW job2=$NEW job3=$REF job4=$NEW4 keys=$((0x11 + 0x12 + 0x13 + 0x14)) stolen=1 copied=3 freed=3 badfree=0 requests_ok=1)
check on "NPS5_RY_FOG_INJECT=$RULE NPS5_RY_FOG_INJECT_LOG=1" "${on[@]}"
[ "$(grep -c '^\[ryfog\] req .* after(' "$d/stderr.on")" = 3 ] && echo "after lines: PASS" || { echo "after lines: FAIL"; fail=1; }
# the same rule from a file (NPS5_RY_FOG_INJECT=1 + NPS5_RY_FOG_DEFINES), one item per line with a comment
printf '# test rule\n%s\n' "$(echo "$RULE" | tr ',' '\n')" > "$B/rule.txt"
check file "NPS5_RY_FOG_INJECT=1 NPS5_RY_FOG_DEFINES=$B/rule.txt" "${on[@]}"
# a block address that does not hold its name: the rule is refused as a whole, every request untouched
BAD="-TEST_CUSTOM_SW,+TEST_CUSTOM@$(a cells)"
check refused "NPS5_RY_FOG_INJECT=$BAD" "${off[@]}"
grep -q "^\[ryfog\] rule refused: block name TEST_CUSTOM" "$d/stderr.refused" && echo "refusal line: PASS" || { echo "refusal line: FAIL"; fail=1; }
exit $fail
