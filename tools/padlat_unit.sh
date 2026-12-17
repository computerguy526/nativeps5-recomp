#!/bin/bash
# Host test of NPS5_PAD_LAT (tests/padlat/padlat_unit.c); listed in .nps5-check-tests since b5a418ba, added rc-review 12-15.
set -eu
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
T="$(mktemp -d)"; trap 'rm -rf "$T"' EXIT
clang -O1 -Wall "$ROOT/tests/padlat/padlat_unit.c" -o "$T/padlat" && "$T/padlat"
