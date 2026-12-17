// Host test of the [framerate] decision logic (pkg/runtime/modules/libSceAnyPS5/nps5_framerate_logic.h). Build/run: tools/framerate_unit.sh
#include "../../pkg/runtime/modules/libSceAnyPS5/nps5_framerate_logic.h"
#include "ratchet_traces.h"
#include <stdio.h>
#include <unistd.h>
static int fails;
#define CHECK(c, ...) do { if (!(c)) { fails++; printf("FAIL %s:%d: ", __FILE__, __LINE__); printf(__VA_ARGS__); printf("\n"); } } while (0)
static uint64_t T;
// run n frames of dt_ms each; frozen flag fixed; returns rewrites that happened
static int run(Nps5Fr *f, int n, double dt_ms, int frozen) {
  int rw = 0; double w;
  for (int i = 0; i < n; i++) { T += (uint64_t)(dt_ms * 1e6); rw += nps5_fr_step(f, T, frozen, &w); }
  return rw;
}
static void init(Nps5Fr *f) { nps5_fr_defaults(f, 20, 60); f->cur = f->ema = 60; T = 1000000000ull; f->last_ns = T; }
// Guest flip intervals (ms) from the flight recordings of BEST runs rebest_a1/a2 (bunched: short/long pairs) and the rebased
// lib's rebest_b1/b2 (even), work/ppsa21564/boot/logs/rebest_*.0.sigterm.flightrec, Sky Garden, 2026-11-20.
static const double TR_A1[] = {15.5, 54.1, 82.5, 44.6, 33.7, 15.6, 87.0, 38.9, 33.6, 16.8,  105.1,
                               42.3, 32.6, 15.7, 71.8, 74.7, 42.8, 35.9, 54.8, 32.3, 14.9,  104.0,
                               42.1, 34.5, 57.8, 32.8, 15.7, 95.2, 36.6, 34.7, 16.1, 100.9, 39.1};
static const double TR_A2[] = {34.3, 35.9, 20.4, 65.3, 24.5, 37.0, 30.3, 33.3, 61.5, 25.5, 36.2, 32.2, 61.5,
                               18.9, 36.9, 31.1, 66.5, 11.9, 40.4, 36.9, 40.9, 63.5, 22.6, 62.1, 18.0, 38.4,
                               70.5, 24.9, 52.6, 11.8, 37.8, 62.7, 8.8,  73.0, 14.7, 40.8, 59.8, 14.0, 39.8,
                               59.4, 11.0, 42.9, 64.3, 15.5, 63.5, 11.6, 39.1, 63.4, 12.6};
static const double TR_B1[] = {49.4, 43.7, 162.5, 44.7, 51.6, 47.4, 51.6, 47.0, 52.5, 46.3, 47.5, 50.9, 47.5,
                               49.1, 50.9, 61.3,  55.8, 58.1, 54.8, 48.9, 53.5, 47.1, 51.5, 43.9, 47.3, 44.6,
                               48.4, 47.2, 49.1,  43.7, 47.0, 45.6, 51.7, 54.0, 49.8, 54.1, 54.1};
static const double TR_B2[] = {36.9, 37.3, 34.6, 34.7, 34.1, 39.0, 41.3, 75.7, 36.0, 36.2, 34.4, 35.2,
                               34.9, 36.6, 37.8, 34.5, 32.9, 31.6, 31.0, 31.5, 33.8, 34.4, 35.7, 36.3,
                               34.5, 34.2, 36.0, 35.2, 34.1, 37.7, 33.8, 35.1, 37.2, 37.5, 35.2, 37.3,
                               35.4, 35.1, 37.4, 34.4, 34.1, 36.2, 34.5, 36.0, 36.0};
// upwin_b_nim1 (rebased lib + KYTY_NATIVE_INDIRECT_MESH=1), last 2 s of the run: even again, 17 fps (below the clamp).
static const double TR_N1[] = {50.1, 54.6, 53.5, 56.2, 66.6, 46.7, 58.0, 55.8, 56.8, 58.3, 115.3,
                               59.6, 56.6, 56.7, 59.9, 56.6, 57.8, 55.3, 57.6, 57.2, 54.8, 55.4,
                               56.8, 55.5, 54.4, 54.9, 53.7, 56.1, 54.7, 53.5, 55.3, 55.5, 53.5};
#define TRN(a) (int)(sizeof a / sizeof *a)
// Replays a trace (cycled) for `secs` seconds of wall time from a block of 60, unfrozen; returns the real flip rate. The block
// (f->cur) is what the game steps by: game speed = real / block.
static double run_trace(Nps5Fr *f, const double *tr, int n, double secs) {
    double w, sum = 0;
    int k = 0;
    for (double t = 0; t < secs * 1000; k++) {
        const double d = tr[k % n];
        T += (uint64_t)(d * 1e6);
        t += d;
        sum += d;
        nps5_fr_step(f, T, 0, &w);
    }
    return 1000.0 * k / sum;
}
static double clampd(double v, double lo, double hi) { return v < lo ? lo : v > hi ? hi : v; }
static void trace_case(const char *name, const double *tr, int n) {
    Nps5Fr f;
    init(&f);
    const double real = run_trace(&f, tr, n, 60), want = clampd(real, 20, 60);
    printf("trace %s: real %.1f fps, block %.1f, game speed %.0f %% (ema %.1f, %u rewrites)\n", name, real, f.cur,
           100 * real / f.cur, f.ema, f.rewrites);
    // the block must sit within the 5 % band (+1 fps of EMA wobble) of the real rate, clamped to 20..60
    CHECK(fabs(f.cur - want) <= 0.05 * want + 1.0,
          "trace %s: block %.1f, real %.1f fps (clamped %.1f): game speed %.0f %%", name, f.cur, real, want,
          100 * real / f.cur);
}

// apesoft: per-level floor + live clamp. Synthetic scene names only.
static void test_level_clamp(void) {
    const char *tab = "hero_ape_escape=30,other_level=45";
    CHECK(nps5_fr_level_floor(tab, "hero_ape_escape", 20) == 30, "listed level floor");
    CHECK(nps5_fr_level_floor(tab, "other_level", 20) == 45, "second entry");
    CHECK(nps5_fr_level_floor(tab, "hub_crashsite", 20) == 20, "unlisted level must keep the configured floor");
    CHECK(nps5_fr_level_floor(tab, "hero_ape", 20) == 20 && nps5_fr_level_floor(tab, "hero_ape_escape_2", 20) == 20,
          "prefix is not a match");
    CHECK(nps5_fr_level_floor(tab, "", 20) == 20 && nps5_fr_level_floor(tab, NULL, 20) == 20, "no scene");
    CHECK(nps5_fr_level_floor(NULL, "hero_ape_escape", 20) == 20 &&
              nps5_fr_level_floor("", "hero_ape_escape", 25) == 25,
          "no table = other titles unchanged");
    static const char *bad[] = {"x",      "=30",   "a=",         "a=0",  "a=241",    "a=30x",
                                "a b=30", "a=30,", "a=30,,b=40", "a=-5", "lvl/x=30", "a=nan"};
    for (unsigned i = 0; i < sizeof bad / sizeof *bad; i++)
        CHECK(nps5_fr_level_floor(bad[i], "a", 20) == -2, "malformed table '%s' accepted", bad[i]);
    double lo = -1, hi = -1;
    CHECK(nps5_fr_live_parse("30\n", &lo, &hi) == 1 && lo == 30 && hi == -1, "live floor only");
    lo = hi = -1;
    CHECK(nps5_fr_live_parse("20 20", &lo, &hi) == 1 && lo == 20 && hi == 20, "live pin");
    lo = hi = -1;
    CHECK(nps5_fr_live_parse(" 30-60\n", &lo, &hi) == 1 && lo == 30 && hi == 60, "live range");
    static const char *lbad[] = {"", "\n", "abc", "0", "241", "60 30", "30 x", "30 40 50", "30-", "-5"};
    for (unsigned i = 0; i < sizeof lbad / sizeof *lbad; i++) {
        lo = hi = -7;
        CHECK(nps5_fr_live_parse(lbad[i], &lo, &hi) == 0 && lo == -7 && hi == -7, "bad live text '%s' accepted",
              lbad[i]);
    }
    CHECK(nps5_fr_live_parse(NULL, &lo, &hi) == 0, "NULL live text");
    // effective clamp: file wins, then level table, then the configured one
    nps5_fr_effective(tab, "hero_ape_escape", 20, 60, -1, -1, &lo, &hi);
    CHECK(lo == 30 && hi == 60, "eff level");
    nps5_fr_effective(tab, "hub_crashsite", 20, 60, -1, -1, &lo, &hi);
    CHECK(lo == 20 && hi == 60, "eff other level");
    nps5_fr_effective(tab, "hero_ape_escape", 20, 60, 60, 60, &lo, &hi);
    CHECK(lo == 60 && hi == 60, "eff file pin");
    nps5_fr_effective(tab, "hero_ape_escape", 20, 60, 25, -1, &lo, &hi);
    CHECK(lo == 25 && hi == 60, "eff file floor below the level floor still wins");
    nps5_fr_effective(tab, "other_level", 20, 40, -1, -1, &lo, &hi);
    CHECK(lo == 40 && hi == 40, "floor limited to max");
    nps5_fr_effective("garbage", "hero_ape_escape", 20, 60, -1, -1, &lo, &hi);
    CHECK(lo == 20 && hi == 60, "malformed table = configured");

    // synthetic session: hub at 15 fps (block at the 20 floor) -> level open (floor 30, immediate) -> 15 fps in the level
    // (block stays 30) -> an unlisted level (floor 20 again, block follows down after the hysteresis) -> back.
    Nps5Fr f;
    double w = 0;
    init(&f);
    run(&f, 300, 1000.0 / 15, 0);
    CHECK(f.cur == 20, "hub: block at the floor (cur %.1f)", f.cur);
    nps5_fr_effective(tab, "hero_ape_escape", 20, 60, -1, -1, &lo, &hi);
    CHECK(nps5_fr_set_clamp(&f, lo, hi, &w) == 1 && w == 30 && f.cur == 30,
          "level open must raise the block at once (w %.1f)", w);
    CHECK(nps5_fr_set_clamp(&f, lo, hi, &w) == 0, "same clamp again must not rewrite");
    const uint32_t r0 = f.rewrites;
    run(&f, 600, 1000.0 / 15, 0);
    CHECK(f.cur == 30 && f.rewrites == r0, "in level at 15 fps: block must stay at 30 (cur %.1f, %u rewrites)", f.cur,
          f.rewrites - r0);
    run(&f, 60, 1000.0 / 15, 1); // a video freeze inside the level keeps 30
    run(&f, 300, 1000.0 / 15, 0);
    CHECK(f.cur == 30, "after a video in the level (cur %.1f)", f.cur);
    nps5_fr_effective(tab, "hub_crashsite", 20, 60, -1, -1, &lo, &hi);
    CHECK(nps5_fr_set_clamp(&f, lo, hi, &w) == 0 && f.lo == 20,
          "leaving lowers the floor without an immediate rewrite");
    run(&f, 300, 1000.0 / 15, 0);
    CHECK(f.cur == 20, "after leaving: block back at 20 (cur %.1f)", f.cur);
    // fast machine in the level: real 45 fps is above the 30 floor -> the block follows the real rate, not the floor
    init(&f);
    nps5_fr_effective(tab, "hero_ape_escape", 20, 60, -1, -1, &lo, &hi);
    nps5_fr_set_clamp(&f, lo, hi, &w);
    run(&f, 900, 1000.0 / 45, 0);
    CHECK(fabs(f.cur - 45) <= 3, "45 fps in the level: block follows the real rate (cur %.1f)", f.cur);
    // live pin 20..20 at 25 fps (M5 at the laptop's step): immediate, held
    init(&f);
    run(&f, 300, 1000.0 / 25, 0);
    CHECK(nps5_fr_set_clamp(&f, 20, 20, &w) == 1 && f.cur == 20, "pin 20 (cur %.1f)", f.cur);
    run(&f, 300, 1000.0 / 25, 0);
    CHECK(f.cur == 20, "pin holds at 25 fps (cur %.1f)", f.cur);
    CHECK(nps5_fr_set_clamp(&f, 60, 60, &w) == 1 && f.cur == 60, "pin 60");
    run(&f, 300, 1000.0 / 25, 0);
    CHECK(f.cur == 60, "pin 60 holds at 25 fps (cur %.1f)", f.cur);
    CHECK(nps5_fr_set_clamp(&f, 90, 60, &w) == 0 && f.lo == 60, "lo above hi is limited");
}

