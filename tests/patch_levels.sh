#!/bin/sh
# Exercise the actual VFS scene tracker without the rest of the guest kernel.
set -eu
# KYTY_SRC may be relative to where the script was started: make it absolute before the cd.
if [ -n "${KYTY_SRC:-}" ] && [ -d "$KYTY_SRC" ]; then KYTY_SRC=$(cd "$KYTY_SRC" && pwd); fi
cd "$(dirname "$0")"
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
core=../pkg/runtime/core
cat >"$tmp/test.c" <<'C'
#include <assert.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>
static int nps5_scene_tag_skipped(const char *s, const char *prefix) {
    return !strncmp(s, prefix, strlen(prefix));
}
C
sed -n '/^#define LVL_MAX /,/^int ps4_vfs_note_level_path(/p' ../pkg/runtime/kernel/vfs/ps4_vfs.c >>"$tmp/test.c"
cat >>"$tmp/test.c" <<'C'
static void lp_phase(const char *name, double t) { (void)name; (void)t; }
#if __has_include("nps5_rscale_logic.h")
#include "nps5_rscale_logic.h"
#else
// Partial source fixture. Check the encoding passed to the absent render matcher.
enum { NPS5_RS_FORCE_LOW = 3, NPS5_RS_FORCE_HIGH = 4 };
static int nps5_rs_table(const char *s, const char *scene, int fallback) {
    while (*s) {
        const char *eq = strchr(s, '=');
        assert(eq);
        int mode = !strncmp(eq+1, "540", 3) ? NPS5_RS_FORCE_LOW : NPS5_RS_FORCE_HIGH;
        assert(mode == NPS5_RS_FORCE_LOW || !strncmp(eq+1, "720", 3));
        size_t n = (size_t)(eq-s);
        if (n == 1 && *s == '*') fallback = mode;
        if (strlen(scene) == n && !memcmp(s, scene, n)) return mode;
        if (!eq[4]) break;
        assert(eq[4] == ',');
        s = eq+5;
    }
    return fallback;
}
#endif
typedef struct { const char *key; } Nps5PatchDesc;
static int flag, reads, writes, refuse;
static int nps5_patches_count(void) { return 2; }
static const Nps5PatchDesc *nps5_patches_desc(int i) {
    static const Nps5PatchDesc desc[] = {{"other"}, {"gi_probes"}};
    return &desc[i];
}
int nps5_patches_get(int i) { assert(i == 1); reads++; return flag; }
int nps5_patches_live_set(int i, int v) {
    assert(i == 1);
    if (refuse) return -1;
    writes++;
    return flag = v;
}
#include "nps5_patch_levels.h"
void press(void);
#define OPEN(name) ps4_vfs_note_scene_path("/app0/LEVELS/" name "/asset")
int main(void) {
    flag = 1;
    patch_levels_start(NULL);
    patch_levels_start("");
    OPEN("boot");
    assert(!reads && !writes && flag && !g_scene_hook);
    const char *bad[] = {":*=0","missing:*=0","gi:*=0","gi_probes","gi_probes:",
        "gi_probes:=0","gi_probes:x=2","gi_probes:x=01","gi_probes:*=0,bad",
        "gi_probes:*=0,*=1","gi_probes:x=0,","gi_probes:x=1;;y=0","gi_probes:x=1:y=0"};
    for (size_t i=0; i<sizeof bad/sizeof *bad; i++) {
        patch_levels_start(bad[i]);
        assert(!g_scene_hook && !writes && flag);
    }
    patch_levels_start("gi_probes:*=1,underwater_aerial_garden=0;enemy_gorilla=0");
    assert(g_scene_hook && !writes);
    OPEN("Underwater_Aerial_Garden");
    assert(!flag && writes == 1);
    press();
    OPEN("underwater_aerial_garden");
    OPEN("ui_menu");
    assert(flag && writes == 2);
    OPEN("enemy_gorilla");
    assert(!flag && writes == 3);
    OPEN("enemy_gorilla_extra");
    assert(flag && writes == 4);
    OPEN("underwater_aerial_garden");
    assert(!flag && writes == 5);
    OPEN("enemy_gorilla");
    assert(!flag && writes == 5);
    refuse = 1;
    OPEN("booster_construction");
    assert(!flag && writes == 5);
    refuse = 0;
    free(g_patch_levels.table);
    ps4_vfs_scene_reset();
    patch_levels_start("gi_probes:a=1");
    press(); // before first scene, launch fallback must still be zero
    OPEN("b");
    assert(!flag);
    OPEN("a");
    assert(flag);
    OPEN("b");
    assert(!flag);
    free(g_patch_levels.table);
}
C
cat >"$tmp/key.cpp" <<'CPP'
#include "patchLiveKey.h"
#include <cassert>
extern "C" int nps5_patches_get(int);
extern "C" int nps5_patches_live_set(int, int);
extern "C" void press() {
    using namespace Libs::Graphics::PatchLive;
    Controller ctl;
    ctl.Init(ParseConfig("gi_probes", "GI", "1"), [](const char*) { return 1; }, nps5_patches_get);
#ifdef PLK_TEX_REUSE_ARG // RC Kyty (e33946ff3): the second argument is NPS5_PSM_TEX_COMPARE_NONDEPTH; false = refused as before
    ctl.SetRefuseOn(RefusedOnMetal("gi_probes", false));
#else
    ctl.SetRefuseOn(RefusedOnMetal("gi_probes"));
#endif
    assert(ctl.FeatureOn());
    assert(ctl.OnKey(true, nps5_patches_live_set).changed);
    assert(!ctl.FeatureOn());
}
CPP
cc -std=c11 -Wall -Wextra -Werror -I"$core" -c "$tmp/test.c" -o "$tmp/test.o"
# The Shift+6 half uses Kyty's live-key controller (patchLiveKey.h). KYTY_SRC names a Kyty checkout; without one
# (clean clone, CI) a plain toggle through the same live-set entry stands in and the run says so.
kdir=
for k in ${KYTY_SRC:+"$KYTY_SRC"} ../../v2rc5-ux ../../psm-meshdissolve; do
    if [ -f "$k/src/graphics/host_gpu/renderer/patchLiveKey.h" ]; then kdir=$k/src/graphics/host_gpu/renderer; break; fi
