// [tickclamp] / [gametime]: game speed for titles whose fixed-step tick scheduler clamps the frame time (pure logic,
// unit-tested in tests/tickclamp/tickclamp_unit.c; the per-flip hook is in nps5_anyps5.c).
//
// Rayman Legends Retold (PPSA34056 01.000.000, research/rypace-2026-12-07.md): the UbiArt (ITF) gameplay layer runs N fixed
// 1/60 s ticks per rendered frame from the real elapsed time, but first clamps that time to [scheduler + 0xa4] = 2/60 s.
// Below 30 fps every frame loses the excess (26 fps = 0.88 x real time, 20 fps = 0.67). Raising the clamp to k/60 s keeps
// the tick itself (physics and timers still step 1/60 s) and only allows more ticks per frame: real time down to 60/k fps.
//
//   NPS5_TICK_MAXDT=<slot>,<vtable>,<off>,<ticks>[,<mode_off>:<mode_val>][,<hz>]
//       slot      guest address of the pointer to the scheduler object (all hex, 0x optional)
//       vtable    the object's expected vtable (first qword); anything else = not this build / not constructed yet
//       off       offset of the f32 maximum frame time
//       ticks     new maximum = ticks / hz (2..16)
//       mode      optional: the u32 at mode_off must equal mode_val (Rayman: 0xa0:2 = accumulator mode)
//       hz        tick rate, default 60
//     The value is only replaced when it is n/hz for a whole n in 1..16 (the game's own clamp); any other value is left
//     alone. Checked every flip, so a scheduler that is rebuilt or reset is clamped again.
//   NPS5_GAMETIME_PROBE=<addr>[:f32|:f64]   read-only: every 5 s one line game time advanced / wall time (the title's own
//     game clock; Rayman: 0x8016db8:f32 = ITF tick time, += 1/60 per tick).
#pragma once
#include <math.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
    uint64_t slot, vtable;
    uint32_t off, ticks;
    uint32_t mode_off, mode_val; // mode_off 0 = no mode check
    double hz;
} Nps5TickClampCfg;

// Parses the NPS5_TICK_MAXDT value. Returns 1 and fills *c, or 0 (off) for NULL / empty / malformed / out of range.
static inline int nps5_tickclamp_parse(const char *s, Nps5TickClampCfg *c) {
    if (!s || !*s || !c) return 0;
    memset(c, 0, sizeof *c);
    c->hz = 60.0;
    char buf[160];
    size_t n = strlen(s);
    if (n >= sizeof buf) return 0;
    memcpy(buf, s, n + 1);
    char *save = NULL, *tok = strtok_r(buf, ",", &save);
    int field = 0;
    for (; tok; tok = strtok_r(NULL, ",", &save), field++) {
        char *end = NULL;
        if (field < 4) {
            unsigned long long v = strtoull(tok, &end, 16);
            if (end == tok || *end) return 0;
            if (field == 0)
                c->slot = v;
            else if (field == 1)
                c->vtable = v;
            else if (field == 2) {
                if (v > 0x10000 || (v & 3)) return 0;
                c->off = (uint32_t)v;
            } else {
                unsigned long long t = strtoull(tok, &end, 10);
                if (end == tok || *end || t < 2 || t > 16) return 0;
                c->ticks = (uint32_t)t;
            }
        } else if (strchr(tok, ':')) {
            unsigned long long mo = strtoull(tok, &end, 16);
            if (end == tok || *end != ':' || mo == 0 || mo > 0x10000 || (mo & 3)) return 0;
            const char *p = end + 1;
            unsigned long long mv = strtoull(p, &end, 0);
            if (end == p || *end || mv > 0xffffffffull) return 0;
            c->mode_off = (uint32_t)mo;
            c->mode_val = (uint32_t)mv;
        } else { // tick rate: a decimal whole number (a hex word here is a mode check missing its ':value')
            unsigned long long hz = strtoull(tok, &end, 10);
            if (end == tok || *end || hz < 10 || hz > 240) return 0;
            c->hz = (double)hz;
        }
    }
    if (field < 4 || !c->slot || !c->vtable) return 0;
    return 1;
}

// The clamp value written: (float)ticks * (float)(1/hz), the way the guest builds its own (2.0f * 0x3c888889).
static inline float nps5_tickclamp_target(const Nps5TickClampCfg *c) { return (float)c->ticks * (float)(1.0 / c->hz); }