// apefloor hotkey: cycle + interaction with the level table and the live file. Synthetic scene names only.
static void test_hotkey(void) {
    CHECK(nps5_fr_hotkey_cfg(NULL) == 0 && nps5_fr_hotkey_cfg("") == 0 && nps5_fr_hotkey_cfg("0") == 0,
          "hotkey off by default");
    CHECK(nps5_fr_hotkey_cfg("1") == 30 && nps5_fr_hotkey_cfg("25") == 25 && nps5_fr_hotkey_cfg("240") == 240,
          "hotkey cfg");
    CHECK(nps5_fr_hotkey_cfg("19") == 0 && nps5_fr_hotkey_cfg("241") == 0 && nps5_fr_hotkey_cfg("x") == 0 &&
              nps5_fr_hotkey_cfg("30x") == 0 && nps5_fr_hotkey_cfg("-30") == 0,
          "hotkey cfg junk");
    {
        unsigned long long last = 0;
        CHECK(nps5_fr_hotkey_accept(&last, 1000000000ull) == 1, "first press accepted");
        CHECK(nps5_fr_hotkey_accept(&last, 1100000000ull) == 0, "second handler 100 ms later dropped");
        CHECK(nps5_fr_hotkey_accept(&last, 1240000000ull) == 0,
              "still inside the window (measured from the accepted press, 240 ms)");
        CHECK(nps5_fr_hotkey_accept(&last, 1300000000ull) == 1, "a press 300 ms later accepted");
        CHECK(nps5_fr_hotkey_accept(&last, 1200000000ull) == 1, "clock going backwards is accepted, not stuck");
    }
    { // the claim loop must terminate (a spinning window thread hung the game, apediag_local_2): alarm kills a regression
        alarm(10);
        _Atomic unsigned long long last = 0;
        CHECK(nps5_fr_hotkey_claim(&last, 5000000000ull) == 1 && atomic_load(&last) == 5000000000ull,
              "claim: first press accepted and stored");
        CHECK(nps5_fr_hotkey_claim(&last, 5100000000ull) == 0 && atomic_load(&last) == 5000000000ull,
              "claim: second handler dropped, stamp kept");
        CHECK(nps5_fr_hotkey_claim(&last, 5400000000ull) == 1 && atomic_load(&last) == 5400000000ull,
              "claim: later press accepted (old stamp > 250 ms)");
        alarm(0);
    }
    int s = 0, seq[7];
    for (int i = 0; i < 7; i++) {
        s = nps5_fr_hotkey_next(s);
        seq[i] = s;
    }
    CHECK(seq[0] == 1 && seq[1] == 2 && seq[2] == 1 && seq[3] == 2 && seq[5] == 2 && seq[6] == 1,
          "toggle: default -> floor -> off -> floor -> off");
    CHECK(nps5_fr_hotkey_next(-1) == 1 && nps5_fr_hotkey_next(9) == 1, "bad state -> floor");
    const char *tab = "lvl_a=45";
    double lo, hi;
    for (int st = 0; st < 3; st++) {
        nps5_fr_effective_hk(NULL, "x", 20, 60, -1, -1, st, 30, &lo, &hi);
        CHECK(lo == (st == 1 ? 30 : 20) && hi == 60, "plain clamp state %d (lo %.0f)", st, lo);
    }
    // state 0 = exactly the old behaviour (table, file)
    nps5_fr_effective_hk(tab, "lvl_a", 20, 60, -1, -1, 0, 30, &lo, &hi);
    CHECK(lo == 45 && hi == 60, "state 0 keeps the level table");
    nps5_fr_effective_hk(tab, "lvl_a", 20, 60, 25, 25, 0, 30, &lo, &hi);
    CHECK(lo == 25 && hi == 25, "state 0 keeps the live file");
    // state 1 beats table and file; state 2 ignores both
    nps5_fr_effective_hk(tab, "lvl_a", 20, 60, 25, 25, 1, 30, &lo, &hi);
    CHECK(lo == 30 && hi == 60, "floor beats file and table");
    nps5_fr_effective_hk(tab, "lvl_a", 20, 60, 25, 25, 2, 30, &lo, &hi);
    CHECK(lo == 20 && hi == 60, "off = base clamp");
    nps5_fr_effective_hk(tab, "lvl_a", 20, 40, -1, -1, 1, 50, &lo, &hi);
    CHECK(lo == 40 && hi == 40, "floor limited to the max");
    nps5_fr_effective_hk(tab, "lvl_a", 20, 60, -1, -1, 1, 0, &lo, &hi);
    CHECK(lo == 45, "no hotkey fps = ignored");
    // synthetic session: 15 fps real; floor on -> block raised at once; off -> block falls back after the hysteresis
    Nps5Fr f;
    double w = 0;
    init(&f);
    run(&f, 300, 1000.0 / 15, 0);
    CHECK(f.cur == 20, "start at base floor");
    nps5_fr_effective_hk(NULL, "x", 20, 60, -1, -1, 1, 30, &lo, &hi);
    CHECK(nps5_fr_set_clamp(&f, lo, hi, &w) == 1 && w == 30 && f.cur == 30, "hotkey floor raises the block at once");
    run(&f, 300, 1000.0 / 15, 0);
    CHECK(f.cur == 30, "block stays at 30 (cur %.1f)", f.cur);
    nps5_fr_effective_hk(NULL, "x", 20, 60, -1, -1, 2, 30, &lo, &hi);
    CHECK(nps5_fr_set_clamp(&f, lo, hi, &w) == 0, "off does not rewrite at once");
    run(&f, 600, 1000.0 / 15, 0);
    CHECK(f.cur == 20, "block follows back to the base floor (cur %.1f)", f.cur);
}
// meshfix 2026-12-13: a game that runs at most ~1.14 x its block's rate (ASTRO: title 35.9 fps on a block of 31.4, hub 32.3
// on 28.8; GPU half idle both times). fps = min(capacity, bind x block). Simulates `secs` from the block `b0`, the first
// `frozen_s` seconds frozen with code `fz`; returns the seconds until the block is within 10 % of the capacity (-1: never),
// the mean game speed (real / block) through *speed and the rewrites through *rw.
static unsigned g_late_rw; // rewrites after the first 20 s
static double bound_game(double up, double b0, double cap, double frozen_s, int fz, double secs, double *speed,
                         unsigned *rw, double *end_fps) {
    Nps5Fr f;
    init(&f);
    f.up_gain = up;
    f.cur = f.ema = b0;
    f.period = 1.0 / b0;
    f.frames = 100;
    double w, t = 0, reached = -1, sp = 0, fps = 0;
    int n = 0;
    unsigned at20 = 0;
    g_late_rw = 0;
    while (t < secs) {
        fps = cap < 1.14 * f.cur ? cap : 1.14 * f.cur;
        const double d = 1000.0 / fps;
        T += (uint64_t)(d * 1e6);
        t += d / 1000.0;
        sp += fps / f.cur;
        n++;
        double nw;
        if (nps5_fr_step(&f, T, t < frozen_s ? fz : 0, &nw)) w = nw;
        if (reached < 0 && f.cur >= 0.9 * cap && fps >= 0.9 * cap) reached = t;
        if (t < 20) at20 = f.rewrites;
    }
    g_late_rw = f.rewrites - at20;
    (void)w;
    *speed = sp / n;
    *rw = f.rewrites;
    *end_fps = fps;
    return reached;
}
static void test_bound_game(void) {
    double sp, end;
    unsigned rw;
    // hub: block 28.8 from the load's dip, 10 s of phase freezes (prefetch scene opens), the GPU could do 44
    const double old_hub = bound_game(0, 28.756, 44, 10, 2, 60, &sp, &rw, &end);
    printf("bound game, hub: old %.1f s to 90 %% of 44 fps (game speed %.0f %%, %u rewrites)\n", old_hub, 100 * sp, rw);
    CHECK(old_hub < 0 || old_hub > 12, "negative control: the old estimator should take > 12 s at the hub (%.1f)",
          old_hub);
    const double new_hub = bound_game(1.15, 28.756, 44, 10, 2, 60, &sp, &rw, &end);
    printf("bound game, hub: up %.1f s (game speed %.0f %%, %u rewrites, end %.1f fps)\n", new_hub, 100 * sp, rw, end);
    CHECK(new_hub >= 0 && new_hub < 3, "up: hub took %.1f s", new_hub);
    CHECK(sp > 0.9 && sp < 1.15 && rw <= 6 && g_late_rw == 0 && end >= 43, "up: hub speed %.2f rewrites %u end %.1f",
          sp, rw, end);
    // mana tree: a stall + hold pulled the block to 27.9 (no freeze), the GPU could do 50
    const double old_mana = bound_game(0, 27.9, 50, 0, 0, 60, &sp, &rw, &end);
    const double new_mana = bound_game(1.15, 27.9, 50, 0, 0, 60, &sp, &rw, &end);
    printf("bound game, mana: old %.1f s, up %.1f s (speed %.0f %%, %u rewrites)\n", old_mana, new_mana, 100 * sp, rw);
    CHECK(old_mana > 5, "negative control: old mana %.1f s", old_mana);
    CHECK(new_mana >= 0 && new_mana < 3 && rw <= 6 && g_late_rw == 0, "up: mana %.1f s, %u rewrites (%u late)",
          new_mana, rw, g_late_rw);
    // a video freeze (1) is not measured: no move while it lasts
    bound_game(1.15, 30, 60, 30, 1, 29, &sp, &rw, &end);
    CHECK(rw == 0, "up moved the block during a video (%u rewrites)", rw);
    // a game that really is slow (capacity 30) from a block of 60: down once, no up-down cycling afterwards
    bound_game(1.15, 60, 30, 0, 0, 60, &sp, &rw, &end);
    printf("bound game, slow 30 fps from 60: speed %.0f %%, %u rewrites\n", 100 * sp, rw);
    CHECK(rw <= 3 && g_late_rw == 0 && sp > 0.85, "slow game: %u rewrites (%u after 20 s), speed %.2f", rw, g_late_rw,
          sp);
    // a block that fits (capacity 44, block 44): nothing to do
    bound_game(1.15, 44, 44, 0, 0, 60, &sp, &rw, &end);
    CHECK(rw == 0, "steady: %u rewrites", rw);
    // the recorded traces with the word on: the block still sits in the band (a game that does not follow its block)
    const struct {
        const char *n;
        const double *t;
        int k;
    } tr[] = {{"A1", TR_A1, TRN(TR_A1)},
              {"A2", TR_A2, TRN(TR_A2)},
              {"B1", TR_B1, TRN(TR_B1)},
              {"B2", TR_B2, TRN(TR_B2)},
              {"N1", TR_N1, TRN(TR_N1)}};
    for (unsigned i = 0; i < sizeof tr / sizeof *tr; i++) {
        Nps5Fr f;
        init(&f);
        f.up_gain = 1.15;
        const double real = run_trace(&f, tr[i].t, tr[i].k, 60), want = clampd(real, 20, 60);
        CHECK(fabs(f.cur - want) <= 0.05 * want + 1.0, "up, trace %s: block %.1f real %.1f (%u rewrites)", tr[i].n,
              f.cur, real, f.rewrites);
    }
    // the word
    Nps5Fr f;
    nps5_fr_defaults(&f, 20, 60);
    CHECK(nps5_fr_up_cfg(&f, NULL) == 0 && f.up_gain == 0, "unset = off");
    CHECK(nps5_fr_up_cfg(&f, "1") == 0 && f.up_gain == 1.15, "1 = 1.15");
    CHECK(nps5_fr_up_cfg(&f, "1.3") == 0 && f.up_gain == 1.3, "1.3");
    CHECK(nps5_fr_up_cfg(&f, "0") == 0 && f.up_gain == 0, "0 = off");
    CHECK(nps5_fr_up_cfg(&f, "3") == 1 && nps5_fr_up_cfg(&f, "x") == 1 && nps5_fr_up_cfg(&f, "1.01") == 1 &&
              f.up_gain == 0,
          "junk ignored");
}

// meshdesign 2026-12-13 4.3: NPS5_FRAMERATE_VIDEO=scene and NPS5_FRAMERATE_UP_PROBE=1.
// Capacity (fps the GPU could deliver: 1000 / (gpu_ms + 1.6), at most 60) of the psm8 USER playtest's sky_aztec level, one
// value per 100 frames, from the [psm] perf lines (release_play_psm8meshfix_astro_1212-1444, 2026-12-12).
static const double CAP_PSM8[] = {35.1, 36.1, 41.9, 47.4, 46.6, 43.1, 35.2, 48.3, 44.1, 41.8, 38.3, 44.3, 44.1, 44.5,
                                  42.9, 45.2, 42.2, 42.6, 42.6, 42.8, 40.6, 27.0, 42.3, 47.5, 48.0, 48.1, 48.2, 48.5,
                                  47.8, 47.9, 48.0, 48.0, 48.1, 48.2, 48.6, 48.2, 48.2, 48.4, 48.8, 48.7, 48.6, 48.6,
                                  48.6, 49.1, 49.0, 48.5, 49.2, 48.9, 48.9, 48.8, 49.0, 49.2, 49.2, 48.9, 49.4, 49.3,
                                  49.2, 49.5, 49.5, 49.2, 49.5, 49.3, 49.2, 49.6, 49.4, 49.0, 48.9, 48.5, 48.2};
