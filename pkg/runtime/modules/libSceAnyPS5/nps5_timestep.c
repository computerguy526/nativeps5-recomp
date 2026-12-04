// SPDX-License-Identifier: GPL-2.0-or-later
//
// [timestep] Game speed independent of the frame rate, for a title that advances a fixed 1/60 s per frame (Astro's
// Playroom, PPSA01325 01.905.000: below 60 fps it runs in slow motion).
//
// Two shims bound by a -hle-replace table (profiles/funcrepl/PPSA01325-timestep.json, docs/m3/function-hle.md):
//   nps5_timestep_frame   "wrap": true on the one-frame function called by Application::Run. Before the translated
//                         body runs, the frame's dt is measured: dt = clamp(now - last frame, MIN_US, MAX_US).
//   nps5_timestep_getter  replaces the title's 1/fps getter (double f(void)); it returns (double) dt of the current frame.
//
// This is the method of the patch "Astro's Playroom - correct speed at any frame rate" by yugendren (Kestrel, GPL-2.0,
// patches/PPSA01325.xml at a46319947550d9351f992ab237f0254596753056), also used by KakaoXI/PlayroomNative: the same
// clamp (1/120 s .. 1/30 s, the upper bound keeps physics steps small), done here as host shims instead of a patched
// code cave, so the guest image is not changed.
//
//   NPS5_TIMESTEP=0          off: the getter returns 1/60 s again and the frame runs unchanged
//   NPS5_TIMESTEP_MIN_US     lower clamp, default 8333  (1/120 s)
//   NPS5_TIMESTEP_MAX_US     upper clamp, default 33333 (1/30 s)
//
// Render-stage dt cap (prwind 2026-12-04, default off): nps5_timestep_rdt_scope wraps the title's per-frame render-stage
// update (PPSA01325 01.905.000: the function that reads the getter once and hands that dt to every render stage's job,
// the GPU wind / grass animation among them). Inside it the getter returns min(dt, NPS5_RENDER_DT_MAX_US); the gameplay
// dt (every other getter call) stays the measured frame dt, so the game keeps real time.
//   NPS5_RENDER_DT_MAX_US    cap in us (e.g. 16667 = 1/60 s); 0 / unset = off. A live physics key press that turns the
//                            object clamps off (nps5_physsub_live_objects_off) turns this cap off too, for an in-game A/B.
#include "nps5_funcrepl.h"
#include "nps5_thunk.h"
#include "recomp_runtime.h"

#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>

static int g_ts_on = 1;
static uint64_t g_ts_min_us = 8333, g_ts_max_us = 33333;
static pthread_once_t g_ts_once = PTHREAD_ONCE_INIT;
static _Atomic uint32_t g_ts_dt_bits = 0x3c888889u; // 1/60 s as a float
static _Atomic uint64_t g_ts_last_us;
static _Atomic uint64_t g_ts_frames;
static _Atomic(void *) g_ts_body;
static uint64_t g_ts_guest;
static uint64_t g_ts_rdt_max_us; // NPS5_RENDER_DT_MAX_US (0 = off)
static _Thread_local int t_ts_rdt; // > 0 inside nps5_timestep_rdt_scope on this thread
static _Atomic(void *) g_ts_rdt_body;
static uint64_t g_ts_rdt_guest;
static _Atomic uint64_t g_ts_rdt_capped, g_ts_rdt_calls;
int nps5_physsub_live_objects_off(void) __attribute__((weak));

// The dt the getter returns: the frame dt, capped to cap_us inside the render-stage scope (cap_us 0 = no cap).
static inline float nps5_ts_rdt(float dt, uint64_t cap_us, int in_scope) {
    if (!in_scope || !cap_us) return dt;
    const float c = (float)((double)cap_us * 1e-6);
    return dt > c ? c : dt;
}

static void ts_init(void) {
    const char *e = getenv("NPS5_TIMESTEP");
    if (e && *e == '0') g_ts_on = 0;
    if ((e = getenv("NPS5_TIMESTEP_MIN_US")) && atoll(e) > 0) g_ts_min_us = (uint64_t)atoll(e);
    if ((e = getenv("NPS5_TIMESTEP_MAX_US")) && atoll(e) > 0) g_ts_max_us = (uint64_t)atoll(e);
    if (g_ts_max_us < g_ts_min_us) g_ts_max_us = g_ts_min_us;
    if ((e = getenv("NPS5_RENDER_DT_MAX_US")) && atoll(e) > 0) g_ts_rdt_max_us = (uint64_t)atoll(e);
    if (g_ts_rdt_max_us && g_ts_rdt_max_us < g_ts_min_us) g_ts_rdt_max_us = g_ts_min_us;
    if (g_ts_rdt_max_us)
        fprintf(stderr, "[timestep] render-stage dt cap %llu us (gameplay dt unchanged)\n",
                (unsigned long long)g_ts_rdt_max_us);
    fprintf(stderr, "[timestep] %s, dt clamp %llu..%llu us\n", g_ts_on ? "on" : "off", (unsigned long long)g_ts_min_us,
            (unsigned long long)g_ts_max_us);
}

