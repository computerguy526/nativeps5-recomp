// SPDX-License-Identifier: GPL-2.0-or-later
// Private to nps5_rscale.c. Uses nps5_patches.h and nps5_rscale_logic.h.
#pragma once

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
    const char *key;
    int index, launch;
    char *table;
} Nps5PatchLevels;

// Encode bits as the two forced modes so scene matching, including wildcard
// precedence, stays with nps5_rs_table. No allocation on the file-open path.
static char *patch_levels_table(const char *rules) {
    size_t len = strlen(rules);
    if (!len || len > (size_t)-1 / 2) return NULL;
    char *table = (char *)malloc(2 * len + 1); // each "x=0" grows by two
    if (!table) return NULL;
    char *out = table;
    const char *wildcard = NULL;
    for (const char *p = rules;;) {
        size_t n = strcspn(p, "=,;:");
        if (!n || p[n] != '=' || (p[n + 1] != '0' && p[n + 1] != '1')) break;
        char sep = p[n + 2];
        if (sep && sep != ',' && sep != ';') break;
        const char *value = p[n + 1] == '1' ? "=540" : "=720";
        // Render tables conventionally put the fallback last, even for "*=1,x=0".
        if (n == 1 && *p == '*') {
            if (wildcard) break;
            wildcard = value;
        } else {
            if (out != table) *out++ = ',';
            memcpy(out, p, n);
            out += n;
            memcpy(out, value, 4);
            out += 4;
        }
        if (!sep) {
            if (wildcard) {
                if (out != table) *out++ = ',';
                *out++ = '*';
                memcpy(out, wildcard, 4);
                out += 4;
            }
            *out = 0;
            if (nps5_rs_table(table, "", 0) != -2) return table;
            break;
        }
        p += n + 3;
    }
    free(table);
    return NULL;
}

// Called once after settings resolution, before any guest level or live key.
// Keep the descriptor key and translated table for the lifetime of the title.
static Nps5PatchLevels g_patch_levels;

static void patch_levels_open(const char *scene) {
    const Nps5PatchLevels *cfg = &g_patch_levels;
    int mode = nps5_rs_table(cfg->table, scene, cfg->launch ? NPS5_RS_FORCE_LOW : NPS5_RS_FORCE_HIGH);
    int want = mode == NPS5_RS_FORCE_LOW;
    int current = nps5_patches_get(cfg->index); // includes intervening Shift+6 presses
    if (current == want || (current != 0 && current != 1)) return;
    if (nps5_patches_live_set(cfg->index, want) == want)
        fprintf(stderr, "[patch-levels] %s -> %d (level %s)\n", cfg->key, want, scene);
}

static void patch_levels_start(const char *word) {
    if (!word || !*word) return;
    const char *colon = strchr(word, ':');
    if (!colon || colon == word) return;
    size_t len = (size_t)(colon - word);
    for (int i = 0; i < nps5_patches_count(); i++) {
        const Nps5PatchDesc *d = nps5_patches_desc(i);
        if (!d || !d->key || strlen(d->key) != len || memcmp(word, d->key, len)) continue;
        int launch = nps5_patches_get(i);
        if (launch != 0 && launch != 1) return;
        char *table = patch_levels_table(colon + 1);
        if (!table) return;
        g_patch_levels.key = d->key;
        g_patch_levels.index = i;
        g_patch_levels.launch = launch;
        g_patch_levels.table = table;
        nps5_vfs_set_scene_hook(patch_levels_open);
        return;
    }
}
