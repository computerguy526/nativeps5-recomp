#!/bin/bash
# Host tests of the guest wait/yield policies, CPU only (about 5 s):
#   tests/threading/ksema_unit.c  kernel semaphore wakes: NPS5_SEMA_WAKE (targeted) vs broadcast, NPS5_SEMA_STATS
#   tests/threading/yield_unit.c  the adaptive yield back-off state machine (core/nps5_yield.h)
set -eu
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
R="$ROOT/pkg/runtime"
T="$(mktemp -d)"; trap 'rm -rf "$T"' EXIT
INC=$(find "$R/core" "$R/kernel" "$R/modules" -type d | sed 's/^/-I/' | tr '\n' ' ')
# shellcheck disable=SC2086
clang -O1 -std=gnu11 -Wall -Wextra -Wno-unused-parameter -Wno-unused-function -Wno-sign-compare $INC \
  "$ROOT/tests/threading/ksema_unit.c" "$R/kernel/sync/ps4_semaphore.c" "$R/core/nps5_syncstat.c" \
  -lpthread -o "$T/ksema"
"$T/ksema"
clang -O1 -std=gnu11 -Wall -I"$R/core" "$ROOT/tests/threading/yield_unit.c" -o "$T/yield"
"$T/yield"
