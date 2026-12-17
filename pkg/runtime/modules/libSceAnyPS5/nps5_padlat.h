// SPDX-License-Identifier: GPL-2.0-or-later
//
// NPS5_PAD_LAT=1 (input-latency instrument, smoothfable 2026-12-14; off by default): one line per guest pad read whose
// returned state differs from the previous read on that handle (buttons; a stick axis by more than +-2; an analog trigger),
// with the process time and the reads since the last change, so the time from a pad change to the frame that shows it can
// be read off the logs. Pure decision logic (tests/padlat/padlat_unit.c); the caller formats and prints. At most
// NPS5_PADLAT_MAX_LINES lines a run.
#pragma once
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#define NPS5_PADLAT_HANDLES 8
#define NPS5_PADLAT_MAX_LINES 2000
typedef struct {
    uint32_t buttons;
    uint8_t lx, ly, rx, ry, l2, r2;
} Nps5PadState;
typedef struct {
    int on;
    uint32_t lines, changes;
    struct {
        int32_t handle;
        int used;
        Nps5PadState last;
        uint64_t reads_since, last_us;
    } h[NPS5_PADLAT_HANDLES];
} Nps5PadLat;

// NPS5_PAD_LAT text: unset / "" / "0" -> off, "1" -> on; anything else off.
static inline void nps5_padlat_init(Nps5PadLat *p, const char *text) {
    memset(p, 0, sizeof *p);
    p->on = text && !strcmp(text, "1");
}
// Raw state as scePadReadState / scePadRead write it (buttons u32 at 0, sticks lx ly rx ry at 4..7, l2 r2 at 8, 9).
static inline Nps5PadState nps5_padlat_decode(const uint8_t *d) {
    Nps5PadState s;
    memcpy(&s.buttons, d, 4);
    s.lx = d[4];
    s.ly = d[5];
    s.rx = d[6];
    s.ry = d[7];
    s.l2 = d[8];
    s.r2 = d[9];
    return s;
}
static inline int nps5_padlat_axis(uint8_t a, uint8_t b) { return abs((int)a - (int)b) > 2; }
static inline int nps5_padlat_differs(const Nps5PadState *a, const Nps5PadState *b) {
    return a->buttons != b->buttons || nps5_padlat_axis(a->lx, b->lx) || nps5_padlat_axis(a->ly, b->ly) ||
           nps5_padlat_axis(a->rx, b->rx) || nps5_padlat_axis(a->ry, b->ry) || a->l2 != b->l2 || a->r2 != b->r2;
}
// One guest read on `handle` at process time now_us returning s. Returns 1 when a line is due: *reads_out = reads since the
// last change (this one included), *last_us_out = the previous read's time, *n_out = the change number. The first read on a
// handle is the reference (no line). Not thread-safe by itself: the caller serialises.
static inline int nps5_padlat_read(Nps5PadLat *p, int32_t handle, const Nps5PadState *s, uint64_t now_us,
                                   uint64_t *reads_out, uint64_t *last_us_out, uint32_t *n_out) {
    if (!p->on) return 0;
    int k = -1;
    for (int i = 0; i < NPS5_PADLAT_HANDLES; i++)
        if (p->h[i].used && p->h[i].handle == handle) {
            k = i;
            break;
        }
    if (k < 0) {
        for (int i = 0; i < NPS5_PADLAT_HANDLES; i++)
            if (!p->h[i].used) {
                k = i;
                break;
            }
        if (k < 0) return 0; // more handles than slots: ignored
        p->h[k].used = 1;
        p->h[k].handle = handle;
        p->h[k].last = *s;
        p->h[k].reads_since = 0;
        p->h[k].last_us = now_us;
        return 0;
    }
    p->h[k].reads_since++;
    const uint64_t prev_us = p->h[k].last_us;
    p->h[k].last_us = now_us;
    if (!nps5_padlat_differs(s, &p->h[k].last)) return 0;
    p->h[k].last = *s;
    *reads_out = p->h[k].reads_since;
    *last_us_out = prev_us;
    p->h[k].reads_since = 0;
    *n_out = ++p->changes;
    if (p->lines >= NPS5_PADLAT_MAX_LINES) return 0;
    p->lines++;
    return 1;
}