static uint32_t g_rng = 12345;
static double noise(double pct) { // uniform in [-pct, +pct] %, deterministic
    g_rng = g_rng * 1664525u + 1013904223u;
    return 1.0 + pct / 100.0 * (2.0 * ((g_rng >> 8) / 16777216.0) - 1.0);
}
typedef struct {
    double secs, speed_mean, frac93, min_speed_100; // frac93 = share of frames at >= 93 % game speed
    unsigned rewrites, n85; // n85 = 100-frame windows under 85 % game speed
    unsigned n93_up; // 100-frame windows under 93 % with an upward move in it or the one before
    double lost_up_s; // game time lost (s) within 1.5 s after an upward move (overshoot)
    double block_end, fps_end, reached; // reached = first time the block is >= 0.9 x capacity (-1 never)
    unsigned n_fast; // 100-frame windows over 103 % game speed (fps / block, not capped at 1)
    unsigned n_win, n_in3; // 100-frame windows; those whose mean fps is within +-3 % of the block
    double err_mean; // mean |game speed - 1| per frame (not capped)
} BoundRes;
// A game bound to ~1.14 x its block (as bound_game), capacity from a table (one value per `per` frames, cycled; n = 1 for a
// constant) with +-noise_pct per frame; frozen code fz for the first frozen_s seconds.
static BoundRes bound_run(const Nps5Fr *cfg, double b0, const double *cap, int ncap, int per, double noise_pct,
                          double frozen_s, int fz, double secs) {
    Nps5Fr f = *cfg;
    f.cur = f.ema = b0;
    f.period = 1.0 / b0;
    f.frames = 100;
    T = 1000000000ull;
    f.last_ns = T;
    g_rng = 12345;
    BoundRes r = {0};
    r.reached = -1;
    r.min_speed_100 = 9;
    double t = 0, w, sp = 0, win = 0, rawwin = 0, last_up = -9;
    int n = 0, n93 = 0, wn = 0, up_here = 0, up_prev = 0;
    while (t < secs) {
        const double c = cap[(n / per) % ncap] * noise(noise_pct);
        const double fps = c < 1.14 * f.cur ? c : 1.14 * f.cur;
        const double d = 1000.0 / fps;
        T += (uint64_t)(d * 1e6);
        t += d / 1000.0;
        const double s = fps / f.cur > 1 ? 1 : fps / f.cur;
        const double sr = fps / f.cur;
        r.err_mean += fabs(sr - 1);
        rawwin += sr;
        sp += s;
        n93 += s >= 0.93;
        win += s;
        if (t - last_up < 1.5) r.lost_up_s += (1 - s) / fps;
        if (++wn == 100) {
            if (win / 100 < r.min_speed_100) r.min_speed_100 = win / 100;
            r.n85 += win / 100 < 0.85;
            r.n_fast += rawwin / 100 > 1.03;
            r.n_win++;
            r.n_in3 += fabs(rawwin / 100 - 1) <= 0.03;
            rawwin = 0;
            r.n93_up += win / 100 < 0.93 && (up_here || up_prev);
            up_prev = up_here;
            up_here = 0;
            win = 0;
            wn = 0;
        }
        n++;
        const double before = f.cur;
        if (nps5_fr_step(&f, T, t < frozen_s ? fz : 0, &w) && w > before) {
            last_up = t;
            up_here = 1;
        }
        if (r.reached < 0 && f.cur >= 0.9 * cap[(n / per) % ncap]) r.reached = t;
        r.fps_end = fps;
    }
    r.secs = t;
    r.speed_mean = sp / n;
    r.frac93 = (double)n93 / n;
    r.err_mean /= n;
    r.rewrites = f.rewrites;
    r.block_end = f.cur;
    return r;
}
static Nps5Fr cfg_of(double up, int probe, int scene) {
    Nps5Fr f;
    init(&f);
    f.up_gain = up;
    f.probe = probe;
    f.video_scene = scene;
    return f;
}
// The freeze code a frame gets from one playing player under VIDEO=all / scene (as nps5_framerate_frozen does).
static int video_code(int scene, int looped, unsigned long long played_ms, unsigned long long max_ms) {
    return scene ? (nps5_fr_video_player_freezes(looped, played_ms, max_ms) ? 1 : 0) : 1;
}
// A player in a level at 30..60 fps: returns the block after `secs` seconds of a looped (or not) video from block b0.
static double video_run(int scene, int up, int looped_after_ms, double b0, double cap, double secs,
                        unsigned long long max_ms, unsigned *rw) {
    Nps5Fr f = cfg_of(up ? 1.15 : 0, 0, scene);
    f.cur = f.ema = b0;
    f.period = 1.0 / b0;
    f.frames = 100;
    T = 1000000000ull;
    f.last_ns = T;
    double t = 0, w;
    while (t < secs) {
        const double fps = cap < 1.14 * f.cur ? cap : 1.14 * f.cur;
        T += (uint64_t)(1e9 / fps);
        t += 1.0 / fps;
        const int looped = looped_after_ms >= 0 && t * 1000 >= looped_after_ms;
        nps5_fr_step(&f, T, video_code(scene, looped, (unsigned long long)(t * 1000), max_ms), &w);
    }
    *rw = f.rewrites;
    return f.cur;
}
static void test_video_scene(void) {
    unsigned rw;
    // the rule itself
    CHECK(nps5_fr_video_player_freezes(0, 0, 120000) && nps5_fr_video_player_freezes(0, 119999, 120000),
          "first play freezes");
    CHECK(!nps5_fr_video_player_freezes(1, 10, 120000), "a looped player must not freeze");
    CHECK(!nps5_fr_video_player_freezes(0, 120000, 120000), "an over-long player must not freeze");
    CHECK(nps5_fr_video_player_freezes(0, 999999999ull, 0), "max 0 = no cap");
    {
        Nps5Fr f;
        nps5_fr_defaults(&f, 20, 60);
        CHECK(nps5_fr_video_cfg(&f, NULL) == 0 && f.video_scene == 0, "unset = all");
        CHECK(nps5_fr_video_cfg(&f, "all") == 0 && f.video_scene == 0, "all");
        CHECK(nps5_fr_video_cfg(&f, "scene") == 0 && f.video_scene == 1, "scene");
        CHECK(nps5_fr_video_cfg(&f, "Scene") == 1 && f.video_scene == 0, "junk = all");
        CHECK(nps5_fr_probe_cfg(&f, NULL) == 0 && f.probe == 0 && nps5_fr_probe_cfg(&f, "1") == 0 && f.probe == 1,
              "probe cfg");
        CHECK(nps5_fr_probe_cfg(&f, "2") == 1 && f.probe == 0 && nps5_fr_probe_cfg(&f, "0") == 0 && f.probe == 0,
              "probe junk");
    }
    // a_looping_video_does_not_freeze: the wall video loops after 6 s; capacity 60, block 48 -> 60 within 2 s of the loop
    double b = video_run(1, 1, 6000, 48, 60, 8, 120000, &rw);
    printf("video=scene, looping video: block %.1f after 8 s (%u rewrites)\n", b, rw);
    CHECK(b >= 59.9, "looping video, scene: block %.1f (want 60 within 2 s of the loop)", b);
    // and without UP the normal (slow) measurement follows down when the GPU is the limit (capacity 40): both directions
    b = video_run(1, 0, 6000, 48, 40, 20, 120000, &rw);
    CHECK(b < 44, "looping video, scene, no up, capacity 40: block %.1f must follow down", b);
    // negative control: VIDEO=all keeps 48 all through (the psm8 trace: 48.151 for 80 s)
    b = video_run(0, 1, 6000, 48, 60, 80, 120000, &rw);
    CHECK(b == 48 && rw == 0, "negative control, VIDEO=all: block %.1f (%u rewrites) must stay 48", b, rw);
    // a_first_play_video_still_freezes: non-looped player, the flip rate follows a 30-fps video for 20 s: no downward move
    b = video_run(1, 0, -1, 60, 30, 20, 120000, &rw);
    CHECK(b == 60 && rw == 0, "first-play video at 30 fps: block %.1f (%u rewrites) must stay 60", b, rw);
    // a_long_video_stops_freezing: 130 s non-looped at 30 fps -> measured again after 120 s (block follows down)
    b = video_run(1, 0, -1, 60, 30, 130, 120000, &rw);
    CHECK(b < 40 && rw >= 1, "130 s video: block %.1f (%u rewrites) must follow after 120 s", b, rw);
    b = video_run(1, 0, -1, 60, 30, 119, 120000, &rw);
    CHECK(b == 60, "119 s video: block %.1f must still be frozen", b);
    // up_during_a_video: block 31.4, capacity 60, a first-play video (title) -> up climbs during it (scene)
    b = video_run(1, 1, -1, 31.4, 60, 5, 120000, &rw);
    printf("video=scene, up during a first-play video: block %.1f after 5 s (%u rewrites)\n", b, rw);
    CHECK(b >= 59.9, "up during a video: block %.1f", b);
    b = video_run(1, 0, -1, 31.4, 60, 5, 120000, &rw);
    CHECK(b == 31.4 && rw == 0, "negative control: without UP no move during a video (block %.1f)", b);
    b = video_run(0, 1, -1, 31.4, 60, 5, 120000, &rw);
    CHECK(b == 31.4 && rw == 0, "negative control: VIDEO=all + UP: no move during a video (block %.1f)", b);
}
static void test_probe(void) {
    const double c45[] = {45};
    // probe_does_not_oscillate_when_bound: capacity 45 +-4 % for 120 s from a block of 40
    const Nps5Fr pr = cfg_of(1.15, 1, 0), up = cfg_of(1.15, 0, 0);
    BoundRes r = bound_run(&pr, 40, c45, 1, 1, 4, 0, 0, 120);
    printf("probe, capacity 45 +-4 %%: %u rewrites, speed >= 93 %% in %.1f %% of frames, mean %.3f, block %.1f\n",
           r.rewrites, 100 * r.frac93, r.speed_mean, r.block_end);
    CHECK(r.rewrites <= 6 && r.frac93 >= 0.98, "probe bound 45: %u rewrites, %.3f of frames >= 93 %%", r.rewrites,
          r.frac93);
    CHECK(fabs(r.block_end - 45) <= 3, "probe bound 45: block %.1f", r.block_end);
    // a GPU-bound scene whose load wobbles (capacity 42..48 in 5-s steps, +-4 % per frame) for 120 s: the old upward move
    // overshoots each time the view gets lighter; the probe does not cost a slow window
    {
        static const double wob[] = {45, 48, 46, 42, 44, 48, 43, 47, 42, 46, 48, 44};
        BoundRes wo = bound_run(&up, 44, wob, 12, 225, 4, 0, 0, 120),
                 wp = bound_run(&pr, 44, wob, 12, 225, 4, 0, 0, 120);
        printf("wobbling 42..48: up 1.15 %u rewrites, %u slow windows behind up, lost %.2f s; probe %u rewrites, %u, "
               "lost %.2f s\n",
               wo.rewrites, wo.n93_up, wo.lost_up_s, wp.rewrites, wp.n93_up, wp.lost_up_s);
        // (falls of 10-12 % still go down through the slow EMA + 1-s hysteresis in both: unchanged by design)
        CHECK(wo.n93_up >= 1 && wo.lost_up_s >= 1.0,
              "negative control: up 1.15 on a wobbling bound scene: %u slow windows behind up "
              "moves, lost %.2f s",
              wo.n93_up, wo.lost_up_s);
        CHECK(wp.n93_up == 0 && wp.lost_up_s * 3 <= wo.lost_up_s && wp.rewrites <= wo.rewrites,
              "probe on a wobbling bound scene: %u slow windows behind up moves, lost %.2f s (up %.2f), %u rewrites "
              "(up %u)",
              wp.n93_up, wp.lost_up_s, wo.lost_up_s, wp.rewrites, wo.rewrites);
    }
    // the psm8 level trace replayed (capacity per 100 frames, +-4 %), from the block 35 the level started on
    const int n8 = TRN(CAP_PSM8);
    BoundRes ro = bound_run(&up, 35, CAP_PSM8, n8, 100, 4, 0, 0, 155);
    BoundRes rp = bound_run(&pr, 35, CAP_PSM8, n8, 100, 4, 0, 0, 155);
    // (the trace's own capacity drops, e.g. 48 -> 27 fps, give < 85 % windows in both: the slow downward move is unchanged;
    //  what the probe changes is the loss behind upward moves)
    printf("psm8 level replay, up 1.15: %u rewrites, %u windows < 93 %% behind an up move, %.2f s game time lost "
           "behind up moves, "
           ">= 93 %% in %.1f %% of frames\n",
           ro.rewrites, ro.n93_up, ro.lost_up_s, 100 * ro.frac93);
    printf("psm8 level replay, probe:   %u rewrites, %u windows < 93 %% behind an up move, %.2f s game time lost "
           "behind up moves, "
           ">= 93 %% in %.1f %% of frames\n",
           rp.rewrites, rp.n93_up, rp.lost_up_s, 100 * rp.frac93);
    CHECK(ro.rewrites > 20 && ro.min_speed_100 < 0.87 && ro.n93_up >= 1,
          "negative control: up 1.15 on the psm8 trace %u rewrites, "
          "min %.2f, %u slow windows behind up moves",
          ro.rewrites, ro.min_speed_100, ro.n93_up);
    CHECK(rp.rewrites <= ro.rewrites && rp.n93_up == 0 && rp.lost_up_s * 2 <= ro.lost_up_s && rp.frac93 > ro.frac93,
          "probe on the psm8 trace: %u rewrites (up %u), %u slow windows behind up moves, lost %.2f s (up %.2f), %.3f "
          ">= 93 %%",
          rp.rewrites, ro.rewrites, rp.n93_up, rp.lost_up_s, ro.lost_up_s, rp.frac93);
    // probe_still_climbs_fast: block 28.8, capacity 60 -> 60 within 2.5 s (with 1.15: meshfix's hub case)
    const double c60[] = {60};
    r = bound_run(&pr, 28.8, c60, 1, 1, 0, 0, 0, 10);
    BoundRes r15 = bound_run(&up, 28.8, c60, 1, 1, 0, 0, 0, 10);
    printf("climb 28.8 -> 60: probe %.2f s, up 1.15 %.2f s\n", r.reached, r15.reached);
    CHECK(r.reached >= 0 && r.reached <= 2.5 && r.block_end == 60, "probe climb took %.2f s (block %.1f)", r.reached,
          r.block_end);
    // also during a load (phase freeze): the probe climbs without a verdict, no fast down from the load's frames
    r = bound_run(&pr, 28.8, c60, 1, 1, 0, 10, 2, 10);
    CHECK(r.reached >= 0 && r.reached <= 3.0, "probe climb during a load took %.2f s", r.reached);
    // fast_down_only_after_a_probe: a 60 -> 40 fps slowdown with no probe before it moves the block as today (hysteresis)
    {
        Nps5Fr a = cfg_of(1.15, 1, 0), o = cfg_of(1.15, 0, 0); // same start time (init sets T)
        const uint64_t T0 = T;
        double w;
        int ra = 0, ro2 = 0, first_a = -1, first_o = -1;
        for (int i = 0; i < 600; i++) { // 300 frames at 60, then 300 at 40: both driven with the same frame times
            const uint64_t t =
                T0 + (i < 300 ? (uint64_t)((i + 1) * 16.6667e6) : (uint64_t)(300 * 16.6667e6 + (i - 299) * 25e6));
            if (nps5_fr_step(&a, t, 0, &w) && i >= 300) {
                ra++;
                if (first_a < 0) first_a = i - 300;
            }
            if (nps5_fr_step(&o, t, 0, &w) && i >= 300) {
                ro2++;
                if (first_o < 0) first_o = i - 300;
            }
        }
        CHECK(first_a == first_o && ra == ro2 && first_a > 40 && a.probe_fails == 0,
              "no probe before a slowdown: first move at frame %d (up alone %d), %d / %d rewrites", first_a, first_o,
              ra, ro2);
    }
    // a failed probe goes down at once (no 1-s hysteresis) and backs off, doubling
    {
        Nps5Fr f = cfg_of(1.15, 1, 0);
        BoundRes x = bound_run(&f, 40, c45, 1, 1, 0, 0, 0, 0.1);
        (void)x;
        // drive by hand: block 40, capacity 45 (no noise)
        f.cur = f.ema = 40;
        f.period = 1.0 / 40;
        f.frames = 100;
        T = 1000000000ull;
        f.last_ns = T;
        double w, t = 0;
        uint64_t t_probe = 0, t_down = 0;
        while (t < 1.5) {
            const double fps = 45 < 1.14 * f.cur ? 45 : 1.14 * f.cur;
            T += (uint64_t)(1e9 / fps);
            t += 1 / fps;
            const double before = f.cur;
            if (nps5_fr_step(&f, T, 0, &w)) {
                if (w > before && !t_probe)
                    t_probe = T;
                else if (w < before && !t_down)
                    t_down = T;
            }
        }
        CHECK(t_probe && t_down && t_down - t_probe <= 600000000ull && f.probe_fails == 1 && fabs(f.cur - 45) < 1.5,
              "failed probe: down %.0f ms after the step (fails %u, block %.1f)", (double)(t_down - t_probe) / 1e6,
              f.probe_fails, f.cur);
        CHECK(f.probe_backoff_ns == 2 * NPS5_FR_PROBE_BACKOFF0_NS &&
                  f.probe_next_ns == t_down + NPS5_FR_PROBE_BACKOFF0_NS,
              "back-off after the first failure: next in %.1f s, then %.1f s", (double)(f.probe_next_ns - t_down) / 1e9,
              (double)f.probe_backoff_ns / 1e9);
        for (int i = 0; i < 10; i++) {
            f.probe_backoff_ns = f.probe_backoff_ns * 2 > NPS5_FR_PROBE_BACKOFF_MAX_NS ? NPS5_FR_PROBE_BACKOFF_MAX_NS
                                                                                       : f.probe_backoff_ns * 2;
        }
        CHECK(f.probe_backoff_ns == NPS5_FR_PROBE_BACKOFF_MAX_NS, "back-off cap");
        run(&f, 10, 16.7, 2); // a load freeze re-arms the probe
        CHECK(f.probe_next_ns == 0 && f.probe_backoff_ns == NPS5_FR_PROBE_BACKOFF0_NS,
              "load freeze did not reset the back-off");
    }
    // a slow game (capacity 30) from a block of 60 with the probe: down once, no cycling
    const double c30[] = {30};
    r = bound_run(&pr, 60, c30, 1, 1, 4, 0, 0, 60);
    CHECK(r.rewrites <= 3 && fabs(r.block_end - 30) <= 2, "slow game with the probe: %u rewrites, block %.1f",
          r.rewrites, r.block_end);
    // both words off: the recorded traces stay where they were (no behaviour change by default) - the main() cases run with
    // cfg defaults; here the traces with UP + probe on still sit in the band
    const struct {
        const char *n;
        const double *t;
        int k;
    } tr[] = {{"A1", TR_A1, TRN(TR_A1)},
              {"A2", TR_A2, TRN(TR_A2)},
              {"B1", TR_B1, TRN(TR_B1)},
              {"B2", TR_B2, TRN(TR_B2)},
              {"N1", TR_N1, TRN(TR_N1)}};
    for (unsigned i = 0; i < sizeof tr / sizeof *tr; i++) {
        Nps5Fr f = cfg_of(1.15, 1, 1);
        const double real = run_trace(&f, tr[i].t, tr[i].k, 60), want = clampd(real, 20, 60);
        CHECK(fabs(f.cur - want) <= 0.05 * want + 1.0, "probe, trace %s: block %.1f real %.1f (%u rewrites)", tr[i].n,
              f.cur, real, f.rewrites);
    }
}

