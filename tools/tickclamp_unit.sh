#!/bin/bash
# Host test of the [tickclamp] / [gametime] logic (tests/tickclamp/tickclamp_unit.c).
set -eu
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
T="$(mktemp -d)"; trap 'rm -rf "$T"' EXIT
clang -O1 -Wall -Wextra "$ROOT/tests/tickclamp/tickclamp_unit.c" -lm -o "$T/tc" && "$T/tc"
