// Host test of the [physsub] live physics mode logic (pkg/runtime/modules/libSceAnyPS5/nps5_physlive_logic.h), synthetic
// data only. Build/run: tools/physlive_unit.sh
#include "../../pkg/runtime/modules/libSceAnyPS5/nps5_physlive_logic.h"
#include "../../pkg/runtime/modules/libSceAnyPS5/nps5_physsub_logic.h"
#include <stdio.h>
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

static int parse(const char *t, long pid, uint32_t *seq, int *mode) {
    return nps5_pl_parse(t, strlen(t), pid, seq, mode);
}

// A model of the world shim: per world step, poll at entry when due (the file holds `file_seq`/`file_mode`), snapshot the
// mode, then run the plan. Records each call's dt and the mode the step ran with.
typedef struct {
    int mode;
    uint32_t last_seq;
} Model;
static int model_step(Model *m, uint64_t wn, unsigned every, int file_valid, uint32_t file_seq, int file_mode, float dt,
                      float *calls, int *ncalls, int *step_mode) {
    if (nps5_pl_due(wn, every) && file_valid && nps5_pl_take(file_seq, &m->last_seq)) m->mode = file_mode;
    const int snap = m->mode; // fixed for the whole step
    const Nps5PlEff e = nps5_pl_eff(snap, 1, 1, 1, 0, 1);
    float s = 0;
    const int n = nps5_pl_world_plan(&e, dt, 25, 4, nps5_ps_steps, nps5_ps_clamp, &s);
    for (int i = 0; i < n; i++)
        calls[(*ncalls)++] = s;
    *step_mode = snap;
    return n;
}