// syncfix 12-13: a video that ends (the player stops: no freeze any more) gives the block back to the measured rate, in both
// modes; a looping in-level video under VIDEO=scene releases at its first loop (the wall video looped 15 times in sf_stat1).
static double video_end_run(int scene, int looped_after_ms, int ends_after_ms, double cap, double secs) {
    Nps5Fr f = cfg_of(1.15, 1, scene);
    f.cur = f.ema = 60;
    f.period = 1.0 / 60;
    f.frames = 100;
    T = 1000000000ull;
    f.last_ns = T;
    double t = 0, w;
    while (t < secs) {
        const double fps = cap < 1.14 * f.cur ? cap : 1.14 * f.cur;
        T += (uint64_t)(1e9 / fps);
        t += 1.0 / fps;
        const int playing = ends_after_ms < 0 || t * 1000 < ends_after_ms;
        const int looped = looped_after_ms >= 0 && t * 1000 >= looped_after_ms;
        const int code = !playing ? 0 : video_code(scene, looped, (unsigned long long)(t * 1000), 120000);
        nps5_fr_step(&f, T, code, &w);
    }
    return f.cur;
}
static void test_video_end(void) {
    for (int scene = 0; scene < 2;
         scene++) { // a first-play video for 10 s in a scene the GPU holds at 43 fps: frozen at 60, then follows
        const double b = video_end_run(scene, -1, 10000, 43, 20);
        CHECK(fabs(b - 43) <= 3, "video ended (scene %d): block %.1f must follow the measured 43 fps", scene, b);
    }
    double b = video_end_run(1, 6000, -1, 43, 20); // looping wall video, scene: released at the first loop
    CHECK(fabs(b - 43) <= 3, "looping video, scene: block %.1f must follow 43 fps after the first loop", b);
    b = video_end_run(0, 6000, -1, 43, 20); // negative control: VIDEO=all stays frozen at 60 while it loops (sf_stat1)
    CHECK(b == 60, "negative control, VIDEO=all + looping: block %.1f should stay frozen at 60", b);
}

// meshnow 12-13: NPS5_FRAMERATE_DOWN_FAST=1. The b2 sky_aztec cycle (mn_vid_scene): light 60 fps / heavy ~46 fps, ~500 frames each.
static void test_down_fast(void) {
    Nps5Fr pr = cfg_of(1.15, 1, 1), pd = cfg_of(1.15, 1, 1);
    pd.down_fast = 1;
    static const double cyc[] = {60, 46};
    BoundRes rp = bound_run(&pr, 60, cyc, 2, 500, 4, 0, 0, 125), rd = bound_run(&pd, 60, cyc, 2, 500, 4, 0, 0, 125);
    printf("light/heavy cycle: probe only >= 93 %% in %.1f %% of frames (%u windows < 85 %%, %u rewrites); + down fast "
           "%.1f %% (%u, %u rewrites)\n",
           100 * rp.frac93, rp.n85, rp.rewrites, 100 * rd.frac93, rd.n85, rd.rewrites);
    CHECK(rp.frac93 < 0.90, "negative control: probe only on the light/heavy cycle should lose speed (%.3f)",
          rp.frac93);
    CHECK(rd.frac93 >= 0.97 && rd.n85 == 0,
          "down fast on the light/heavy cycle: %.3f of frames >= 93 %%, %u windows < 85 %%", rd.frac93, rd.n85);
    // negative control (framedown 12-13): a steady scene runs exactly as without the word (same blocks, same rewrites, no down
    // step): a steady 60 fps scene, a steady bound 45 fps scene without noise, and a steady 30 fps game from a block of 30
    {
        const double c60[] = {60}, c45s[] = {45}, c30s[] = {30};
        const struct {
            const double *c;
            double b0;
        } st[] = {{c60, 60}, {c45s, 45}, {c30s, 30}};
        for (unsigned i = 0; i < sizeof st / sizeof *st; i++) {
            Nps5Fr off = cfg_of(1.15, 1, 1), on = cfg_of(1.15, 1, 1);
            on.down_fast = 1;
            BoundRes a = bound_run(&off, st[i].b0, st[i].c, 1, 1, 0, 0, 0, 60),
                     b = bound_run(&on, st[i].b0, st[i].c, 1, 1, 0, 0, 0, 60);
            CHECK(a.rewrites == b.rewrites && a.block_end == b.block_end && a.frac93 == b.frac93,
                  "down fast, steady %.0f fps: off %u rewrites block %.2f, on %u rewrites block %.2f", st[i].c[0],
                  a.rewrites, a.block_end, b.rewrites, b.block_end);
        }
    }
    // no oscillation in a steady bound scene with noise, and a slow game still settles
    const double c45[] = {45}, c30[] = {30};
    BoundRes r = bound_run(&pd, 40, c45, 1, 1, 4, 0, 0, 120);
    CHECK(r.rewrites <= 6 && r.frac93 >= 0.98, "down fast, bound 45 +-4 %%: %u rewrites, %.3f >= 93 %%", r.rewrites,
          r.frac93);
    r = bound_run(&pd, 60, c30, 1, 1, 4, 0, 0, 60);
    CHECK(r.rewrites <= 4 && fabs(r.block_end - 30) <= 2, "down fast, slow game: %u rewrites, block %.1f", r.rewrites,
          r.block_end);
    // a single compile stall does not move the block (fast EMA + 300 ms)
    {
        Nps5Fr f = cfg_of(1.15, 1, 1);
        f.down_fast = 1;
        run(&f, 300, 1000.0 / 60, 0);
        int rw = run(&f, 1, 1300, 0) + run(&f, 600, 1000.0 / 60, 0);
        CHECK(rw == 0 && f.cur == 60, "down fast: one 1.3-s stall rewrote (%d, cur %.1f)", rw, f.cur);
    }
    // bounded step: a drop from 60 to 20 fps goes down in steps of at most 25 %
    {
        Nps5Fr f = cfg_of(1.15, 1, 1);
        f.down_fast = 1;
        run(&f, 300, 1000.0 / 60, 0);
        double prev = f.cur, w;
        int ok = 1, steps = 0;
        for (int i = 0; i < 400; i++) {
            T += (uint64_t)(50e6);
            if (nps5_fr_step(&f, T, 0, &w) && w < prev) {
                ok &= w >= prev * 0.749;
                prev = w;
                steps++;
            }
        }
        CHECK(ok && steps >= 2 && fabs(f.cur - 20) <= 1.5, "down fast bounded steps: ok %d steps %d block %.1f", ok,
              steps, f.cur);
    }
    // the recorded traces stay in the band
    const struct {
        const char *n;
        const double *t;
        int k;
    } tr[] = {{"A1", TR_A1, TRN(TR_A1)},
              {"A2", TR_A2, TRN(TR_A2)},
              {"B1", TR_B1, TRN(TR_B1)},
              {"B2", TR_B2, TRN(TR_B2)},
              {"N1", TR_N1, TRN(TR_N1)}};
    for (unsigned i = 0; i < sizeof tr / sizeof *tr; i++) {
        Nps5Fr f = cfg_of(1.15, 1, 1);
        f.down_fast = 1;
        const double real = run_trace(&f, tr[i].t, tr[i].k, 60), want = clampd(real, 20, 60);
        CHECK(fabs(f.cur - want) <= 0.05 * want + 1.0, "down fast, trace %s: block %.1f real %.1f", tr[i].n, f.cur,
              real);
    }
    {
        Nps5Fr f;
        nps5_fr_defaults(&f, 20, 60);
        CHECK(nps5_fr_down_cfg(&f, NULL) == 0 && !f.down_fast && nps5_fr_down_cfg(&f, "1") == 0 && f.down_fast &&
                  nps5_fr_down_cfg(&f, "x") == 1 && !f.down_fast,
              "down cfg");
    }
}