// n/hz for a whole n in 1..16 (the game's own clamp or ours): returns n, or 0 for any other value.
static inline int nps5_tickclamp_whole_ticks(float v, double hz) {
    if (!(v > 0.0f) || !isfinite(v)) return 0;
    const double t = (double)v * hz;
    const double r = floor(t + 0.5);
    if (r < 1.0 || r > 16.0 || fabs(t - r) > 1e-4) return 0;
    return (int)r;
}

enum { NPS5_TC_WAIT = 0, NPS5_TC_OK = 1, NPS5_TC_WRITE = 2, NPS5_TC_FOREIGN = 3 };

// One flip's decision from what the hook read. obj = the slot's pointer (0 = not constructed yet), vt = the object's first
// qword, mode = the u32 at mode_off (ignored without a mode check), cur = the f32 at off.
//   WAIT     no object yet, or a vtable / mode that is not (yet) the expected one: write nothing, try again next flip
//   OK       already the target
//   WRITE    the game's own n/hz clamp (n != ticks): replace it by the target
//   FOREIGN  expected object, but the value is not n/hz: leave it alone (never write a value we do not understand)
static inline int nps5_tickclamp_decide(const Nps5TickClampCfg *c, uint64_t obj, uint64_t vt, uint32_t mode,
                                        float cur) {
    if (!obj || vt != c->vtable) return NPS5_TC_WAIT;
    if (c->mode_off && mode != c->mode_val) return NPS5_TC_WAIT;
    const float want = nps5_tickclamp_target(c);
    if (cur == want) return NPS5_TC_OK;
    return nps5_tickclamp_whole_ticks(cur, c->hz) ? NPS5_TC_WRITE : NPS5_TC_FOREIGN;
}

// ---- [gametime] probe: game time advanced per wall time over windows of `period_ns`
typedef struct {
    uint64_t addr;
    int f64;
    // window state
    int have;
    uint64_t w_ns; // window start (wall)
    double w_val; // game clock at the window start
    uint64_t last_ns;
    double last_val;
    uint32_t flips; // flips in the window
    uint32_t resets; // game clock went backwards (level reload): the window restarts there
    // totals since the first sample (resets excluded)
    double tot_wall, tot_game;
} Nps5GameTime;

static inline int nps5_gametime_parse(const char *s, uint64_t *addr, int *f64) {
    if (!s || !*s) return 0;
    char *end = NULL;
    unsigned long long a = strtoull(s, &end, 16);
    if (end == s || a == 0) return 0;
    *f64 = 0;
    if (*end == ':') {
        if (!strcmp(end + 1, "f64"))
            *f64 = 1;
        else if (strcmp(end + 1, "f32"))
            return 0;
    } else if (*end)
        return 0;
    *addr = a;
    return 1;
}

typedef struct {
    double wall_s, game_s, speed;
    uint32_t flips;
    double tot_speed;
} Nps5GameTimeWin;

// Feed one sample (wall ns, game clock in seconds). Returns 1 and fills *out when a window of >= period_ns closed.
static inline int nps5_gametime_feed(Nps5GameTime *g, uint64_t now_ns, double val, uint64_t period_ns,
                                     Nps5GameTimeWin *out) {
    if (!isfinite(val)) return 0;
    if (!g->have) {
        g->have = 1;
        g->w_ns = g->last_ns = now_ns;
        g->w_val = g->last_val = val;
        g->flips = 0;
        return 0;
    }
    if (val < g->last_val - 1e-3) { // clock reset: restart the window at this sample
        g->resets++;
        g->w_ns = g->last_ns = now_ns;
        g->w_val = g->last_val = val;
        g->flips = 0;
        return 0;
    }
    g->flips++;
    g->tot_wall += (double)(now_ns - g->last_ns) * 1e-9;
    g->tot_game += val - g->last_val;
    g->last_ns = now_ns;
    g->last_val = val;
    if (now_ns - g->w_ns < period_ns) return 0;
    out->wall_s = (double)(now_ns - g->w_ns) * 1e-9;
    out->game_s = val - g->w_val;
    out->speed = out->wall_s > 0 ? out->game_s / out->wall_s : 0.0;
    out->flips = g->flips;
    out->tot_speed = g->tot_wall > 0 ? g->tot_game / g->tot_wall : 0.0;
    g->w_ns = now_ns;
    g->w_val = val;
    g->flips = 0;
    return 1;
}