static uint64_t ts_now_us(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000ull + (uint64_t)ts.tv_nsec / 1000ull;
}

static float ts_dt(void) {
    const uint32_t b = atomic_load_explicit(&g_ts_dt_bits, memory_order_relaxed);
    float f;
    __builtin_memcpy(&f, &b, 4);
    return f;
}

void nps5_timestep_frame(GuestContext *ctx) {
    pthread_once(&g_ts_once, ts_init);
    void *body = atomic_load_explicit(&g_ts_body, memory_order_acquire);
    if (!body) {
        uint64_t g = 0;
        body = nps5_repl_wrap_body("nps5_timestep_frame", &g);
        if (!body) {
            fprintf(stderr, "[timestep] FATAL: nps5_timestep_frame is bound but the translation kept no guest body for "
                            "it (the table entry needs \"wrap\": true)\n");
            abort();
        }
        g_ts_guest = g;
        atomic_store_explicit(&g_ts_body, body, memory_order_release);
    }
    if (g_ts_on) {
        const uint64_t now = ts_now_us();
        const uint64_t last = atomic_exchange_explicit(&g_ts_last_us, now, memory_order_relaxed);
        float dt = 1.0f / 60.0f;
        if (last) {
            uint64_t us = now - last;
            if (us < g_ts_min_us) us = g_ts_min_us;
            if (us > g_ts_max_us) us = g_ts_max_us;
            dt = (float)((double)us * 1e-6);
        }
        uint32_t b;
        __builtin_memcpy(&b, &dt, 4);
        atomic_store_explicit(&g_ts_dt_bits, b, memory_order_relaxed);
        atomic_fetch_add_explicit(&g_ts_frames, 1, memory_order_relaxed);
    }
    // Run the translated frame with the arguments it was called with. At shim entry rsp points at the caller's return
    // address; the callee gets its own null return slot below it, aligned as after a CALL (as nps5_libc_call_guest does).
    const uint64_t rsp0 = ctx->rsp;
    const uint64_t sp = ((rsp0 - 128) & ~15ULL) - 8;
    *(uint64_t *)NPS5_G2H(ctx, sp) = 0;
    ctx->rsp = sp;
    ctx->rip = g_ts_guest;
    recomp_call_entry(ctx, (recomp_fn_t)body);
    ctx->rsp = rsp0;
    SHIM_RETURN();
}

void nps5_timestep_getter(GuestContext *ctx) {
    pthread_once(&g_ts_once, ts_init);
    float dt = g_ts_on ? ts_dt() : 1.0f / 60.0f;
    if (t_ts_rdt && g_ts_rdt_max_us) {
        const int live_off = nps5_physsub_live_objects_off && nps5_physsub_live_objects_off();
        const float c = nps5_ts_rdt(dt, live_off ? 0 : g_ts_rdt_max_us, 1);
        const uint64_t n = atomic_fetch_add_explicit(&g_ts_rdt_calls, 1, memory_order_relaxed) + 1;
        if (c != dt) {
            const uint64_t k = atomic_fetch_add_explicit(&g_ts_rdt_capped, 1, memory_order_relaxed) + 1;
            if ((k & (k - 1)) == 0)
                fprintf(stderr, "[timestep] render dt: capped %llu of %llu (dt %.4f -> %.4f)\n", (unsigned long long)k,
                        (unsigned long long)n, (double)dt, (double)c);
        }
        dt = c;
    }
    ctx->xmm[0].f64[0] = g_ts_on ? (double)dt : 1.0 / 60.0;
    SHIM_RETURN();
}

// Wraps the title's render-stage update: the getter calls inside it (on this thread) see the render dt cap.
void nps5_timestep_rdt_scope(GuestContext *ctx) {
    pthread_once(&g_ts_once, ts_init);
    void *body = atomic_load_explicit(&g_ts_rdt_body, memory_order_acquire);
    if (!body) {
        uint64_t g = 0;
        body = nps5_repl_wrap_body("nps5_timestep_rdt_scope", &g);
        if (!body) {
            fprintf(stderr, "[timestep] FATAL: nps5_timestep_rdt_scope is bound but the translation kept no guest body "
                            "for it (the table entry needs \"wrap\": true)\n");
            abort();
        }
        g_ts_rdt_guest = g;
        atomic_store_explicit(&g_ts_rdt_body, body, memory_order_release);
    }
    const uint64_t rsp0 = ctx->rsp;
    const uint64_t sp = ((rsp0 - 128) & ~15ULL) - 8;
    *(uint64_t *)NPS5_G2H(ctx, sp) = 0;
    ctx->rsp = sp;
    ctx->rip = g_ts_rdt_guest;
    t_ts_rdt++;
    recomp_call_entry(ctx, (recomp_fn_t)body);
    t_ts_rdt--;
    ctx->rsp = rsp0;
    SHIM_RETURN();
}