// ratchet 2026-12-14: NPS5_FRAMERATE_SETTLE=1. Capacity (1000 / (gpu_ms + 1.6), at most 60) per 100 frames of the USER psm15
// playtest (release_play_psm15mesh_astro_1213-1113, [psm] perf lines): the hub island (GPU-bound ~44 fps, where the block parked
// 3-7 % under the real rate: game speed 1.04-1.07 for ~80 s) and the ape level (light/heavy cycling, then GPU-bound ~30 fps).
static const double CAP_PSM15_HUB[] = {
    47.4, 44.4, 41.6, 40.8, 41.7, 40.5, 40.9, 40.9, 42.2, 43.4, 42.1, 42.4, 44.7, 46.5, 46.5, 44.9, 44.9, 44.2, 44.0,
    45.2, 43.4, 42.7, 42.4, 42.3, 43.0, 44.0, 44.2, 44.7, 43.2, 43.8, 43.5, 43.7, 45.7, 44.6, 45.3, 43.1, 44.0, 44.8,
    44.5, 44.7, 43.6, 43.5, 43.2, 41.9, 42.2, 42.1, 42.1, 41.8, 41.0, 42.5, 43.0, 45.2, 47.8, 47.9, 47.9, 45.7, 42.1,
    43.1, 44.0, 42.7, 42.4, 43.3, 43.8, 44.2, 46.2, 46.4, 45.1, 43.5, 44.0, 44.1, 43.1, 44.1, 44.7, 45.3, 44.5, 44.4,
    44.0, 43.6, 44.1, 44.6, 43.6, 43.2, 43.5, 44.2, 43.6, 44.8, 43.8, 43.6, 45.0, 43.8, 43.8, 44.7, 43.6, 44.1, 44.1,
    44.1, 43.7, 44.0, 44.0, 45.3, 43.6, 44.0, 44.6, 43.6, 42.8, 42.6, 42.5, 42.8, 42.7, 43.3, 43.0, 42.9, 42.6, 43.7,
    46.1, 48.3, 48.6, 46.4, 42.4, 42.8, 44.7, 44.4, 44.1, 41.7, 42.3, 44.8, 44.7, 45.0, 43.8, 43.3, 43.6, 43.8, 44.1,
    45.0, 43.7, 43.7, 45.2, 43.8, 43.8, 45.2, 45.4, 48.2, 49.1, 46.5, 43.2, 42.3, 42.8, 45.0, 45.6, 45.2, 44.7, 43.5,
    42.6, 42.8, 42.4, 42.6, 44.2, 44.7, 43.7, 43.7, 44.9, 47.0, 43.9};
static const double CAP_PSM15_APE[] = {
    60.0, 60.0, 46.1, 51.3, 50.4, 49.7, 47.0, 35.8, 34.2, 35.7, 31.6, 46.6, 60.0, 42.4, 41.4, 40.4, 46.5, 52.6, 52.2,
    55.3, 60.0, 60.0, 51.3, 36.1, 41.0, 44.6, 47.6, 35.5, 38.7, 39.8, 35.3, 42.1, 37.8, 35.2, 34.2, 32.8, 38.4, 42.6,
    49.3, 47.3, 45.5, 36.2, 47.1, 50.5, 45.6, 53.4, 31.4, 44.4, 57.2, 52.6, 29.9, 35.3, 41.6, 43.4, 50.0, 51.2, 41.8,
    51.0, 42.1, 42.4, 48.6, 51.6, 47.5, 39.3, 36.4, 37.8, 42.2, 49.3, 48.5, 38.1, 30.4, 31.8, 32.3, 31.8, 32.1, 32.1,
    31.6, 30.8, 31.6, 31.3, 32.4, 32.9, 33.1, 32.6, 32.6, 32.9, 31.9, 31.8, 32.5, 32.7, 33.0, 31.6, 32.8, 32.9, 33.3,
    33.0, 32.9, 32.6, 31.8, 31.2, 32.0, 31.9, 33.2, 33.3, 33.2, 32.2, 32.5, 33.3, 33.4, 33.4, 33.3, 32.0, 33.0, 32.5,
    32.5, 32.0, 32.4, 32.5, 32.4, 32.6, 32.7, 32.6, 32.8, 32.9, 32.4, 32.8, 32.8, 31.3, 31.9, 35.1, 33.1, 31.6, 30.6,
    30.2, 30.9, 30.8, 30.1, 30.7, 30.6, 30.5, 30.7, 30.8, 29.3, 30.3, 30.9, 30.7, 30.8, 30.5, 30.7, 30.8, 30.4, 30.5,
    29.5, 30.3, 30.6, 30.5, 30.5, 30.6, 30.4, 30.5, 30.5, 30.5, 30.6, 29.2, 29.1, 29.5, 30.6, 30.5, 30.7, 30.6, 29.7,
    29.3, 29.4, 29.4, 30.5, 29.4, 29.4, 29.5, 29.4, 30.4, 29.7, 30.0, 30.5, 29.4, 29.2, 29.4, 30.9, 30.6, 30.6, 30.6,
    29.6, 29.0, 30.0, 30.8, 30.2, 29.2, 30.0, 30.6, 30.7, 30.6};