done
if [ -n "$kdir" ]; then
    arg=; grep -q "RefusedOnMetal(std::string_view patch, bool" "$kdir/patchLiveKey.h" && arg=-DPLK_TEX_REUSE_ARG
    c++ -std=c++17 -Wall -Wextra -Werror $arg -I"$kdir" "$tmp/key.cpp" "$tmp/test.o" -pthread -o "$tmp/test"
else
    echo "patch levels: SKIP Kyty half (no patchLiveKey.h; set KYTY_SRC): key press is a plain live-set toggle"
    cat >"$tmp/key.c" <<'C'
#include <assert.h>
int nps5_patches_get(int);
int nps5_patches_live_set(int, int);
void press(void) {
    int on = nps5_patches_get(1);
    assert(on == 0 || on == 1);
    assert(nps5_patches_live_set(1, !on) == !on);
}
C
    cc -std=c11 -Wall -Wextra -Werror "$tmp/key.c" "$tmp/test.o" -pthread -o "$tmp/test"
fi
unset NPS5_NO_LEVEL_LOG NPS5_SCENE_OPEN_KEY NPS5_SCENE_TAG_SKIP
"$tmp/test" 2>"$tmp/log" || { cat "$tmp/log"; exit 1; }
grep '^\[patch-levels\]' "$tmp/log" >"$tmp/changes"
diff -u - "$tmp/changes" <<'LOG'
[patch-levels] gi_probes -> 0 (level underwater_aerial_garden)
[patch-levels] gi_probes -> 0 (level enemy_gorilla)
[patch-levels] gi_probes -> 1 (level enemy_gorilla_extra)
[patch-levels] gi_probes -> 0 (level underwater_aerial_garden)
[patch-levels] gi_probes -> 0 (level b)
[patch-levels] gi_probes -> 1 (level a)
[patch-levels] gi_probes -> 0 (level b)
LOG
echo "patch levels passed"
