#!/bin/bash
# Host test of the tier-1 translator/manifest path overrides (pkg/runtime/core/nps5_tier1_paths.h, tests/tier1_paths), plus a source
# check that every translator spawn in nps5_tier1.c goes through the override (no raw baked path left at a spawn site).
set -eu
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
T="$(mktemp -d)"; trap 'rm -rf "$T"' EXIT
clang -std=c11 -O1 -g -fsanitize=address,undefined -I "$ROOT/pkg/runtime/core" "$ROOT/tests/tier1_paths/tier1_paths_unit.c" -o "$T/t" && "$T/t"
C="$ROOT/pkg/runtime/core/nps5_tier1.c"
n=$(grep -c 'posix_spawn([^,]*, T1_TRANSLATOR,' "$C"); [ "$n" -eq 2 ] || { echo "FAIL: expected 2 spawns through T1_TRANSLATOR, found $n"; exit 1; }
if grep -n '(char \*)nps5_tier1_\(translator\|manifest\)\|posix_spawn([^,]*, nps5_tier1_translator' "$C"; then echo "FAIL: a spawn site uses the baked path directly"; exit 1; fi
echo "tier1_paths: spawn sites OK"