#define NCAP(a) (int)(sizeof a / sizeof *a)
// the ASTRO words: UP=1 UP_PROBE=1 VIDEO=scene DOWN_FAST=1 (+ SETTLE=1)
static Nps5Fr cfg_astro(int settle) {
    Nps5Fr f = cfg_of(1.15, 1, 1);
    f.down_fast = 1;
    f.settle = settle;
    return f;
}
static void test_settle(void) {
    {
        Nps5Fr f;
        init(&f);
        CHECK(nps5_fr_settle_cfg(&f, NULL) == 0 && !f.settle && nps5_fr_settle_cfg(&f, "1") == 0 && f.settle &&
                  nps5_fr_settle_cfg(&f, "0") == 0 && !f.settle && nps5_fr_settle_cfg(&f, "yes") == 1 && !f.settle,
              "settle cfg");
    }
    const Nps5Fr a = cfg_astro(0), b = cfg_astro(1);
    // (1) psm15 hub replay (+-3 % frame noise): without the word the block parks under the real rate (game runs fast)
    {
        const int n = NCAP(CAP_PSM15_HUB);
        BoundRes o = bound_run(&a, 60, CAP_PSM15_HUB, n, 100, 3, 0, 0, n * 100 / 44.0);
        BoundRes s = bound_run(&b, 60, CAP_PSM15_HUB, n, 100, 3, 0, 0, n * 100 / 44.0);
        printf("psm15 hub replay: without settle %u windows > 103 %%, |speed-1| %.3f, %.3f >= 93 %%, %u rewrites; with "
               "%u, %.3f, %.3f, %u\n",
               o.n_fast, o.err_mean, o.frac93, o.rewrites, s.n_fast, s.err_mean, s.frac93, s.rewrites);
        CHECK(o.n_fast >= 20, "negative control: psm15 hub without settle should run fast in many windows (%u)",
              o.n_fast);
        CHECK(s.n_fast * 4 <= o.n_fast && s.err_mean < o.err_mean,
              "settle, psm15 hub: %u fast windows (without %u), |speed-1| %.3f (%.3f)", s.n_fast, o.n_fast, s.err_mean,
              o.err_mean);
        CHECK(s.frac93 >= o.frac93 - 0.005 && s.n85 <= o.n85,
              "settle, psm15 hub: no more slow motion (%.3f vs %.3f, %u vs %u < 85 %%)", s.frac93, o.frac93, s.n85,
              o.n85);
        CHECK(s.rewrites * 10.0 / s.secs <= 3.0, "settle, psm15 hub: %u rewrites in %.0f s (without %u)", s.rewrites,
              s.secs, o.rewrites);
        printf("psm15 hub replay: windows with the block within +-3 %% of the rate: without settle %u / %u, with %u / "
               "%u\n",
               o.n_in3, o.n_win, s.n_in3, s.n_win);
        // (the capacity table steps by more than 3 % between 38 of its 162 windows; a 1-s detection leaves part of such a window off)
        CHECK(s.n_in3 >= 0.93 * s.n_win && s.n_in3 >= o.n_in3 + o.n_in3 / 4,
              "settle, psm15 hub: block within +-3 %% of the rate in %u / %u windows (without %u)", s.n_in3, s.n_win,
              o.n_in3);
    }
    // (2) psm15 ape level replay: cycling then GPU-bound ~30: not worse on slow motion, closer to speed 1
    {
        const int n = NCAP(CAP_PSM15_APE);
        BoundRes o = bound_run(&a, 60, CAP_PSM15_APE, n, 100, 3, 0, 0, n * 100 / 34.0);
        BoundRes s = bound_run(&b, 60, CAP_PSM15_APE, n, 100, 3, 0, 0, n * 100 / 34.0);
        printf("psm15 ape replay: without settle %u windows > 103 %%, %u < 85 %%, |speed-1| %.3f, %.3f >= 93 %%, %u "
               "rewrites; with %u, %u, %.3f, %.3f, %u\n",
               o.n_fast, o.n85, o.err_mean, o.frac93, o.rewrites, s.n_fast, s.n85, s.err_mean, s.frac93, s.rewrites);
        CHECK(s.frac93 >= o.frac93 - 0.005 && s.n85 <= o.n85 && s.err_mean <= o.err_mean && s.n_fast <= o.n_fast,
              "settle, psm15 ape: %.3f >= 93 %% (%.3f), %u < 85 %% (%u), |speed-1| %.3f (%.3f), fast %u (%u)", s.frac93,
              o.frac93, s.n85, o.n85, s.err_mean, o.err_mean, s.n_fast, o.n_fast);
    }
    // (3) the latent freeze: 90 s GPU-bound at 30 (probes fail, back-off grows to 32 s), then the scene gets light (60):
    //     the block must come back within 3 s (without the word: up to the back-off, the game capped at ~1.14 x the block)
    {
        static const double hl[] = {30, 60};
        BoundRes o = bound_run(&a, 30, hl, 2, 2700, 0, 0, 0, 90 + 40);
        BoundRes s = bound_run(&b, 30, hl, 2, 2700, 0, 0, 0, 90 + 40);
        Nps5Fr fo = a, fs = b;
        double reach_o = -1, reach_s = -1;
        for (int arm = 0; arm < 2; arm++) {
            Nps5Fr f = arm ? fs : fo;
            f.cur = f.ema = 30;
            f.period = 1.0 / 30;
            f.frames = 100;
            T = 1000000000ull;
            f.last_ns = T;
            double t = 0, w, tl = -1;
            g_rng = 777;
            while (t < 120) {
                const double c = (tl < 0 && t < 60 ? 30 * noise(3) : 60 * noise(2));
                if (tl < 0 &&
                    t >= 60) { // the psm15 state after the ~30-fps stretch: failed probes, back-off at its 32-s top
                    tl = t;
                    f.probe_backoff_ns = NPS5_FR_PROBE_BACKOFF_MAX_NS;
                    f.probe_next_ns = T + 30000000000ull;
                    f.probe_until_ns = 0;
                }
                const double fps = c < 1.14 * f.cur ? c : 1.14 * f.cur;
                T += (uint64_t)(1e9 / fps);
                t += 1 / fps;
                nps5_fr_step(&f, T, 0, &w);
                if (tl >= 0 && f.cur >= 60 && (arm ? reach_s : reach_o) < 0) {
                    if (arm)
                        reach_s = t - tl;
                    else
                        reach_o = t - tl;
                }
            }
        }
        printf("heavy 30 +-8 %% for 60 s -> light 60: block at the cap after %.1f s without settle, %.1f s with (cycle "
               "runs: %u / %u rewrites)\n",
               reach_o, reach_s, o.rewrites, s.rewrites);
        CHECK(reach_o < 0 || reach_o > 5,
              "negative control: without settle the block should lag the light scene (%.1f s)", reach_o);
        CHECK(reach_s >= 0 && reach_s <= 2, "settle: back at the cap after the heavy stretch in %.1f s", reach_s);
    }
    // (4) negative controls: steady 60, bound 45 and slow 30 scenes (no noise and +-4 %): no extra rewrites, block where it was,
    //     never slower game speed than without the word
    //     (converged start, b0 = the rate: identical; from 60: no worse, the word may fix the 3-5 % slow band of the slow EMA)
    {
        static const struct {
            double c, noise, b0;
        } st[] = {{60, 0, 60}, {45, 0, 45}, {30, 0, 30}, {60, 4, 60}, {45, 4, 45},
                  {30, 4, 30}, {45, 0, 60}, {30, 0, 60}, {45, 4, 60}, {30, 4, 60}};
        for (unsigned i = 0; i < sizeof st / sizeof *st; i++) {
            BoundRes o = bound_run(&a, st[i].b0, &st[i].c, 1, 1, st[i].noise, 0, 0, 120);
            BoundRes s = bound_run(&b, st[i].b0, &st[i].c, 1, 1, st[i].noise, 0, 0, 120);
            printf("steady %.0f fps +-%.0f %% from %.0f: without settle %u rewrites block %.2f |speed-1| %.3f; with "
                   "%u, %.2f, %.3f\n",
                   st[i].c, st[i].noise, st[i].b0, o.rewrites, o.block_end, o.err_mean, s.rewrites, s.block_end,
                   s.err_mean);
            if (st[i].noise == 0 && st[i].b0 == st[i].c)
                CHECK(s.rewrites == o.rewrites && fabs(s.block_end - o.block_end) < 1e-9,
                      "settle, steady %.0f: %u rewrites block %.2f (without %u, %.2f)", st[i].c, s.rewrites,
                      s.block_end, o.rewrites, o.block_end);
            else
                CHECK(s.rewrites <= o.rewrites + 3 && fabs(s.block_end - st[i].c) <= 0.03 * st[i].c + 0.5 &&
                          s.frac93 >= o.frac93 - 0.005 && s.err_mean <= o.err_mean + 0.005,
                      "settle, steady %.0f (from %.0f): %u rewrites (%u), block %.2f, %.3f >= 93 %% (%.3f), |speed-1| "
                      "%.3f (%.3f)",
                      st[i].c, st[i].b0, s.rewrites, o.rewrites, s.block_end, s.frac93, o.frac93, s.err_mean,
                      o.err_mean);
        }
    }
    // (4b) no oscillation: bound 45 +-4 % from a block of 40: at most 6 rewrites in any 10 s (the DOWN_FAST bar)
    {
        Nps5Fr f = cfg_astro(1);
        f.cur = f.ema = 40;
        f.period = 1.0 / 40;
        f.frames = 100;
        T = 1000000000ull;
        f.last_ns = T;
        g_rng = 4242;
        double t = 0, w, t10 = 0;
        uint32_t rw10 = 0, worst = 0, r0 = f.rewrites;
        while (t < 120) {
            const double c = 45 * noise(4), fps = c < 1.14 * f.cur ? c : 1.14 * f.cur;
            T += (uint64_t)(1e9 / fps);
            t += 1 / fps;
            nps5_fr_step(&f, T, 0, &w);
            if (t - t10 >= 10) {
                rw10 = f.rewrites - r0;
                if (rw10 > worst) worst = rw10;
                r0 = f.rewrites;
                t10 = t;
            }
        }
        printf("bound 45 +-4 %% from 40, settle: worst %u rewrites per 10 s, block %.1f\n", worst, f.cur);
        CHECK(worst <= 6 && fabs(f.cur - 45) <= 0.05 * 45 + 1,
              "settle, bound 45: %u rewrites in a 10-s span, block %.1f", worst, f.cur);
    }
    // (4c) pauses (smoothfable 12-14, psm15 frame 54553: an 8.6-s F10 save-state write moved the block 54.2 -> 45.9): steady 54,
    //      one 8.6-s interval, steady 54: no rewrite from the pause, block within 1 %; with DOWN_FAST too. And one 1.3-s stall.
    for (int k = 0; k < 2; k++) {
        Nps5Fr f = cfg_astro(1);
        f.cur = f.ema = 54;
        f.period = 1.0 / 54;
        f.frames = 100;
        T = 1000000000ull;
        f.last_ns = T;
        double w;
        run(&f, 600, 1000.0 / 54, 0);
        const uint32_t r0 = f.rewrites;
        const double b0 = f.cur;
        T += (uint64_t)((k ? 1300.0 : 8600.0) * 1e6);
        nps5_fr_step(&f, T, 0, &w);
        run(&f, 900, 1000.0 / 54, 0);
        printf("settle, steady 54 + one %.1f-s pause: %u rewrites after it, block %.2f -> %.2f (%u pauses)\n",
               k ? 1.3 : 8.6, f.rewrites - r0, b0, f.cur, f.settle_pauses);
        CHECK(f.rewrites == r0 && fabs(f.cur - b0) <= 0.01 * b0 && f.settle_pauses == 1,
              "settle: a %.1f-s pause moved the block (%u rewrites, %.2f -> %.2f)", k ? 1.3 : 8.6, f.rewrites - r0, b0,
              f.cur);
        // negative control: without the word the 8.6-s pause enters the estimate
        if (!k) {
            Nps5Fr g = cfg_astro(0);
            g.cur = g.ema = 54;
            g.period = 1.0 / 54;
            g.frames = 100;
            T = 1000000000ull;
            g.last_ns = T;
            run(&g, 600, 1000.0 / 54, 0);
            const uint32_t g0 = g.rewrites;
            T += 8600000000ull;
            nps5_fr_step(&g, T, 0, &w);
            run(&g, 900, 1000.0 / 54, 0);
            printf("  without settle: %u rewrites after the pause, block %.2f\n", g.rewrites - g0, g.cur);
        }
    }
    // a pause inside a probe's verdict window cancels the verdict (no fast down from it)
    //   (psm15 54553: the block was on a probe step, 54.18, and went to 45.9 = a failed verdict on the pause's interval)
    for (int arm = 0; arm < 2; arm++) {
        // a game bound to 1.14 x its block with room up to 60: the probe from 50 would be confirmed
        Nps5Fr f = cfg_astro(arm);
        f.cur = f.ema = 50;
        f.period = 1.0 / 50;
        f.frames = 100;
        T = 1000000000ull;
        f.last_ns = T;
        double w;
        int guard = 0;
#define FPS60 (60 < 1.14 * f.cur ? 60 : 1.14 * f.cur)
        while (!f.probe_until_ns && guard++ < 2000) {
            T += (uint64_t)(1e9 / FPS60);
            nps5_fr_step(&f, T, 0, &w);
        }
        const double b = f.cur;
        T += 8600000000ull;
        nps5_fr_step(&f, T, 0, &w);
        for (int i = 0; i < 300; i++) {
            T += (uint64_t)(1e9 / FPS60);
            nps5_fr_step(&f, T, 0, &w);
        }
#undef FPS60
        printf("probe step %.1f, then an 8.6-s pause, then up to 60 fps: %s settle: block %.1f after 300 frames, %u "
               "failed probes\n",
               b, arm ? "with" : "without", f.cur, f.probe_fails);
        if (arm)
            CHECK(f.probe_fails == 0 && f.cur == 60, "settle: a pause during a verdict (block %.1f -> %.1f, fails %u)",
                  b, f.cur, f.probe_fails);
        else
            CHECK(f.probe_fails == 1,
                  "negative control: without settle the pause fails the verdict (fails %u, block %.1f)", f.probe_fails,
                  f.cur);
    }
    // (5) the light/heavy cycle of framedown (60 / 46 per 500 frames): not worse than DOWN_FAST alone
    {
        static const double cyc[] = {60, 46};
        BoundRes o = bound_run(&a, 60, cyc, 2, 500, 2, 0, 0, 120);
        BoundRes s = bound_run(&b, 60, cyc, 2, 500, 2, 0, 0, 120);
        printf("light/heavy cycle: down fast %.3f >= 93 %% (%u < 85 %%, %u rewrites); + settle %.3f (%u, %u)\n",
               o.frac93, o.n85, o.rewrites, s.frac93, s.n85, s.rewrites);
        CHECK(s.frac93 >= o.frac93 - 0.01 && s.n85 <= o.n85, "settle on the light/heavy cycle: %.3f (%.3f)", s.frac93,
              o.frac93);
    }
    // (6) the recorded flip traces stay in the band with the word
    {
        static const struct {
            const char *n;
            const double *t;
            int k;
        } tr[] = {{"A1", TR_A1, TRN(TR_A1)},
                  {"A2", TR_A2, TRN(TR_A2)},
                  {"B1", TR_B1, TRN(TR_B1)},
                  {"B2", TR_B2, TRN(TR_B2)},
                  {"N1", TR_N1, TRN(TR_N1)}};
        for (unsigned i = 0; i < sizeof tr / sizeof *tr; i++) {
            Nps5Fr f = cfg_astro(1);
            f.last_ns = T = 1000000000ull;
            const double real = run_trace(&f, tr[i].t, tr[i].k, 60), want = clampd(real, 20, 60);
            CHECK(fabs(f.cur - want) <= 0.05 * want + 1.0, "settle, trace %s: block %.1f real %.1f", tr[i].n, f.cur,
                  real);
        }
    }
    // (7) bound 45 with bunched flips (3 short + 1 long, as the rebest traces): the fast EMA right after a long flip reads
    //     ~14 % low, so a failed probe lands off the rate. A probe step to 48.6 at each of 40 flip phases: 1.5 s after the
    //     failed verdict the block must be within 4 % of the rate (without the word it stays where it landed: back-off)
    for (int arm = 0; arm < 2; arm++) {
        double worst = 0, worst_land = 0;
        unsigned nf = 0;
        static const double bunch[] = {0.45, 0.45, 0.45, 2.65}; // x the mean interval
        for (int ph = 0; ph < 40; ph++) {
            Nps5Fr f = cfg_astro(arm);
            f.cur = f.ema = 45;
            f.period = 1.0 / 45;
            f.frames = 100;
            T = 1000000000ull;
            f.last_ns = T;
            double w, t = 0;
            int k = 0;
            for (int i = 0; i < 300 + ph; i++) {
                const double d = bunch[k++ & 3] / 45;
                T += (uint64_t)(1e9 * d);
                nps5_fr_step(&f, T, 0, &w);
            }
            f.probe_next_ns = 0;
            f.cur = 48.6;
            f.probe_until_ns = T + NPS5_FR_PROBE_WINDOW_NS;
            f.probe_steps++; // the probe step
            double tf = -1;
            while (t < 6) {
                const double fps = 45 < 1.14 * f.cur ? 45 : 1.14 * f.cur, d = bunch[k++ & 3] / fps;
                T += (uint64_t)(1e9 * d);
                t += d;
                nps5_fr_step(&f, T, 0, &w);
                if (tf < 0 && f.probe_fails) {
                    tf = t;
                    nf++;
                    const double e = fabs(f.cur - 45) / 45;
                    if (e > worst_land) worst_land = e;
                }
                if (tf >= 0 && t - tf >= 1.5) break;
            }
            if (tf >= 0) {
                const double e = fabs(f.cur - 45) / 45;
                if (e > worst) worst = e;
            }
        }
        printf("bound 45, bunched flips, %s settle: %u / 40 probes failed, worst landing %.1f %% off, worst 1.5 s "
               "later %.1f %%\n",
               arm ? "with" : "without", nf, 100 * worst_land, 100 * worst);
        if (arm)
            CHECK(nf >= 30 && worst <= 0.04,
                  "settle: 1.5 s after a failed probe the block is within 4 %% of the rate (%u failed, worst %.1f %%)",
                  nf, 100 * worst);
        else
            CHECK(worst > 0.06,
                  "negative control: without settle the block stays where the failed probe landed (worst %.1f %%)",
                  100 * worst);
    }
}

// smoothfable 12-14 (drawcost 5.1): the block after a snapshot load holds the rate this feature wrote; it must be adopted
static void test_block_check(void) {
    CHECK(nps5_fr_block_check(60.0, (float)(1.0 / 60.0), 16666) == 2 &&
              nps5_fr_block_check(60.0, (float)(1.0 / 60.0), 16667) == 2,
          "pristine");
    // the triples nps5_framerate_write makes, for rates the feature can write
    static const double rates[] = {42.577, 41.284, 20.0, 28.436, 59.99, 54.181, 30.0};
    for (unsigned i = 0; i < sizeof rates / sizeof *rates; i++) {
        const double d = rates[i];
        CHECK(nps5_fr_block_check(d, (float)(1.0 / d), (uint64_t)(1e6 / d)) == 1, "consistent rewritten %.3f", d);
    }
    CHECK(nps5_fr_block_check(41.284, 0.0242225f, 24222) == 1,
          "the drawcost snapshot's block (f64 41.284, f32 0.0242225, u64 24222)");
    CHECK(nps5_fr_block_check(42.577, 0.023487f, 23486) == 1, "42.577 / 0.023487 / 23486 (f32 as printed, 6 digits)");
    // negative controls: anything inconsistent keeps the feature off
    CHECK(nps5_fr_block_check(0, 0, 0) == 0, "zeros (not initialised yet)");
    CHECK(nps5_fr_block_check(42.577, (float)(1.0 / 60.0), 23486) == 0, "f32 of another rate");
    CHECK(nps5_fr_block_check(42.577, (float)(1.0 / 42.577), 16666) == 0, "u64 of another rate");
    CHECK(nps5_fr_block_check(5.0, 0.2f, 200000) == 0 && nps5_fr_block_check(300.0, (float)(1.0 / 300), 3333) == 0,
          "rate out of range");
    CHECK(nps5_fr_block_check(-42.0, (float)(-1.0 / 42), 0) == 0, "negative");
    CHECK(nps5_fr_block_check(NAN, NAN, 0) == 0, "nan");
    // the b3 door snapshot (smf_cp_t3, smoothfable 12-14): adopted at 41.284 the game ran ~1.14 x the stale block (46.9 fps,
    // feature off) on a capacity of ~57 fps; adopted with the ASTRO words, the block must reach 0.95 x 57 within 2 s
    for (int arm = 0; arm < 2; arm++) {
        Nps5Fr f = cfg_astro(arm);
        const double d = 41.284;
        f.cur = f.ema = d;
        f.period = 1.0 / d;
        T = 1000000000ull;
        f.last_ns = T; // as nps5_framerate_tick adopts it (frames from 0)
        double t = 0, w, reach = -1;
        g_rng = 5;
        while (t < 10) {
            const double c = 57 * noise(2), fps = c < 1.14 * f.cur ? c : 1.14 * f.cur;
            T += (uint64_t)(1e9 / fps);
            t += 1 / fps;
            nps5_fr_step(&f, T, 0, &w);
            if (reach < 0 && f.cur >= 0.95 * 57) reach = t;
        }
        printf("snapshot block 41.284 adopted, capacity 57, %s settle: block >= 54.2 after %.2f s, %.1f at 10 s\n",
               arm ? "with" : "without", reach, f.cur);
        CHECK(reach >= 0 && reach <= (arm ? 2.0 : 5.0), "snapshot climb (%s settle): %.2f s", arm ? "with" : "without",
              reach);
    }
}

