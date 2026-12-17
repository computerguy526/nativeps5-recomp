#!/bin/bash
# Link-level regression test: no strong symbol may be defined by two runtime sources. `nps5 build` compiles every file of pkg/runtime
# (a file that does not compile is skipped, e.g. libSceGnmDriver without the gcn recompiler headers) and links them all, so a symbol
# defined in two modules fails the LINK of a user build only on machines where both compile (12-14: ps4_gnm_notify_cpu_write in
# nps5_kyty.c and ps4_gnm_draw.mm). This compiles each runtime source the way the build does, once with -DNPS5_HAVE_ANYPS5_AGC=1 (the
# Kyty back end, what every title uses) and once without, and fails on a duplicate strong definition inside either set.
# Sources that do not compile here are listed and skipped. DUPSYM_JOBS=<n> (default 4). The self-test at the end proves the checker sees a duplicate.
set -u
ROOT="$(cd "$(dirname "$0")/.." && pwd)"; R="$ROOT/pkg/runtime"; JOBS="${DUPSYM_JOBS:-4}"
T="$(mktemp -d "${TMPDIR:-/tmp}/dupsym.XXXXXX")"; trap 'rm -rf "$T"' EXIT
INC=(); while IFS= read -r d; do INC+=("-I$d"); done < <(find "$R" -type d)
for d in "$ROOT/3rdparty/gcn-recompiler/include" "$ROOT/3rdparty/libatrac9/C/src" "$ROOT/3rdparty/minimp3" "$ROOT/3rdparty/spirv-cross" \
         /opt/homebrew/opt/freetype/include/freetype2 /opt/homebrew/opt/libpng/include/libpng16 /opt/homebrew/include; do [ -d "$d" ] && INC+=("-I$d"); done
FF=$(ls -d /opt/homebrew/Cellar/ffmpeg/*/include 2>/dev/null | tail -1); [ -n "$FF" ] && INC+=("-I$FF")
compile_one() {   # $1 = define flag set name, $2 = source
  local set="$1" src="$2" rel o drv def=""
  [ "$set" = agc ] && def="-DNPS5_HAVE_ANYPS5_AGC=1"
  rel="${src#$R/}"; o="$T/$set/$(echo "$rel" | tr '/' '_').o"
  case "$src" in *.mm) drv="-x objective-c++ -std=gnu++20 -fobjc-arc";; *.m) drv="-x objective-c -fobjc-arc";; *.cpp) drv="-x c++ -std=gnu++20";; *) drv="-x c";; esac
  if clang -target arm64-apple-darwin -mcpu=apple-m1 -c -O0 -w -DRECOMP_ARM64_ASM=1 $def $drv "${INC[@]}" "$src" -o "$o" 2>/dev/null; then :; else echo "$rel" >> "$T/$set.skipped"; rm -f "$o"; fi
}
rc=0
for set in agc noagc; do
  mkdir -p "$T/$set"; : > "$T/$set.skipped"
  find "$R" \( -name '*.c' -o -name '*.m' -o -name '*.mm' -o -name '*.cpp' \) ! -name '._*' | sort > "$T/$set.list"
  # (a plain loop with background jobs: bash cannot export an associative array to xargs)
  n=0
  while IFS= read -r src; do
    ( compile_one "$set" "$src" ) &
    n=$((n+1)); [ $((n % JOBS)) -eq 0 ] && wait
  done < "$T/$set.list"; wait
  nm -m -gU "$T/$set"/*.o 2>/dev/null | awk '/\.o:$/{f=$0; next} /^[0-9a-f]+ \(__[A-Z]+,__[a-z_]+\) external /{print $NF"\t"f}' > "$T/$set.syms"   # strong globals only (not weak / private extern / common block helpers)
  dups=$(cut -f1 "$T/$set.syms" | sort | uniq -d)
  echo "set $set: $(ls "$T/$set"/*.o 2>/dev/null | wc -l | tr -d ' ') objects, $(wc -l < "$T/$set.skipped" | tr -d ' ') skipped"
  if [ -n "$dups" ]; then rc=1; for s in $dups; do echo "FAIL set $set: duplicate strong symbol $s defined in:"; grep -F "$s	" "$T/$set.syms" | cut -f2 | sed 's/^/    /'; done; fi
done
# self-test: two objects defining one symbol must be reported
mkdir -p "$T/self"; echo 'int dupsym_probe(void){return 1;}' > "$T/a.c"; cp "$T/a.c" "$T/b.c"
clang -c "$T/a.c" -o "$T/self/a.o"; clang -c "$T/b.c" -o "$T/self/b.o"
[ "$(nm -m -gU "$T"/self/*.o | awk '/\) external /{print $NF}' | sort | uniq -d)" = "_dupsym_probe" ] || { echo "FAIL self-test"; rc=1; }
[ $rc -eq 0 ] && echo "OK: no duplicate runtime symbols"; exit $rc
