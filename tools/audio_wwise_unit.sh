#!/bin/bash
# Build and run tests/hlesys/audio_wwise_unit.c: the AudioOut2 pacing regression suite for Wwise-style sound engines
# (NPS5_AO2_PUSH_ROOM) and the NPS5_AUDIO_STATS counters, plus the switch-off identity check against a golden recorded
# with the code before the switch existed (tests/hlesys/golden/ao2_switch_off.txt, scenario ao2_identity_scenario.c).
# Synthetic data only; headless clock / no device; nothing is played. Cases run in child processes, AWU_JOBS at a time
# (default 6). Args: an optional substring filter for the case names. AWU_VERBOSE=1 prints every case's measurements.
set -eu
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
R="$ROOT/pkg/runtime"
T="$(mktemp -d "${TMPDIR:-/tmp}/audio_wwise_unit.XXXXXX")"; trap 'rm -rf "$T"' EXIT
INC="-I$R/core -I$R/kernel/syscalls -I$R/kernel/threading -I$R/kernel/sync -I$R/kernel/memory -I$R/modules/libSceAudioOut"
SRC="$R/modules/libSceAudioOut/ps4_audioout.c $R/modules/libSceAudioOut/nps5_audioout2.c $R/modules/libSceAudioOut/nps5_haptics.c $R/modules/libSceAudioOut/nps5_audio_capture.c"
FW="-framework AudioToolbox -framework CoreFoundation"
# 1. switch-off identity: the scenario's transcript (call results, queue levels at quiet points, hash of the pushed PCM)
#    must equal the golden recorded with the pre-switch code, with the switches unset, =0, and with only the stats on.
clang -O1 -g -Wall -Wno-unused-function $INC "$ROOT/tests/hlesys/ao2_identity_scenario.c" $SRC $FW -o "$T/scen"
G="$ROOT/tests/hlesys/golden/ao2_switch_off.txt"
idfail=0
for envset in "" "NPS5_AO2_PUSH_ROOM=0" "NPS5_AUDIO_STATS=1 NPS5_AUDIO_STATS_MS=600000" "NPS5_AO2_QOS=0 NPS5_AUDIO_STATS=0"; do
  mkdir -p "$T/cap"; rm -rf "$T/cap"/*
  env $envset NPS5_AUDIO_NULL=1 NPS5_AUDIO_CAPTURE="$T/cap" "$T/scen" > "$T/id.txt" 2>/dev/null
  if diff -u "$G" "$T/id.txt" > "$T/id.diff"; then echo "ok   identity: switch off ($envset) = pre-switch golden"
  else echo "FAIL identity: switch off ($envset) differs from the pre-switch golden"; cat "$T/id.diff"; idfail=1; fi
done
# with the switch on the transcript must differ exactly where the push/queue-level rules changed: the queue levels after
# advances/pushes, and the non-blocking push after the fill is accepted (a free slot is reported), so the capture holds
# exactly one grain (1024 stereo float frames = 8192 bytes) more
rm -rf "$T/cap"/*; NPS5_AO2_PUSH_ROOM=1 NPS5_AUDIO_NULL=1 NPS5_AUDIO_CAPTURE="$T/cap" "$T/scen" > "$T/on.txt" 2>/dev/null
gb=$(sed -n 's/^capture port1 bytes=\([0-9]*\).*/\1/p' "$G"); ob=$(sed -n 's/^capture port1 bytes=\([0-9]*\).*/\1/p' "$T/on.txt")
if ! diff -q "$G" "$T/on.txt" >/dev/null && diff <(grep -v '^qlevel\|^push4\|^capture' "$G") <(grep -v '^qlevel\|^push4\|^capture' "$T/on.txt") >/dev/null \
   && [ "$ob" = $((gb + 8192)) ] && grep -q '^qlevel nonblocking-push-after-fill rc=0x0$' "$T/on.txt"; then
  echo "ok   identity: switch on changes only the queue-level / push-return lines (+1 accepted grain)"
else echo "FAIL identity: switch on transcript"; diff -u "$G" "$T/on.txt" || true; idfail=1; fi
# 2. the suite
clang -O1 -g -Wall -Wno-unused-function $INC "$ROOT/tests/hlesys/audio_wwise_unit.c" $SRC $FW -o "$T/awu"
rc=0; TMPDIR="$T" "$T/awu" "$@" || rc=$?
[ $idfail = 0 ] && [ $rc = 0 ]
