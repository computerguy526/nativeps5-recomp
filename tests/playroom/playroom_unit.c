// SPDX-License-Identifier: GPL-2.0-or-later
// Host test of two runtime pieces the PPSA01325 bring-up added (tools/playroom_unit.sh). No game, no guest code:
//  - [timestep] nps5_timestep.c: the frame shim measures the frame's dt, clamps it to [MIN_US, MAX_US], runs the wrapped
//    body with a fresh return slot and restores rsp; the getter returns that dt (1/60 s before the first frame, and
//    always with NPS5_TIMESTEP=0);
//  - the language parameter: sceSystemServiceParamGetInt answers the PS5 id 400 like the PS4 id 1 (host choice), and an
//    unknown id still gets 0.
#include "../../pkg/runtime/modules/libSceAnyPS5/nps5_timestep.c"
#include "../../pkg/runtime/modules/libSceSystemService/ps4_system_service.h"
#include <math.h>
#include <sys/wait.h>
#include <unistd.h>

static int fails;
#define CHECK(c, ...)                                                                                                  \
    do {                                                                                                               \
        if (!(c)) {                                                                                                    \
            fails++;                                                                                                   \
            printf("FAIL %s:%d: ", __FILE__, __LINE__);                                                                \
            printf(__VA_ARGS__);                                                                                       \
            printf("\n");                                                                                              \
        }                                                                                                              \
    } while (0)

// ---- stubs for the runtime pieces the two files reference
static int g_body_calls;
static uint64_t g_body_rip, g_body_rsp, g_body_ret;
static void fake_body(GuestContext *ctx) {
    g_body_calls++;
    g_body_rip = ctx->rip;
    g_body_rsp = ctx->rsp;
    g_body_ret = *(uint64_t *)NPS5_G2H(ctx, ctx->rsp);
    ctx->rsp = 0x1234; // the body may leave rsp anywhere; the shim restores it
}
static double g_rdt_seen;
static int g_rdt_body_calls;
static GuestContext C;
static void fake_rdt_body(GuestContext *ctx) { // the render-stage update: reads the getter once, as the title does
    g_rdt_body_calls++;
    const uint64_t sp = ctx->rsp;
    nps5_timestep_getter(ctx);
    ctx->rsp = sp; // the getter shim popped its (fake) return slot
    g_rdt_seen = ctx->xmm[0].f64[0];
}
static int g_live_off;
int nps5_physsub_live_objects_off(void) { return g_live_off; }
void *nps5_repl_wrap_body(const char *shim, uint64_t *guest) {
    if (strcmp(shim, "nps5_timestep_rdt_scope") == 0) {
        *guest = 0x1d73f80;
        return (void *)fake_rdt_body;
    }
    if (strcmp(shim, "nps5_timestep_frame") != 0) return NULL;
    *guest = 0x1842eb0;
    return (void *)fake_body;
}
int ps4_host_choose_language(void) { return 1; } // English (the host's choice)

static uint8_t g_stack[1 << 16] __attribute__((aligned(16)));
static void frame(void) {
    const uint64_t rsp0 = (uint64_t)(uintptr_t)(g_stack + sizeof g_stack - 64);
    C.rsp = rsp0;
    nps5_timestep_frame(&C);
    CHECK(C.rsp == rsp0 + 8, "rsp after the shim: %llx want %llx", (unsigned long long)C.rsp,
          (unsigned long long)(rsp0 + 8));
    CHECK(g_body_rip == 0x1842eb0, "body rip %llx", (unsigned long long)g_body_rip);
    CHECK(g_body_rsp < rsp0 - 128 && (g_body_rsp + 8) % 16 == 0,
          "body rsp %llx: below the red zone, aligned as after a CALL", (unsigned long long)g_body_rsp);
    CHECK(g_body_ret == 0, "null return slot");
}
static double getter(void) {
    C.rsp = (uint64_t)(uintptr_t)(g_stack + sizeof g_stack - 64);
    nps5_timestep_getter(&C);
    return C.xmm[0].f64[0];
}
static void sleep_ms(int ms) { usleep((useconds_t)ms * 1000); }

