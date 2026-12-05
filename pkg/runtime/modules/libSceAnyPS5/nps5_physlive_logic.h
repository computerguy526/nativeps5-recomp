// SPDX-License-Identifier: GPL-2.0-or-later
//
// [physsub] live physics mode (NPS5_PHYS_LIVE_KEY=1, default off): pure logic, free of guest memory and files, so
// tests/physsub/physlive_unit.c can drive it. The runtime half is in nps5_physsub.c.
//
// A playtest compares the physics dt handling in one session: Kyty's Shift+9 (NPS5_PHYS_LIVE_KEY=1 in the same process)
// cycles the mode and writes a small state file atomically (write + rename):
//     seq=<n>          increases with every press
//     mode=<name>      clamp | split | clamp-noobj | off
//     pid=<pid>        the process that wrote it (a file of another process is ignored)
// The world-step shim (one call per frame) checks the file's mtime / size every NPS5_PHYS_LIVE_EVERY world steps
// (default 15; one stat(), never per call) and re-reads it only when they changed. A new seq switches the mode at the
// START of a world step (a frame boundary): the step that is running finishes with the mode it began with, the world
// lock handling of each path is unchanged.
//
//   clamp         world step clamped to 1/hz (one call, no split) + the object dt clamps (NPS5_PHYS_DTCLAMP_OBJ, else "all")
//   split         world step split into n <= max steps of <= 1/hz + ATTACH_ONCE + the object dt clamps
//   clamp-noobj   world step clamped, object dt clamps off
//   off           stock dt: world, cloth and object dt clamp wraps run the original unchanged (the bridge spring split,
//                 NPS5_PHYS_SPRING, is not a dt clamp and stays as configured)
// Without a valid state file the launch switches apply unchanged (mode "env").
//
//   NPS5_PHYS_LIVE_KEY=1          on (Kyty takes Shift+9; the runtime polls the file)
//   NPS5_PHYS_LIVE_FILE=<path>    the state file (default ${TMPDIR:-/tmp}/nps5_physlive_<pid>; both sides compute it alike)
//   NPS5_PHYS_LIVE_EVERY=15       world steps between two checks (1..600)
#pragma once
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum {
    NPS5_PL_ENV = -1, // no live mode: the launch switches
    NPS5_PL_CLAMP = 0,
    NPS5_PL_SPLIT = 1,
    NPS5_PL_CLAMP_NOOBJ = 2,
    NPS5_PL_OFF = 3,
    NPS5_PL_COUNT = 4
};

static inline const char *nps5_pl_name(int m) {
    static const char *const n[NPS5_PL_COUNT] = {"clamp", "split", "clamp-noobj", "off"};
    return m >= 0 && m < NPS5_PL_COUNT ? n[m] : "env";
}

static inline int nps5_pl_mode(const char *s, size_t len) {
    for (int m = 0; m < NPS5_PL_COUNT; m++)
        if (strlen(nps5_pl_name(m)) == len && !memcmp(nps5_pl_name(m), s, len)) return m;
    return NPS5_PL_ENV;
}

// Parses the state file text (at most len bytes, need not be NUL-terminated). Returns 0 and sets *seq, *mode when the
// text has seq=<1..9 digits>, a known mode=<name> and pid=<want_pid>; -1 otherwise (outputs untouched). Unknown keys,
// blank lines and # comments are ignored; the last value of a key wins.
static inline int nps5_pl_parse(const char *text, size_t len, long want_pid, uint32_t *seq, int *mode) {
    long s = -1, pid = -1;
    int m = NPS5_PL_ENV;
    size_t i = 0;
    while (i < len) {
        size_t e = i;
        while (e < len && text[e] != '\n')
            e++;
        size_t a = i, b = e;
        while (a < b && (text[a] == ' ' || text[a] == '\t' || text[a] == '\r'))
            a++;
        while (b > a && (text[b - 1] == ' ' || text[b - 1] == '\t' || text[b - 1] == '\r'))
            b--;
        i = e + 1;
        if (a == b || text[a] == '#') continue;
        const char *eq = memchr(text + a, '=', b - a);
        if (!eq) return -1;
        const size_t kl = (size_t)(eq - (text + a));
        const char *v = eq + 1;
        const size_t vl = (size_t)(text + b - v);
        if (kl == 3 && !memcmp(text + a, "seq", 3)) {
            if (vl < 1 || vl > 9) return -1;
            long x = 0;
            for (size_t k = 0; k < vl; k++) {
                if (v[k] < '0' || v[k] > '9') return -1;
                x = x * 10 + (v[k] - '0');
            }
            s = x;
        } else if (kl == 4 && !memcmp(text + a, "mode", 4)) {
            m = nps5_pl_mode(v, vl);
            if (m == NPS5_PL_ENV) return -1;
        } else if (kl == 3 && !memcmp(text + a, "pid", 3)) {
            if (vl < 1 || vl > 10) return -1;
            long x = 0;
            for (size_t k = 0; k < vl; k++) {
                if (v[k] < '0' || v[k] > '9') return -1;
                x = x * 10 + (v[k] - '0');
            }
            pid = x;
        }
    }
    if (s < 0 || m == NPS5_PL_ENV || pid != want_pid) return -1;
    *seq = (uint32_t)s;
    *mode = m;
    return 0;
}