int main(void) {
    uint32_t seq = 77;
    int mode = 99;
    // ---- state file parse
    CHECK(parse("seq=3\nmode=split\npid=1234\n", 1234, &seq, &mode) == 0 && seq == 3 && mode == NPS5_PL_SPLIT, "basic");
    CHECK(parse("# c\n\n  seq=12 \r\nmode=clamp-noobj\npid=9\nextra=x\n", 9, &seq, &mode) == 0 && seq == 12 &&
              mode == NPS5_PL_CLAMP_NOOBJ,
          "comments/blank/CR/unknown key");
    CHECK(parse("seq=1\nmode=off\npid=9", 9, &seq, &mode) == 0 && mode == NPS5_PL_OFF, "no final newline");
    CHECK(parse("seq=1\nmode=clamp\npid=9\n", 9, &seq, &mode) == 0 && mode == NPS5_PL_CLAMP, "clamp");
    seq = 77, mode = 99;
    CHECK(parse("seq=1\nmode=clamp\npid=8\n", 9, &seq, &mode) == -1 && seq == 77 && mode == 99, "other pid ignored");
    CHECK(parse("seq=1\nmode=clamp\n", 9, &seq, &mode) == -1, "no pid");
    CHECK(parse("mode=clamp\npid=9\n", 9, &seq, &mode) == -1, "no seq");
    CHECK(parse("seq=1\npid=9\n", 9, &seq, &mode) == -1, "no mode");
    CHECK(parse("seq=1\nmode=fast\npid=9\n", 9, &seq, &mode) == -1, "unknown mode");
    CHECK(parse("seq=1\nmode=clampx\npid=9\n", 9, &seq, &mode) == -1, "mode prefix");
    CHECK(parse("seq=-1\nmode=clamp\npid=9\n", 9, &seq, &mode) == -1, "negative seq");
    CHECK(parse("seq=1234567890\nmode=clamp\npid=9\n", 9, &seq, &mode) == -1, "seq too long");
    CHECK(parse("seq=\nmode=clamp\npid=9\n", 9, &seq, &mode) == -1, "empty seq");
    CHECK(parse("garbage\n", 9, &seq, &mode) == -1, "not key=value");
    CHECK(parse("", 9, &seq, &mode) == -1, "empty");
    { // a partial read (no NUL, cut inside the text) must not run past len
        const char t[] = "seq=5\nmode=split\npid=9\nXXXXXXXX";
        CHECK(nps5_pl_parse(t, 23, 9, &seq, &mode) == 0 && seq == 5 && mode == NPS5_PL_SPLIT, "len bound");
        CHECK(nps5_pl_parse(t, 10, 9, &seq, &mode) == -1, "cut text");
    }
    // ---- names round trip
    for (int m = 0; m < NPS5_PL_COUNT; m++)
        CHECK(nps5_pl_mode(nps5_pl_name(m), strlen(nps5_pl_name(m))) == m, "name %d", m);
    CHECK(!strcmp(nps5_pl_name(NPS5_PL_ENV), "env"), "env name");
    // ---- seq: only increases change the mode; seq 0 (launch state) never does
    {
        uint32_t last = 0;
        CHECK(!nps5_pl_take(0, &last) && last == 0, "seq 0");
        CHECK(nps5_pl_take(1, &last) && last == 1, "seq 1");
        CHECK(!nps5_pl_take(1, &last), "same seq re-read");
        CHECK(!nps5_pl_take(0, &last) && last == 1, "older seq");
        CHECK(nps5_pl_take(5, &last) && last == 5, "jump");
    }
    // ---- poll cadence
    CHECK(nps5_pl_due(0, 15) && !nps5_pl_due(1, 15) && !nps5_pl_due(14, 15) && nps5_pl_due(15, 15) &&
              nps5_pl_due(30, 15),
          "every 15");
    CHECK(nps5_pl_due(7, 1) && nps5_pl_due(7, 0), "every 1");
    // ---- effective switches
    {
        Nps5PlEff e = nps5_pl_eff(NPS5_PL_CLAMP, 0, 0, 0, 0, 0);
        CHECK(e.world && e.wclamp && !e.attach_once && e.obj, "clamp");
        e = nps5_pl_eff(NPS5_PL_SPLIT, 1, 1, 1, 0, 0);
        CHECK(e.world && !e.wclamp && e.attach_once && e.obj, "split");
        e = nps5_pl_eff(NPS5_PL_CLAMP_NOOBJ, 1, 1, 0, 1, 1);
        CHECK(e.world && e.wclamp && !e.attach_once && !e.obj, "clamp-noobj");
        e = nps5_pl_eff(NPS5_PL_OFF, 1, 1, 1, 1, 1);
        CHECK(!e.world && !e.wclamp && !e.attach_once && !e.obj && !e.cloth, "off");
        e = nps5_pl_eff(NPS5_PL_ENV, 1, 1, 1, 0, 1);
        CHECK(e.world && e.wclamp && !e.attach_once && e.obj && e.cloth, "env = launch switches");
        e = nps5_pl_eff(NPS5_PL_ENV, 0, 1, 1, 1, 1);
        CHECK(!e.world, "env SUBSTEP=0: world untouched");
        e = nps5_pl_eff(NPS5_PL_ENV, 1, 0, 1, 1, 0);
        CHECK(!e.world && !e.obj, "env WORLD=0");
    }
    CHECK(nps5_pl_obj_mask(0, 8) == 0xff && nps5_pl_obj_mask(0x104, 8) == 0x104 && nps5_pl_obj_mask(0, 64) == ~0ull,
          "obj mask");
    CHECK(nps5_pl_obj_mask(0, 0) == 0 && nps5_pl_obj_mask(0, -3) == 0, "obj mask without named slots");
    // ---- the dt clamp slot mask per live mode (dc_step): env = launch mask; clamp/split = launch mask, else the named
    // set; clamp-noobj/off = none. Synthetic masks: 8 named slots, auto slots 8.. (e.g. 2 hair slots 0x300), slot 39 =
    // a by-name-only slot (clothperiod)
    {
        const uint64_t hair = 0x300ull, byname = 1ull << 39, env = 0xffull | hair | byname;
        CHECK(nps5_pl_dc_mask(NPS5_PL_ENV, env, 8) == env && nps5_pl_dc_mask(NPS5_PL_ENV, 0, 8) == 0, "dc env");
        CHECK(nps5_pl_dc_mask(NPS5_PL_CLAMP, env, 8) == env && nps5_pl_dc_mask(NPS5_PL_SPLIT, env, 8) == env,
              "dc clamp/split keep the launch selection (hair + by-name slots stay)");
        CHECK(nps5_pl_dc_mask(NPS5_PL_CLAMP, 0, 8) == 0xff && nps5_pl_dc_mask(NPS5_PL_SPLIT, 0, 8) == 0xff,
              "dc clamp/split without a launch selection: the named set only");
        CHECK(!(nps5_pl_dc_mask(NPS5_PL_CLAMP, 0, 8) & (hair | byname)),
              "dc: auto and by-name slots never via the live key alone");
        CHECK(nps5_pl_dc_mask(NPS5_PL_CLAMP_NOOBJ, env, 8) == 0 && nps5_pl_dc_mask(NPS5_PL_OFF, env, 8) == 0,
              "dc clamp-noobj/off: no slot");
        CHECK(nps5_pl_dc_mask(7, env, 8) == env && nps5_pl_dc_mask(-9, env, 8) == env, "dc unknown mode = env");
        // an explicit launch selection is never widened by a live mode
        for (int m = NPS5_PL_ENV; m < NPS5_PL_COUNT; m++)
            CHECK((nps5_pl_dc_mask(m, hair, 8) & ~hair) == 0, "dc mode %s adds nothing to an explicit selection",
                  nps5_pl_name(m));
    }
    // ---- world plan: off = the original once with the frame dt, for every dt (no-op)
    {
        const float dts[] = {0.0f, -0.01f, 0.001f, 1.0f / 60, 0.04f, 0.0401f, 0.05f, 0.1f, 0.5f, NAN, INFINITY};
        const Nps5PlEff off = nps5_pl_eff(NPS5_PL_OFF, 1, 1, 1, 1, 1);
        for (size_t i = 0; i < sizeof dts / sizeof dts[0]; i++) {
            float s = 123;
            const int n = nps5_pl_world_plan(&off, dts[i], 25, 4, nps5_ps_steps, nps5_ps_clamp, &s);
            CHECK(n == 1 && (s == dts[i] || (isnan(s) && isnan(dts[i]))), "off plan dt %g: n %d step %g",
                  (double)dts[i], n, (double)s);
        }
        const Nps5PlEff cl = nps5_pl_eff(NPS5_PL_CLAMP, 1, 1, 1, 1, 1);
        float s = 0;
        CHECK(nps5_pl_world_plan(&cl, 0.05f, 25, 4, nps5_ps_steps, nps5_ps_clamp, &s) == 1 && fabsf(s - 0.04f) < 1e-7f,
              "clamp 50 ms -> 40 ms: %g", (double)s);
        CHECK(nps5_pl_world_plan(&cl, 0.03f, 25, 4, nps5_ps_steps, nps5_ps_clamp, &s) == 1 && s == 0.03f,
              "clamp short");
        const Nps5PlEff sp = nps5_pl_eff(NPS5_PL_SPLIT, 1, 1, 1, 1, 1);
        CHECK(nps5_pl_world_plan(&sp, 0.05f, 25, 4, nps5_ps_steps, nps5_ps_clamp, &s) == 2 && s == 0.025f,
              "split 50 ms");
        CHECK(nps5_pl_world_plan(&sp, 0.5f, 25, 4, nps5_ps_steps, nps5_ps_clamp, &s) == 4 && s == 0.125f, "split cap");
        CHECK(nps5_pl_world_plan(&sp, 0.03f, 25, 4, nps5_ps_steps, nps5_ps_clamp, &s) == 1 && s == 0.03f,
              "split short");
    }
    // ---- mode switch at a frame boundary: a key press between two checks applies at the next due step's entry, and
    // every call of one step runs with that step's snapshot
    {
        Model m = {NPS5_PL_ENV, 0};
        float calls[64];
        int nc = 0, sm[12];
        const float dt = 0.05f; // 20 fps: clamp = 1 x 40 ms, split = 2 x 25 ms
        int first_split = -1;
        for (int wn = 0; wn < 12; wn++) {
            // the file: launch state seq 0 (clamp) until step 2, then the press to split (seq 1) is on disk
            const int pressed = wn >= 2;
            const int before = nc;
            const int n = model_step(&m, (uint64_t)wn, 4, 1, pressed ? 1 : 0, pressed ? NPS5_PL_SPLIT : NPS5_PL_CLAMP,
                                     dt, calls, &nc, &sm[wn]);
            for (int k = before; k < nc; k++)
                CHECK(calls[k] == (sm[wn] == NPS5_PL_SPLIT ? 0.025f : 0.04f), "step %d call dt %g (mode %s)", wn,
                      (double)calls[k], nps5_pl_name(sm[wn]));
            CHECK(n == (sm[wn] == NPS5_PL_SPLIT ? 2 : 1), "step %d calls %d", wn, n);
            if (sm[wn] == NPS5_PL_SPLIT && first_split < 0) first_split = wn;
        }
        CHECK(sm[0] == NPS5_PL_ENV && sm[3] == NPS5_PL_ENV, "seq 0 keeps env until the switch: %d %d", sm[0], sm[3]);
        CHECK(first_split == 4, "the switch applies at the first due step after the press (4): %d", first_split);
        for (int wn = 4; wn < 12; wn++)
            CHECK(sm[wn] == NPS5_PL_SPLIT, "stays split at %d", wn);
        // an invalid file (other process / torn) changes nothing
        const int keep = m.mode;
        int dummy;
        model_step(&m, 16, 4, 0, 9, NPS5_PL_OFF, dt, calls, &nc, &dummy);
        CHECK(m.mode == keep, "invalid file ignored");
        // then off: one call with the frame dt (no-op)
        nc = 0;
        model_step(&m, 20, 4, 1, 2, NPS5_PL_OFF, dt, calls, &nc, &dummy);
        CHECK(dummy == NPS5_PL_OFF && nc == 1 && calls[0] == dt, "off = one call, frame dt");
    }
    // ---- default path
    {
        char p[64];
        CHECK(nps5_pl_path(p, sizeof p, NULL, "/var/t/", 42) == 0 && !strcmp(p, "/var/t/nps5_physlive_42"), "%s", p);
        CHECK(nps5_pl_path(p, sizeof p, "", "/var/t", 42) == 0 && !strcmp(p, "/var/t/nps5_physlive_42"), "%s", p);
        CHECK(nps5_pl_path(p, sizeof p, NULL, NULL, 7) == 0 && !strcmp(p, "/tmp/nps5_physlive_7"), "%s", p);
        CHECK(nps5_pl_path(p, sizeof p, "/x/state", "/var/t", 7) == 0 && !strcmp(p, "/x/state"), "%s", p);
        char small[8];
        CHECK(nps5_pl_path(small, sizeof small, "/long/path/x", NULL, 7) == -1, "too long");
    }
    // object-path poll (titles with no world shim, PPSA01325): due on the first call, then once per period
    {
        uint64_t last = 0;
        CHECK(nps5_pl_time_due(1000, &last, 250) == 1 && last == 1000, "first call due");
        CHECK(nps5_pl_time_due(1100, &last, 250) == 0 && last == 1000, "inside period");
        CHECK(nps5_pl_time_due(1249, &last, 250) == 0, "just inside period");
        CHECK(nps5_pl_time_due(1250, &last, 250) == 1 && last == 1250, "period over");
        CHECK(nps5_pl_time_due(900, &last, 250) == 1 && last == 900, "clock back: due, restarts");
        last = 0;
        CHECK(nps5_pl_time_due(0, &last, 250) == 1 && last == 1, "time 0 still arms");
        CHECK(nps5_pl_dc_polls(1, 0) == 1, "key on, no world shim: object path polls");
        CHECK(nps5_pl_dc_polls(1, 5) == 0, "world shim ran: it keeps polling, object path does not");
        CHECK(nps5_pl_dc_polls(0, 0) == 0, "key off: nothing polls");
    }
    // PPSA01325 cycle on its object clamps only (launch mask = bigleafplant (slot 0) + auto slots 8, 9)
    {
        const uint64_t env = 1ull | (1ull << 8) | (1ull << 9);
        const int cyc[] = {NPS5_PL_CLAMP, NPS5_PL_SPLIT, NPS5_PL_CLAMP_NOOBJ, NPS5_PL_OFF};
        const uint64_t want[] = {env, env, 0, 0};
        for (int i = 0; i < 4; i++)
            CHECK(nps5_pl_dc_mask(cyc[i], env, 8) == want[i], "PPSA01325 mode %s mask", nps5_pl_name(cyc[i]));
        CHECK(nps5_pl_dc_mask(NPS5_PL_ENV, env, 8) == env, "before a key press: launch mask");
        CHECK(nps5_pl_dc_mask(NPS5_PL_ENV, 0, 8) == 0, "launch word 0 (baseline) stays off without a press");
    }
    if (fails) {
        printf("physlive_unit: %d FAILED\n", fails);
        return 1;
    }
    printf("physlive_unit: all passed\n");
    return 0;
}
