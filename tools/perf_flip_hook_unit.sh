#!/bin/bash
# Host test of the guest-flip hook used by the stall watchdog on the AnyPS5/Kyty renderers (tests/perf/perf_flip_hook_unit.c).
# Builds a negative-control binary too: with the hook call removed from nps5_perf.c the test must fail.
set -eu
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
R="$ROOT/pkg/runtime"
T="$(mktemp -d)"; trap 'rm -rf "$T"' EXIT
CF=(-O1 -g -Wall -Wno-unused-function -Wno-unused-variable -I"$R/core")
clang "${CF[@]}" "$ROOT/tests/perf/perf_flip_hook_unit.c" "$R/core/nps5_perf.c" -lpthread -Wl,-undefined,dynamic_lookup -o "$T/flip_hook"
env -u NPS5_NO_PERF -u NPS5_PERF "$T/flip_hook"
# Negative control: the same test against nps5_perf.c without the hook call must report a failure.
sed 's/if (hook) hook();/(void)hook;/' "$R/core/nps5_perf.c" > "$T/nps5_perf_nohook.c"
grep -q '(void)hook;' "$T/nps5_perf_nohook.c" || { echo "negative control: hook call not found in nps5_perf.c"; exit 1; }
clang "${CF[@]}" "$ROOT/tests/perf/perf_flip_hook_unit.c" "$T/nps5_perf_nohook.c" -lpthread -Wl,-undefined,dynamic_lookup -o "$T/flip_hook_neg"
if env -u NPS5_NO_PERF -u NPS5_PERF "$T/flip_hook_neg" > "$T/neg.out" 2>&1; then echo "negative control PASSED (should fail)"; cat "$T/neg.out"; exit 1; fi
echo "perf_flip_hook negative control: fails as it should ($(grep -c FAIL "$T/neg.out") check)"
