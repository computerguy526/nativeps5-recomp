#!/bin/bash
# Host test of the controller-cheatturbo logic (tests/cheatturbo/cheatturbo_unit.c): no hardware, mock sinks.
set -eu
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
T="$(mktemp -d)"; trap 'rm -rf "$T"' EXIT
clang -O1 -Wall -Wextra "$ROOT/tests/cheatturbo/cheatturbo_unit.c" -o "$T/ct" && "$T/ct"
