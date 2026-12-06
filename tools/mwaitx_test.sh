#!/bin/bash
# End-to-end test of -mwaitx-pause (pkg/disasm/mwaitx.go): tests/mwaitx/t_mwaitx.c (a MONITORX/MWAITX spin-wait) is
# translated without and with the flag (both with -allow-unsupported, as the title that needs it), built and run
# (tools/run_sandboxed.sh only). Without the flag the run must stop at the MONITORX (a trap, or the unresolved jump to it
# that a title hit in a run); with it the loop must wait 5 times and finish. Needs the payload SDK and clang.
#   tools/mwaitx_test.sh [--timeout SECS]
# Nothing but the arm64 output of this repo's translator is executed.
set -u
export NPS5_AUDIO_NULL="${NPS5_AUDIO_NULL:-1}"
ROOT="$(cd "$(dirname "$0")/.." && pwd)"; B="$ROOT/tests/ps5/build/mwaitx"; TMO=30
[ "${1:-}" = "--timeout" ] && TMO="$2"
SDK="${PS5_SDK_DIR:-${NPS5_ROOT:?set NPS5_ROOT (see BUILDING.md)}/testbed/bin/ps5-payload-sdk/extracted/ps5-payload-sdk}"
export PATH="/opt/homebrew/opt/llvm/bin:$PATH"
mkdir -p "$B"
BIN="${PS4RECOMP_BIN:-$B/ps4-recomp}"
[ -n "${PS4RECOMP_BIN:-}" ] || ( cd "$ROOT" && GOFLAGS=-mod=vendor go build -o "$BIN" ./cmd/ps4-recomp ) || { echo "translator build failed"; exit 2; }
elf="$B/t_mwaitx.elf"
"$SDK/bin/prospero-clang" -O1 -Wno-everything "$ROOT/tests/mwaitx/t_mwaitx.c" -o "$elf" 2> "$elf.log" || { echo "ELF build failed, see $elf.log"; exit 2; }
fail=0
for mode in off on; do
  d="$B/$mode"; rm -rf "$d"; mkdir -p "$d"
  flag=""; [ "$mode" = on ] && flag="-mwaitx-pause"
  "$BIN" -compile=false -allow-unsupported $flag -o "$d/out" "$elf" > "$d/translate.log" 2>&1 || { echo "$mode: TRANSLATE-FAIL ($(grep -m1 -iE 'error' "$d/translate.log" | cut -c1-200))"; fail=1; continue; }
  "$ROOT/tools/m1_native_build.sh" "$d/out" "$d/native" > "$d/build.log" 2>&1 || { echo "$mode: BUILD-FAIL ($(tail -1 "$d/build.log" | cut -c1-150))"; fail=1; continue; }
  ( cd "$d/out" && NPS5_WORKDIR="$B" NPS5_EXTRA_ENV="NPS5_MISS=fatal" "$ROOT/tools/run_sandboxed.sh" "$TMO" "$d/native" > "$d/stdout" 2> "$d/stderr" ); rc=$?
  if [ "$mode" = off ]; then
    # decoding ends at the MONITORX: the translation traps there (brk, Signal 5) or, when the next byte starts a block,
    # dispatches to it and finds no code ("Unresolved indirect jump/call", the title's case)
    if [ $rc -ne 0 ] && ! grep -q "result=DONE" "$d/stdout" && grep -q "Unresolved indirect jump/call\|FATAL: Signal 5" "$d/stderr" "$d/stdout"; then
      echo "off: PASS (stops at the MONITORX as expected: $(grep -m1 -h 'Unresolved indirect\|FATAL: Signal 5' "$d/stderr" "$d/stdout" | cut -c1-110))"
    else
      echo "off: FAIL (rc=$rc; expected the unresolved jump to the MONITORX)"; fail=1
    fi
  else
    if grep -qx "result=DONE" "$d/stdout" && grep -qx "waits=5" "$d/stdout" && grep -qx "counter=0" "$d/stdout" && grep -qx "kept=1" "$d/stdout"; then
      echo "on: PASS (waits=5, counter=0)"
    else
      echo "on: FAIL (rc=$rc: $(grep -E '^(waits|counter|kept)=' "$d/stdout" | tr '\n' ' ') $(grep -m1 -E 'FATAL|Unresolved' "$d/stderr" | cut -c1-120))"; fail=1
    fi
  fi
done
exit $fail