typedef struct {
    unsigned writes, peak, in_band, slow, fast, seconds, outside;
    double last, error, block, short_error;
} Replay;

// A report's "measured" is one flip. Replay the actual per-frame periods,
// plus a separate sensitivity test retaining each reported last flip exactly
// and spreading the remaining window duration evenly across the other flips.
// Freeze flags are point observations. Do not invent 5 s of video per flag.
static Replay replay(const uint32_t *us, int n, const FrReport *reports, int nr, int mode, int coarse) {
    Nps5Fr f = cfg_astro(mode);
    Replay r = {0};
    uint64_t writes[64], start = 0;
    int first = 0;
    double want, game = 0, wall = 0, short_game = 0, short_wall = 0;
    for (int j = 0; j < nr; ++j) {
        const FrReport p = reports[j];
        const int count = p.frame - first;
        if (count < 2 || p.frame > n || !(p.measured > 0 && p.window > 0)) {
            CHECK(0, "bad fixture at %d", j);
            return r;
        }
        const double last = 1.0 / p.measured;
        const double rest = (count / p.window - last) / (count - 1);
        for (int i = first; i < p.frame; ++i) {
            const int end = i + 1 == p.frame;
            const int frozen = end ? p.frozen : 0;
            uint64_t dt = coarse ? (uint64_t)(1e9 * (end ? last : rest)) : us[i] * 1000ull;
            T += dt;
            // Each interval ran on the old block. Do not divide by the end-of-window block.
            game += 1.0 / f.cur;
            wall += dt * 1e-9;
            if (j >= 2) {
                short_game += 1.0 / f.cur;
                short_wall += dt * 1e-9;
                if (short_wall >= 1.0) {
                    const double error = fabs(short_game / short_wall - 1);
                    r.seconds++;
                    r.short_error += error;
                    r.outside += error > .07;
                    short_game = short_wall = 0;
                }
            }
            const unsigned before = f.rewrites;
            if (nps5_fr_step(&f, T, frozen, &want)) {
                CHECK(f.rewrites == before + 1 && want == f.cur && want >= 20 && want <= 60, "invalid replay write");
                if (mode == 2) CHECK(!frozen, "rewrite at frozen report %d", j);
                if (j >= 2) {
                    unsigned k = 1;
                    while (k <= r.writes && k < 64 && T - writes[(r.writes - k) % 64] < 10000000000ull)
                        ++k;
                    writes[r.writes++ % 64] = T;
                    if (k > r.peak) r.peak = k;
                    r.last = (T - start) * 1e-9;
                }
            }
        }
        if (j == 1) start = T;
        if (j >= 2) {
            const double speed = game / wall;
            r.in_band += fabs(speed - 1) <= 0.03;
            r.slow += speed < 0.93;
            r.fast += speed > 1.07;
            r.error += fabs(speed - 1) / (nr - 2);
        }
        first = p.frame;
        game = wall = 0;
    }
    r.short_error /= r.seconds;
    r.block = f.cur;
    return r;
}

static void test_ratchet_replays(void) {
#define CAPTURE(tag)                                                                                                   \
    {                                                                                                                  \
        #tag, tag##_us, TRN(tag##_us), tag##_reports, TRN(tag##_reports)                                               \
    }
    static const struct {
        const char *name;
        const uint32_t *us;
        int n;
        const FrReport *p;
        int nr;
    } traces[] = {CAPTURE(rt_base1_r2), CAPTURE(rt_set1_r2), CAPTURE(rt_set2_r2)};
#undef CAPTURE
    for (int i = 0; i < TRN(traces); ++i) {
        for (int coarse = 0; coarse <= 1; ++coarse) {
            Replay results[3];
            for (int mode = 0; mode <= 2; ++mode) {
                Replay r = replay(traces[i].us, traces[i].n, traces[i].p, traces[i].nr, mode, coarse);
                results[mode] = r;
                printf("%s %s mode %d: writes %u peak %u last %.2fs block %.2f in3 %u slow %u fast %u MAE %.3f short "
                       "%.3f tails %u/%u\n",
                       traces[i].name, coarse ? "reports" : "frames", mode, r.writes, r.peak, r.last, r.block,
                       r.in_band, r.slow, r.fast, r.error, r.short_error, r.outside, r.seconds);
            }
            Replay r = results[2];
            CHECK(r.peak <= 6 && r.writes > 0, "%s write budget or stuck", traces[i].name);
            CHECK(r.writes < results[1].writes, "%s no rewrite reduction over SETTLE=1", traces[i].name);
            CHECK(r.slow <= 1 && r.fast <= 1 && r.error < .03, "%s large speed error", traces[i].name);
            if (coarse) {
                CHECK(r.in_band >= 25, "%s report replay off target", traces[i].name);
            } else if (i == 1) {
                // Cycling, so a final stable block would itself be suspect.
                CHECK(r.writes <= 50 && r.in_band >= 20 && r.outside <= 22 && r.short_error <= .042,
                      "cycling workload no longer tracked");
            } else {
                CHECK(r.writes <= 9 && r.last <= 65 && r.in_band >= 25 && r.outside <= 4 && fabs(r.block - 42) < 1,
                      "%s quiet tail failed to settle", traces[i].name);
            }
        }
    }
}

static Nps5Fr tracker_at(double fps) {
    Nps5Fr f = cfg_astro(0);
    CHECK(!nps5_fr_settle_cfg(&f, "2") && nps5_fr_tracking(&f), "tracker config");
    f.cur = f.ema = fps;
    f.period = 1.0 / fps;
    return f;
}

static void test_tracking_restore(void) {
    Nps5Fr f;
    double w = -1;
    // Mid-session snapshot (including an identical-rate restore) invalidates all evidence.
    Nps5FrLoad load;
    nps5_fr_load_init(&load, 8000000000ull);
    load.last_bytes = 99999999;
    load.streaming = 1;
    f = tracker_at(41.284);
    run(&f, 9, 40, 0);
    CHECK(f.tracker.history.falling == 2, "two falling samples before restore");
    CHECK(nps5_fr_tracking_adopt(&f, &load, 41.284, NAN, 24222, &w) < 0 && f.last_ns == T &&
              f.tracker.history.falling == 2 && load.streaming && w == -1,
          "NaN period with finite FPS must reject without changing state");
    CHECK(nps5_fr_tracking_adopt(&f, &load, 60, INFINITY, 16666, &w) < 0 &&
              nps5_fr_tracking_adopt(&f, &load, INFINITY, 0, 0, &w) < 0 &&
              nps5_fr_tracking_adopt(&f, &load, NAN, 1.f / 60, 16666, &w) < 0 &&
              nps5_fr_tracking_adopt(&f, &load, .5, 2.f, 2000000, &w) < 0 &&
              nps5_fr_tracking_adopt(&f, &load, 241, 1.f / 241, 4149, &w) < 0 &&
              nps5_fr_tracking_adopt(&f, &load, 41.284, 0.0242225f, 16666, &w) < 0 && f.last_ns == T,
          "bad snapshot");
    CHECK(!nps5_fr_tracking_adopt(&f, &load, 41.284, 0.0242225f, 24222, &w) && !f.last_ns &&
              !f.tracker.history.falling && !f.tracker.history.parts && !load.streaming && !load.last_bytes &&
              load.max_ns == 8000000000ull,
          "same-rate restore discards falling samples and load history");
    run(&f, 1, 8000, 0);
    CHECK(!f.settle_pauses && !f.rewrites && !f.tracker.history.falling, "snapshot splice");
    for (int i = 0; i < 90; ++i)
        run(&f, 1, 1000.0 / fmin(57, 1.14 * f.cur), 0);
    CHECK(fabs(f.cur - 57) < 1.7 && !f.probe_fails, "restored climb %.2f", f.cur);
    CHECK(nps5_fr_tracking_adopt(&f, &load, 15, 1.f / 15, 66666, &w) == 1 && f.cur == 20 && w == 20,
          "restore below floor");
    CHECK(nps5_fr_tracking_adopt(&f, &load, 5, .2f, 200000, &w) == 1 && w == 20, "valid low clamp snapshot");
    CHECK(!nps5_fr_tracking_adopt(&f, &load, 60, 1.f / 60, 16666, &w) && f.cur == 60, "pristine restore");
    CHECK(nps5_fr_tracking_adopt(&f, &load, 1, 1.f, 1000000, &w) == 1 && w == 20 &&
              nps5_fr_tracking_adopt(&f, &load, 240, 1.f / 240, 4166, &w) == 1 && w == 60,
          "cfg endpoints");

    run(&f, 9, 25, 0);
    CHECK(!nps5_fr_tracking_adopt(&f, &load, 40, .025f, 25000, &w) && f.cur == 40 && f.ema == 40 && f.period == .025 &&
              f.up_period == .025 && !f.last_ns,
          "different-rate restore reseeds both estimators");
    CHECK(!run(&f, 80, 25, 0) && f.cur == 40, "restored 40 fps stays stable");

    // Only the original controller opens timed probes. Carry a live one into mode 2.
    f = cfg_astro(1);
    f.cur = f.ema = 50;
    f.period = .02;
    f.frames = 100;
    for (int i = 0; i < 2000 && !f.probe_until_ns; ++i)
        run(&f, 1, 1000.0 / fmin(60, 1.14 * f.cur), 0);
    CHECK(f.probe_until_ns > T, "probe pending before restore");
    f.settle = 2;
    CHECK(!nps5_fr_tracking_adopt(&f, &load, 25, .04f, 40000, &w) && !f.probe_until_ns && !f.probe_next_ns,
          "restore cancels pending probe");
    CHECK(!run(&f, 100, 40, 0) && f.cur == 25 && !f.probe_fails, "no stale probe verdict");
}

static void test_tracking(void) {
    Nps5Fr f = tracker_at(60);
    double w = -1;
    f.legacy = 1;
    CHECK(!nps5_fr_tracking(&f), "legacy wins");
    f.legacy = 0;
    f.up_gain = 0;
    CHECK(!nps5_fr_tracking(&f), "UP required");
    CHECK(nps5_fr_settle_cfg(&f, "20") && !f.settle, "unknown mode");
    // In the original code a downward SETTLE is reachable via the 'up only' path.
    f = cfg_astro(1);
    CHECK(run(&f, 90, 1000.0 / 30, 1) && f.cur < 40, "original freeze leak negative control");
    for (int reason = 1; reason <= 3; ++reason) {
        f = tracker_at(50);
        run(&f, 10, 1000.0 / 30, 0); // partially armed
        run(&f, 150, 1000.0 / 30, reason);
        run(&f, 300, 1000.0 / 60, reason);
        run(&f, 1, 8600, reason);
        run(&f, 1, 450, 0);
        run(&f, f.warm_frames, 40, 0);
        run(&f, 150, 20, 0);
        CHECK(!f.rewrites && f.cur == 50 && f.tracker.history.settled, "freeze %d or warm leaked", reason);
        run(&f, 30, 1000.0 / 30, 0);
        CHECK(f.cur < 31 && f.down_steps == 1, "thaw must re-arm, reason %d", reason);
    }
    // A single short stall can contaminate just one group. Sweep window phase.
    for (int i = 0; i < 60; ++i) {
        f = tracker_at(50);
        run(&f, 100 + i, 20, 0);
        run(&f, 1, i % 2 ? 200 : 250, 0);
        run(&f, 100, 20, 0);
        CHECK(!f.rewrites && !f.settle_pauses, "one hitch caused a step at phase %d", i);
    }
    f = tracker_at(50);
    run(&f, 10, 1000.0 / 30, 0);
    run(&f, 1, 8600, 0);
    run(&f, 10, 1000.0 / 30, 0);
    run(&f, 1, 251, 0);
    CHECK(!nps5_fr_step(&f, T, 0, &w) && !nps5_fr_step(&f, T - 5000000000ull, 0, &w) && f.last_ns == T,
          "repeated or stale timestamp");
    run(&f, 200, 20, 0);
    CHECK(!f.rewrites && f.settle_pauses == 2, "pause must split evidence");
    f = tracker_at(50);
    for (int i = 0; i < 400; ++i) {
        run(&f, 1, 5, 0);
        run(&f, 1, 35, 0);
    }
    CHECK(!f.rewrites, "paired flips alias");
    f = tracker_at(50);
    run(&f, 100, 20, 0);
    CHECK(f.tracker.history.settled, "never settled at target");
    run(&f, 60, 1000.0 / 48, 0);
    CHECK(!f.rewrites, "modest change breached lock early");
    run(&f, 150, 1000.0 / 48, 0);
    CHECK(f.rewrites == 1 && fabs(f.cur - 48) < 1 && f.tracker.history.settled, "lock won't follow drift");
    f = tracker_at(60);
    run(&f, 9, 1000.0 / 30, 0);
    CHECK(!f.rewrites, "premature fall");
    run(&f, 9, 1000.0 / 30, 0);
    CHECK(f.down_steps == 1 && fabs(f.cur - 30) < .01, "capacity drop 60->30 by 600 ms");
    f = tracker_at(60);
    f.down_fast = 0;
    run(&f, 18, 1000.0 / 30, 0);
    CHECK(!f.rewrites, "DOWN_FAST off");
    run(&f, 50, 1000.0 / 30, 0);
    CHECK(f.settle_steps == 1 && fabs(f.cur - 30) < .01, "ordinary fall");
    f = tracker_at(50);
    run(&f, 8, 1000.0 / 30, 0);
    CHECK(nps5_fr_set_clamp(&f, 55, 60, &w) && w == 55, "mandatory clamp");
    run(&f, 200, 1000.0 / 55, 0);
    CHECK(f.rewrites == 1 && f.cur == 55, "stale evidence across clamp");

    // With no probe boost, the same observation must never overshoot capacity.
    f = tracker_at(40);
    f.probe = 0;
    run(&f, 30, 1000.0 / 45, 0);
    run(&f, 40, 1000.0 / 51, 0);
    CHECK(f.rewrites == 2 && fabs(f.cur - 51) < .01, "probe disabled");
    for (int rate = 30; rate <= 60; rate += 15) {
        f = tracker_at(rate);
        g_rng = 4242;
        for (int i = 0; i < 120 * rate; ++i)
            run(&f, 1, 1000.0 / (rate * noise(4)), 0);
        CHECK(!f.rewrites && f.tracker.history.settled, "jitter at %d fps caused chatter", rate);
    }

    // Closed loop, arbitrary transition phase, an immediate reversal needs the reserve.
    double worst = 0;
    for (int phase = 0; phase < 20; ++phase) {
        f = tracker_at(30);
        run(&f, 1800 + phase, 1000.0 / 30, 0);
        const uint64_t start = T;
        while (T - start < 2000000000ull && f.cur < 59.9)
            run(&f, 1, 1000.0 / fmin(60, 1.14 * f.cur), 0);
        const double seconds = (T - start) * 1e-9;
        if (seconds > worst) worst = seconds;
        CHECK(seconds <= 2 && f.cur >= 59.9 && f.rewrites <= 5, "phase %d: recovery %.3fs to %.2f", phase, seconds,
              f.cur);
        run(&f, 30, 1000.0 / 30, 0);
        CHECK(fabs(f.cur - 30) < .01 && f.rewrites == 6, "reserve after climb %d", phase);
        run(&f, 120, 1000.0 / 60, 0);
        CHECK(f.rewrites == 6 && f.tracker.limited, "seventh write before expiry");
        run(&f, 600, 1000.0 / 60, 0);
        CHECK(f.cur > 59.9 && f.rewrites == 7, "budget did not reopen");
    }
    printf("tracker closed-loop 30->60 worst %.3fs across 20 phases\n", worst);
}

