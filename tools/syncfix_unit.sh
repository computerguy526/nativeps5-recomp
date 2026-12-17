#!/bin/bash
# Host tests of the guest sync changes (syncfix), CPU only (about 15 s):
#   tests/threading/usem_unit.c     the wait-on-address semaphore (core/nps5_usem.h), plus its negative control: the
#                                   same test built with the sleep not tied to the value must report lost wake-ups
#   tests/threading/syncfix_unit.c  guest semaphores in every mode (NPS5_SYNC_USEM, NPS5_SEM_SPIN_US), destroy / delete
#                                   with threads still waiting, the thread-priority map, the NPS5_SYNC_STATS counters
#   tools/ksema_unit.sh             kernel semaphore wake policy + the yield back-off (unchanged tests)
set -eu
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
R="$ROOT/pkg/runtime"
T="$(mktemp -d)"; trap 'rm -rf "$T"' EXIT
INC=$(find "$R/core" "$R/kernel" "$R/modules" -type d | sed 's/^/-I/' | tr '\n' ' ')
clang -O1 -std=gnu11 -Wall -I"$R/core" "$ROOT/tests/threading/usem_unit.c" -o "$T/usem"
"$T/usem"
clang -O1 -std=gnu11 -Wall -DNPS5_USEM_TEST_LOST_WAKE -I"$R/core" "$ROOT/tests/threading/usem_unit.c" -o "$T/usem_neg"
set +e; "$T/usem_neg"; rc=$?; set -e
[ "$rc" = 3 ] || { echo "usem negative control: expected exit 3 (lost wake-ups detected), got $rc"; exit 1; }
# shellcheck disable=SC2086
clang -O1 -std=gnu11 -Wall -Wextra -Wno-unused-parameter -Wno-unused-function -Wno-sign-compare $INC \
  "$ROOT/tests/threading/syncfix_unit.c" "$R/kernel/sync/ps4_semaphore.c" "$R/core/nps5_syncstat.c" \
  -lpthread -o "$T/syncfix"
"$T/syncfix"
bash "$ROOT/tools/ksema_unit.sh"
