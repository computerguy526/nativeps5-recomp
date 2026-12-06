#!/bin/bash
# Build and run tests/hlesys/audio_pacing_unit.c: AudioOut2 push pacing (NPS5_AO2_PUSH_ROOM) against a model of the
# title's sound engine (push thread + render thread woken only by the push or by a game frame), and the NPS5_AUDIO_STATS
# counters (late grains, inserted silence, clicks, boundary steps, clipping, dropouts, the A/V line). Headless clock
# device / no device only: nothing is played. Native arm64; no guest code runs. ~12 s (each case runs 1-2 s of audio).
set -eu
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
R="$ROOT/pkg/runtime"
OUT="${TMPDIR:-/tmp}/audio_pacing_unit.$$"
INC="-I$R/core -I$R/kernel/syscalls -I$R/kernel/threading -I$R/kernel/sync -I$R/kernel/memory -I$R/modules/libSceAudioOut"
clang -O1 -g -Wall -Wno-unused-function $INC "$ROOT/tests/hlesys/audio_pacing_unit.c" \
  "$R/modules/libSceAudioOut/ps4_audioout.c" "$R/modules/libSceAudioOut/nps5_audioout2.c" \
  "$R/modules/libSceAudioOut/nps5_haptics.c" "$R/modules/libSceAudioOut/nps5_audio_capture.c" \
  -framework AudioToolbox -framework CoreFoundation -o "$OUT"
"$OUT"; rc=$?; rm -f "$OUT"; rm -rf "$OUT.dSYM"; exit $rc