int main(void) {
  Nps5Fr f;
  // steady 60 fps: no rewrites
  init(&f); CHECK(run(&f, 600, 1000.0 / 60, 0) == 0, "steady 60 fps rewrote");
  // freeze during video: wild frame times, zero rewrites, block untouched, ema untouched
  init(&f); run(&f, 100, 1000.0 / 60, 0);
  double c0 = f.cur;
  int rw = 0; for (int i = 0; i < 20; i++) { rw += run(&f, 30, 40.8, 1); rw += run(&f, 30, 16.7, 1); }
  CHECK(rw == 0 && f.cur == c0 && f.rewrites == 0, "rewrote during freeze (%d)", rw);
  // resume: first frames after freeze (warm-up) do not rewrite even at a different rate
  rw = run(&f, 59, 33.3, 0);
  CHECK(rw == 0, "rewrote during warm-up (%d)", rw);
  // sustained 30 fps afterwards: eventually follows, and only after >1 s outside the 5 % band
  rw = run(&f, 600, 33.3, 0);
  CHECK(rw >= 1 && f.cur < 40, "did not follow sustained slowdown (cur %.1f rw %d)", f.cur, rw);
  CHECK(rw <= 40, "too many rewrites (%d)", rw);
  // hysteresis: a 4 % dip never rewrites; a 1 s-short excursion (>5 %) does not either
  init(&f); CHECK(run(&f, 1200, 1000.0 / 57.6, 0) == 0 && f.rewrites == 0, "4%% dip rewrote (cur %.2f)", f.cur);
  init(&f); run(&f, 100, 1000.0 / 60, 0);
  rw = run(&f, 20, 1000.0 / 45, 0) ; rw += run(&f, 300, 1000.0 / 60, 0);
  CHECK(rw == 0, "short excursion rewrote (%d)", rw);
  // jittery video-like pattern (24.5/60/39.6 alternating bursts) without freeze stays quiet (smoothing)
  init(&f); rw = 0; for (int i = 0; i < 20; i++) { rw += run(&f, 15, 1000.0 / 24.5, 0); rw += run(&f, 15, 1000.0 / 60, 0); rw += run(&f, 15, 1000.0 / 39.6, 0); }
  CHECK(f.rewrites <= 12, "oscillating input rewrote %u times", f.rewrites);
  // legacy: rewrites readily, no freeze
  init(&f); f.legacy = 1; rw = 0; for (int i = 0; i < 20; i++) { rw += run(&f, 15, 1000.0 / 24.5, 1); rw += run(&f, 15, 1000.0 / 60, 1); }
  CHECK(rw > 5, "legacy did not rewrite (%d)", rw);
  // tuning texts: valid values are taken, anything else keeps the default (never a negative band, a wrapped time or
  // frame count, or an EMA weight outside (0, 1])
  init(&f);
  CHECK(nps5_fr_tune(&f, NULL, NULL, NULL, NULL) == 0 && f.ema_alpha == 0.02 && f.hyst_frac == 0.05 && f.hyst_ns == 1000000000ull && f.warm_frames == 60, "defaults changed");
  CHECK(nps5_fr_tune(&f, "0.1", "10", "250", "30") == 0 && f.ema_alpha == 0.1 && fabs(f.hyst_frac - 0.10) < 1e-12 && f.hyst_ns == 250000000ull && f.warm_frames == 30, "valid tuning not taken");
  CHECK(nps5_fr_tune(&f, "1", "0", "0", "0") == 0 && f.ema_alpha == 1.0 && f.hyst_frac == 0.0 && f.hyst_ns == 0 && f.warm_frames == 0, "range ends not taken");
  static const char *bad[] = {"-1", "nan", "inf", "-inf", "abc", "", "1e400", "5x", "-0.5", "1e9"};
  for (unsigned i = 0; i < sizeof bad / sizeof *bad; i++) {
    init(&f);
    CHECK(nps5_fr_tune(&f, bad[i], bad[i], bad[i], bad[i]) == 4, "bad text '%s' not counted", bad[i]);
    CHECK(f.ema_alpha == 0.02 && f.hyst_frac == 0.05 && f.hyst_ns == 1000000000ull && f.warm_frames == 60, "bad text '%s' changed the tuning", bad[i]);
  }
  init(&f); CHECK(nps5_fr_tune(&f, "0", "51", "60001", "36001") == 4 && f.ema_alpha == 0.02 && f.warm_frames == 60, "out-of-range values taken");
  // with the tuning that garbage used to produce the block must still follow a sustained slowdown
  init(&f); nps5_fr_tune(&f, "7", "-5", "-1000", "-1"); run(&f, 100, 1000.0 / 60, 0);
  rw = run(&f, 600, 33.3, 0);
  CHECK(rw >= 1 && rw <= 40 && f.cur < 40, "garbage tuning: cur %.1f after a sustained 30 fps, %d rewrites", f.cur, rw);
  // bunched guest flips (BEST) and even flips (rebased lib): the block follows the real flip rate in both
  trace_case("A1", TR_A1, TRN(TR_A1));
  trace_case("A2", TR_A2, TRN(TR_A2));
  trace_case("B1", TR_B1, TRN(TR_B1));
  trace_case("B2", TR_B2, TRN(TR_B2));
  trace_case("N1", TR_N1, TRN(TR_N1));
  // a single 1.3 s pipeline-compile stall in a steady 60 or 30 fps does not rewrite the block
  init(&f);
  run(&f, 300, 1000.0 / 60, 0);
  rw = run(&f, 1, 1300, 0) + run(&f, 600, 1000.0 / 60, 0);
  CHECK(rw == 0 && f.cur == 60, "60 fps + one stall rewrote (%d, cur %.1f)", rw, f.cur);
  init(&f);
  run(&f, 600, 1000.0 / 30, 0);
  c0 = f.cur;
  rw = run(&f, 1, 1300, 0) + run(&f, 600, 1000.0 / 30, 0);
  CHECK(rw == 0 && f.cur == c0, "30 fps + one stall rewrote (%d, cur %.1f -> %.1f)", rw, c0, f.cur);
  // sudden drop 60 -> 15 fps (below the clamp): follows down to lo
  init(&f);
  run(&f, 300, 1000.0 / 60, 0);
  run(&f, 300, 1000.0 / 15, 0);
  CHECK(f.cur == 20, "60 -> 15 fps: cur %.1f", f.cur);
  // load freeze: a phase freezes 5 s; VFS volume freezes +2 s after each busy second, at most max_ns per run, then it is
  // streaming (ignored) until 5 quiet seconds; a real load after that gets the freeze again
  {
      Nps5FrLoad L;
      nps5_fr_load_init(&L, 8000000000ull);
      uint64_t t = 1000000000ull;
      unsigned long long by = 0;
      int r = 0, ph = 0, n2 = 0;
      for (int i = 0; i < 60; i++, t += 50000000ull)
          r = nps5_fr_load_step(&L, t, ph, by); // 3 s idle
      CHECK(r == 0, "idle froze (%d)", r);
      ph = 1;
      r = nps5_fr_load_step(&L, t, ph, by);
      CHECK(r == 1, "new phase not frozen (%d)", r);
      for (int i = 0; i < 120; i++, t += 50000000ull)
          r = nps5_fr_load_step(&L, t, ph, by); // +6 s quiet
      CHECK(r == 0, "phase freeze longer than 5 s (%d)", r);
      for (int i = 0; i < 600; i++, t += 50000000ull) {
          by += 1024 * 1024;
          n2 += nps5_fr_load_step(&L, t, ph, by) == 2;
      } // 30 s of 20 MB/s
      CHECK(L.streaming && n2 >= 7 * 20 && n2 <= 11 * 20, "streaming: frozen %d frames of 600 (streaming %d)", n2,
            L.streaming);
      CHECK(nps5_fr_load_step(&L, t, ph, by) == 0, "streaming still frozen");
      for (int i = 0; i < 140; i++, t += 50000000ull)
          r = nps5_fr_load_step(&L, t, ph, by); // 7 s quiet: re-armed
      CHECK(!L.streaming && r == 0, "not re-armed after quiet (%d)", L.streaming);
      for (int i = 0; i < 60; i++, t += 50000000ull) {
          by += 1024 * 1024;
          r = nps5_fr_load_step(&L, t, ph, by);
      }
      CHECK(r == 2, "load after re-arm not frozen (%d)", r);
      nps5_fr_load_init(&L, 0);
      n2 = 0; // max 0 = the old, unlimited freeze
      for (int i = 0; i < 600; i++, t += 50000000ull) {
          by += 1024 * 1024;
          n2 += nps5_fr_load_step(&L, t, ph, by) != 0;
      }
      CHECK(n2 >= 590, "max 0 did not keep the old unlimited freeze (%d)", n2);
  }
  // the trap of rebest_a1: A1's bunched flips while the level streams 20 MB/s for 60 s. Old (unlimited freeze): the block
  // stays 60 (game speed ~35 %). New: freeze for 8 s, then the block follows the real rate.
  for (int cap = 0; cap < 2; cap++) {
      Nps5FrLoad L;
      nps5_fr_load_init(&L, cap ? 8000000000ull : 0);
      init(&f);
      unsigned long long by = 0;
      double w, sum = 0;
      int k = 0;
      for (double tt = 0; tt < 60000; k++) {
          const double d = TR_A1[k % TRN(TR_A1)];
          T += (uint64_t)(d * 1e6);
          tt += d;
          sum += d;
          by += (unsigned long long)(d * 20 * 1024 * 1024 / 1000);
          nps5_fr_step(&f, T, nps5_fr_load_step(&L, T, 1, by), &w);
      }
      const double real = 1000.0 * k / sum;
      printf("trap A1 + streaming, load cap %s: real %.1f fps, block %.1f, game speed %.0f %%\n", cap ? "8 s" : "none",
             real, f.cur, 100 * real / f.cur);
      if (cap)
          CHECK(fabs(f.cur - real) <= 0.05 * real + 1.0, "trap: block %.1f real %.1f", f.cur, real);
      else
          CHECK(f.cur == 60, "old unlimited freeze should hold 60 (cur %.1f)", f.cur);
  }
  test_level_clamp();
  test_hotkey();
  test_bound_game();
  test_video_scene();
  test_probe();
  test_video_end();
  test_down_fast();
  test_settle();
  test_block_check();
  test_ratchet_replays();
  test_tracking();
  test_tracking_restore();
  printf(fails ? "framerate_unit: %d FAILED\n" : "framerate_unit: all passed\n", fails);
  return fails != 0;
}
