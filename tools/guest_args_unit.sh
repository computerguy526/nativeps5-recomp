#!/bin/bash
# Host test of the guest argv block with NPS5_GUEST_ARGS (tests/guestargs/guest_args_unit.c, pkg/runtime/core/nps5_guest_args.h).
set -eu
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
T="$(mktemp -d)"; trap 'rm -rf "$T"' EXIT
clang -O1 -g -Wall -Werror -fsanitize=address,undefined -I "$ROOT/pkg/runtime/core" "$ROOT/tests/guestargs/guest_args_unit.c" -o "$T/ga" && "$T/ga"