int main(void) {
    // language: id 400 = id 1 = host choice; unknown ids answer 0
    int32_t v = -1;
    CHECK(sceSystemServiceParamGetInt(ORBIS_SYSTEM_SERVICE_PARAM_ID_LANG, &v) == 0 && v == 1, "id 1 -> %d", v);
    v = -1;
    CHECK(sceSystemServiceParamGetInt(ORBIS_SYSTEM_SERVICE_PARAM_ID_LANG_PS5, &v) == 0 && v == 1, "id 400 -> %d", v);
    CHECK(ORBIS_SYSTEM_SERVICE_PARAM_ID_LANG_PS5 == 400, "id value");
    v = -1;
    CHECK(sceSystemServiceParamGetInt(399, &v) == 0 && v == 0, "unknown id -> %d", v);

    // NPS5_TIMESTEP=0 in a child (the settings are read once per process): the getter stays 1/60, the body still runs
    pid_t pid = fork();
    if (pid == 0) {
        setenv("NPS5_TIMESTEP", "0", 1);
        int bad = 0;
        frame();
        sleep_ms(40);
        frame();
        if (fabs(getter() - 1.0 / 60.0) > 1e-9 || g_body_calls != 2 || fails) bad = 1;
        _exit(bad);
    }
    int st = 0;
    waitpid(pid, &st, 0);
    CHECK(WIFEXITED(st) && WEXITSTATUS(st) == 0, "NPS5_TIMESTEP=0 child: status %d", st);

    // on (default) with the default clamp 8333..33333 us
    unsetenv("NPS5_TIMESTEP");
    unsetenv("NPS5_TIMESTEP_MIN_US");
    unsetenv("NPS5_TIMESTEP_MAX_US");
    CHECK(fabs(getter() - 1.0 / 60.0) < 1e-6, "before the first frame: %f", getter());
    frame();
    CHECK(fabs(getter() - 1.0 / 60.0) < 1e-6, "first frame has no previous one: %f", getter());
    sleep_ms(20);
    frame();
    double dt = getter();
    CHECK(dt >= 0.0195 && dt < 0.0333, "a 20 ms frame: %f", dt);
    sleep_ms(80);
    frame();
    CHECK(fabs(getter() - 0.033333) < 1e-5, "an 80 ms frame clamps to 1/30 s: %f", getter());
    frame();
    CHECK(fabs(getter() - 0.008333) < 1e-5, "a back-to-back frame clamps to 1/120 s: %f", getter());
    CHECK(g_body_calls == 4, "body ran once per frame: %d", g_body_calls);
    CHECK(atomic_load(&g_ts_frames) == 4, "frames counted: %llu", (unsigned long long)atomic_load(&g_ts_frames));

    // render-stage dt cap (NPS5_RENDER_DT_MAX_US): pure rule, then the scope shim around a body that reads the getter
    CHECK(nps5_ts_rdt(0.0333f, 16667, 1) == (float)0.016667, "capped inside the scope");
    CHECK(nps5_ts_rdt(0.0333f, 16667, 0) == 0.0333f, "outside the scope: frame dt");
    CHECK(nps5_ts_rdt(0.0333f, 0, 1) == 0.0333f, "cap 0 = off");
    CHECK(nps5_ts_rdt(0.0100f, 16667, 1) == 0.0100f, "a short frame is not raised");
    sleep_ms(80);
    frame(); // frame dt now 1/30 s
    g_ts_rdt_max_us = 16667;
    const uint64_t rsp0 = (uint64_t)(uintptr_t)(g_stack + sizeof g_stack - 64);
    C.rsp = rsp0;
    nps5_timestep_rdt_scope(&C);
    CHECK(g_rdt_body_calls == 1 && fabs(g_rdt_seen - 0.016667) < 1e-5, "inside the scope the getter is capped: %f",
          g_rdt_seen);
    CHECK(C.rsp == rsp0 + 8 && t_ts_rdt == 0, "scope restores rsp and leaves the scope");
    CHECK(fabs(getter() - 0.033333) < 1e-5, "gameplay getter keeps the frame dt: %f", getter());
    g_live_off = 1; // live key: object clamps off -> render cap off too
    C.rsp = rsp0;
    nps5_timestep_rdt_scope(&C);
    CHECK(fabs(g_rdt_seen - 0.033333) < 1e-5, "live key off: render dt not capped: %f", g_rdt_seen);
    g_live_off = 0;
    g_ts_rdt_max_us = 0;
    C.rsp = rsp0;
    nps5_timestep_rdt_scope(&C);
    CHECK(fabs(g_rdt_seen - 0.033333) < 1e-5, "default (no cap): render dt = frame dt: %f", g_rdt_seen);

    if (fails) {
        printf("playroom_unit: %d FAILED\n", fails);
        return 1;
    }
    printf("playroom_unit: all passed\n");
    return 0;
}
