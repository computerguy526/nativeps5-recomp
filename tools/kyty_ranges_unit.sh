#!/bin/bash
# Host test of the Kyty bridge range table, NPS5_KYTY_RANGES_FAST=1 against the linear code (tests/kyty_ranges/kyty_ranges_unit.c).
set -eu
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
T="$(mktemp -d)"; trap 'rm -rf "$T"' EXIT
clang -O2 -Wall -Wextra -Werror "$ROOT/tests/kyty_ranges/kyty_ranges_unit.c" -o "$T/kr" && "$T/kr"
clang -O1 -g -fsanitize=address,undefined -Wall "$ROOT/tests/kyty_ranges/kyty_ranges_unit.c" -o "$T/kr_asan" && "$T/kr_asan" > "$T/asan.out" && tail -1 "$T/asan.out"