// A parsed file changes the live mode only with a seq above the last applied one (seq 0 = the launch state Kyty may
// write; a re-read of the same file changes nothing).
static inline int nps5_pl_take(uint32_t seq, uint32_t *last_seq) {
    if (seq <= *last_seq) return 0;
    *last_seq = seq;
    return 1;
}

// Titles without a world step shim (PPSA01325: PFX physics, object dt clamps only) check the state file from the object
// dt clamp path instead: at most once per `period_ns` of host time. Returns 1 (and moves *last_ns) when a check is due;
// the first call is always due. A clock that goes backwards counts as due (and restarts the period).
static inline int nps5_pl_time_due(uint64_t now_ns, uint64_t *last_ns, uint64_t period_ns) {
    if (*last_ns && now_ns >= *last_ns && now_ns - *last_ns < period_ns) return 0;
    *last_ns = now_ns ? now_ns : 1;
    return 1;
}

// Does the object dt clamp path poll the live state file? Only when the key is on and no world step shim has run (a title
// with a world shim keeps polling there, before its step, as before).
static inline int nps5_pl_dc_polls(int live_on, uint64_t world_steps) { return live_on && world_steps == 0; }

// Is world step number wn a check point? (every `every` steps, the first step included)
static inline int nps5_pl_due(uint64_t wn, unsigned every) { return every <= 1 || wn % every == 0; }

// The switches one world step runs with. base_* = the launch switches (env); mode = the live mode (NPS5_PL_ENV = base).
typedef struct {
    int world; // world step wrap active (clamp or split); 0 = the original once with the frame dt
    int wclamp; // clamp instead of split
    int attach_once; // split only: the attaching update once per frame
    int obj; // object dt clamps active
    int cloth; // cloth clamp / substep active (as configured)
} Nps5PlEff;

static inline Nps5PlEff nps5_pl_eff(int mode, int base_on, int base_world, int base_wclamp, int base_attach_once,
                                    int base_obj) {
    Nps5PlEff e;
    e.cloth = base_on;
    switch (mode) {
        case NPS5_PL_CLAMP: e.world = 1, e.wclamp = 1, e.attach_once = 0, e.obj = 1; break;
        case NPS5_PL_SPLIT: e.world = 1, e.wclamp = 0, e.attach_once = 1, e.obj = 1; break;
        case NPS5_PL_CLAMP_NOOBJ: e.world = 1, e.wclamp = 1, e.attach_once = 0, e.obj = 0; break;
        case NPS5_PL_OFF: e.world = 0, e.wclamp = 0, e.attach_once = 0, e.obj = 0, e.cloth = 0; break;
        default:
            e.world = base_on && base_world, e.wclamp = base_wclamp, e.attach_once = base_attach_once, e.obj = base_obj;
            break;
    }
    return e;
}

// The world step plan under eff: returns the number of calls, *step = the dt of each call. clamp: 1 call of min(dt, 1/hz);
// split: n calls of dt / n (each <= 1/hz, n <= max); off: 1 call of the frame dt (the original, unchanged). steps / clamp
// are the [physsub] helpers (nps5_physsub_logic.h), passed in so this header stays standalone.
static inline int nps5_pl_world_plan(const Nps5PlEff *e, float dt, double hz, int max,
                                     int (*steps)(double, double, int), float (*clamp)(float, double), float *step) {
    if (!e->world) {
        *step = dt;
        return 1;
    }
    if (e->wclamp) {
        *step = clamp(dt, hz);
        return 1;
    }
    const int n = steps(dt, hz, max);
    *step = n > 1 ? dt / (float)n : dt;
    return n;
}

// The object dt clamp slots a live mode with obj = 1 clamps: the launch selection, or the named "all" set when the
// launch selected none (nall = number of named slots).
static inline uint64_t nps5_pl_obj_mask(uint64_t env_mask, int nall) {
    return env_mask ? env_mask : nall <= 0 ? 0 : (nall >= 64 ? ~0ull : (1ull << nall) - 1);
}

// The object dt clamp mask a dt clamp slot call uses under the live mode: the launch mask without a live mode (env);
// nps5_pl_obj_mask while the live mode keeps the object clamps on (clamp, split); 0 when it turns them off (clamp-noobj,
// off). An unknown mode value counts as env. Slots outside "all" (auto slots, clothperiod) are clamped only when the launch
// selection names them, in every mode.
static inline uint64_t nps5_pl_dc_mask(int live_mode, uint64_t env_mask, int nall) {
    if (live_mode < 0 || live_mode >= NPS5_PL_COUNT) return env_mask;
    return nps5_pl_eff(live_mode, 1, 1, 0, 0, 1).obj ? nps5_pl_obj_mask(env_mask, nall) : 0;
}

// The state file path: NPS5_PHYS_LIVE_FILE if set, else <tmpdir or /tmp>/nps5_physlive_<pid>. Returns 0 when it fits.
static inline int nps5_pl_path(char *out, size_t cap, const char *file, const char *tmpdir, long pid) {
    int n;
    if (file && *file)
        n = snprintf(out, cap, "%s", file);
    else {
        const char *d = tmpdir && *tmpdir ? tmpdir : "/tmp";
        const size_t dl = strlen(d);
        n = snprintf(out, cap, "%s%snps5_physlive_%ld", d, dl && d[dl - 1] == '/' ? "" : "/", pid);
    }
    return n > 0 && (size_t)n < cap ? 0 : -1;
}
