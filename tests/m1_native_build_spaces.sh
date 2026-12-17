#!/bin/bash
# tools/m1_native_build.sh with a blank and a non-ASCII character in the repo/scratch path and in a -I path:
#  1. compile + link succeed and the program sees the quoted -D values ($$ -> $, quoted blank kept)
#  2. a broken source fails the build loudly (exit 5, first error shown), it is not silently SKIPped
#  3. (optional, OLD_SCRIPT=<path to an older m1_native_build.sh>) blank-free paths give the same GKEY as that script
# usage: bash tests/m1_native_build_spaces.sh      (needs clang)
set -u
SCRIPT="$(cd "$(dirname "$0")/.." && pwd)/tools/m1_native_build.sh"
ROOT="$(mktemp -d)/m5 review ü"; mkdir -p "$ROOT"
trap 'rm -rf "$(dirname "$ROOT")"' EXIT
fail=0; ck() { if [ "$2" = ok ]; then echo "ok   $1"; else echo "FAIL $1"; fail=1; fi; }

mkrepo() { # $1 = repo dir: script copy + fake submodules
  mkdir -p "$1/tools" "$1/3rdparty/minimp3" "$1/3rdparty/libatrac9/C/src"
  cp "${2:-$SCRIPT}" "$1/tools/m1_native_build.sh"; chmod +x "$1/tools/m1_native_build.sh"
  : > "$1/3rdparty/minimp3/minimp3.h"
  echo 'int at9_fake(void);' > "$1/3rdparty/libatrac9/C/src/libatrac9.h"
  echo 'int at9_fake(void){return 9;}' > "$1/3rdparty/libatrac9/C/src/fake.c"
}
mkout() { # $1 = out dir, $2 = dir with the header (may hold a blank)
  mkdir -p "$1" "$2"
  echo '#define HDR_VALUE 42' > "$2/hdr.h"
  cat > "$1/a.c" <<'C'
#include <stdio.h>
#include <string.h>
#include "hdr.h"
int helper(void);
int main(void) {
  if (strcmp(NAME, "a b") || strcmp(LIT, "a$b") || HDR_VALUE != 42 || helper() != 7) { puts("BAD"); return 1; }
  puts("GOOD"); return 0;
}
C
  echo 'int helper(void){return 7;}' > "$1/b.c"
  {
    printf "cflags = -O0 -DNAME='\"a b\"' -DLIT='\"a\$\$b\"' -I'%s'\n" "$2"
    echo "ldflags = -O0"
  } > "$1/build.ninja"
}

# 1. blanks + non-ASCII everywhere
mkrepo "$ROOT/my repo"; mkout "$ROOT/scratch dir/out" "$ROOT/inc dir"
"$ROOT/my repo/tools/m1_native_build.sh" "$ROOT/scratch dir/out" "$ROOT/scratch dir/bin" > "$ROOT/log1" 2>&1; rc=$?
[ $rc = 0 ] && [ "$("$ROOT/scratch dir/bin")" = GOOD ] && ck "blank + non-ASCII paths: compile, link, flags intact" ok || { ck "blank + non-ASCII paths (rc=$rc)" bad; cat "$ROOT/log1"; }

# 2. a broken source fails loudly
echo 'this is not C' > "$ROOT/scratch dir/out/c.c"
"$ROOT/my repo/tools/m1_native_build.sh" "$ROOT/scratch dir/out" "$ROOT/scratch dir/bin2" > "$ROOT/log2" 2>&1; rc=$?
[ $rc != 0 ] && grep -q 'FATAL.*c\.c' "$ROOT/log2" && ck "broken source: non-zero exit, first error named (rc=$rc)" ok || { ck "broken source must fail loudly (rc=$rc)" bad; cat "$ROOT/log2"; }

# 2b. a source removed from the set (upgrade in place): its old object is deleted, not linked again
rm -f "$ROOT/scratch dir/out/c.c" "$ROOT/scratch dir/out/c.o.err"
echo 'int stale_only_here(void){return 1;}' > "$ROOT/scratch dir/out/d.c"
"$ROOT/my repo/tools/m1_native_build.sh" "$ROOT/scratch dir/out" "$ROOT/scratch dir/bin3" > "$ROOT/log3" 2>&1
nm "$ROOT/scratch dir/bin3" 2>/dev/null | grep -q stale_only_here && [ -f "$ROOT/scratch dir/out/d.o" ] && have=1 || have=0
rm -f "$ROOT/scratch dir/out/d.c"
"$ROOT/my repo/tools/m1_native_build.sh" "$ROOT/scratch dir/out" "$ROOT/scratch dir/bin4" > "$ROOT/log4" 2>&1; rc=$?
[ $have = 1 ] && [ $rc = 0 ] && [ ! -e "$ROOT/scratch dir/out/d.o" ] && ! nm "$ROOT/scratch dir/bin4" | grep -q stale_only_here && grep -q "removed 1 object" "$ROOT/log4" \
  && ck "removed source: its object is deleted and not linked" ok || { ck "removed source must not be linked (have=$have rc=$rc)" bad; cat "$ROOT/log4"; }

# 3. GKEY unchanged for blank-free paths versus an older script
if [ -n "${OLD_SCRIPT:-}" ]; then
  B="$(dirname "$ROOT")/plain"; mkrepo "$B/new"; mkrepo "$B/old" "$OLD_SCRIPT"
  # same repo path for both, so the key is comparable: run each in turn at the same location
  mkdir -p "$B/r"; for v in old new; do
    rm -rf "$B/r/tools" "$B/r/3rdparty" "$B/o"; cp -R "$B/$v/tools" "$B/$v/3rdparty" "$B/r/"; mkout "$B/o" "$B/inc"
    "$B/r/tools/m1_native_build.sh" "$B/o" "$B/bin" > /dev/null 2>&1; cp "$B/o/.nps5_gkey" "$B/key.$v"
  done
  [ -s "$B/key.new" ] && cmp -s "$B/key.old" "$B/key.new" && ck "GKEY identical to old script ($(cat "$B/key.new"))" ok || ck "GKEY differs from old script" bad
fi
exit $fail
