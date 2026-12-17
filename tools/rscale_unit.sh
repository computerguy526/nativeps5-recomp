#!/bin/bash
# Host test of the render-scale controller logic incl. NPS5_RSCALE_BURST (tests/rscale/rscale_unit.c), rc-review 12-15.
set -eu
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
T="$(mktemp -d)"; trap 'rm -rf "$T"' EXIT
clang -std=c11 -O1 -g -fsanitize=address,undefined -I "$ROOT/pkg/runtime/core" "$ROOT/tests/rscale/rscale_unit.c" -o "$T/rscale" && "$T/rscale"
