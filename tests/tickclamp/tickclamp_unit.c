// Host test of the [tickclamp] / [gametime] logic (pkg/runtime/modules/libSceAnyPS5/nps5_tickclamp_logic.h).
// Build/run: tools/tickclamp_unit.sh
//
// Besides the parser / decision / probe checks it replays frame-interval traces through a port of the title's tick
// scheduler (the frame-time clamp it raises), so the expected game speed before and after is part of the test.
#include "../../pkg/runtime/modules/libSceAnyPS5/nps5_tickclamp_logic.h"
#include <math.h>
#include <stdio.h>

static int fails, checks;
#define CHECK(c, ...)                                                                                                  \
    do {                                                                                                               \
        checks++;                                                                                                      \
        if (!(c)) {                                                                                                    \
            fails++;                                                                                                   \
            printf("FAIL %s:%d: ", __FILE__, __LINE__);                                                                \
            printf(__VA_ARGS__);                                                                                       \
            printf("\n");                                                                                              \
        }                                                                                                              \
    } while (0)

// ---- port of the title's fixed-step tick scheduler (accumulator mode), float32 like the guest
// d = min(dt, maxdt); N = roundf(d*60) adjusted by +-1 from a carry, N changes by at most 1 per frame; every tick = 1/60 s.
typedef struct {
    float maxdt, carry;
    int n, idle;
} Sched;
static const float TICK = 0.016666668f; // 0x3c888889
static void sched_init(Sched *s, int ticks) {
    s->maxdt = (float)ticks * TICK;
    s->carry = 0;
    s->n = 1;
    s->idle = 0;
}
static int sched_frame(Sched *s, float dt) {
    const float d = (dt - s->maxdt >= 0) ? s->maxdt : dt;
    s->idle++;
    const int prev = s->n;
    int ecx = 0;
    if (d > TICK * 0.75f) ecx = (int)roundf(d / TICK);
    const float thr = TICK - d / 4.0f;
    const float rem = (d - (float)ecx * TICK) + s->carry;
    int want = ((-thr) > rem && ecx != 0) ? ecx - 1 : ecx + (rem > thr ? 1 : 0);
    int n = want < prev - 1 ? prev - 1 : want;
    if (n > prev + 1) n = prev + 1;
    s->n = n;
    float carry = (float)(n - ecx) * -TICK + rem;
    if ((d * 0.02f) / (float)(s->idle > 0 ? s->idle : 1) > fabsf(carry)) carry = 0;
    s->carry = carry;
    if (n) s->idle = 0;
    return n;
}
// game seconds per wall second over a trace (ms), cycled for `secs` of wall time
static double speed(const double *ms, int count, int ticks, double secs) {
    Sched s;
    sched_init(&s, ticks);
    double wall = 0, game = 0;
    for (int i = 0; wall < secs; i = (i + 1) % count) {
        wall += ms[i] * 1e-3;
        game += sched_frame(&s, (float)(ms[i] * 1e-3)) * (double)TICK;
    }
    return game / wall;
}
static double steady(double fps, int ticks) {
    const double ms = 1000.0 / fps;
    return speed(&ms, 1, ticks, 60.0);
}

// Frame intervals (ms) of two runs of the title (the game's flip submits, sceVideoOutGetFlipStatus submitProcessTimeCounter
// differences): walking (ry_rv10a 140-150 s, 23 fps) and standing in the first level (ry_i4p 100-110 s, 27 fps).
static const double WALK[] = {45.0, 46.2, 51.3, 39.3, 38.4, 42.6, 44.7, 40.8, 41.4, 38.1, 40.5, 40.0, 39.8,
                              42.2, 41.9, 39.5, 40.1, 40.6, 41.0, 42.7, 37.1, 41.5, 40.4, 40.6, 41.2, 39.5,
                              42.4, 44.7, 42.7, 40.6, 41.3, 42.0, 42.6, 50.5, 43.9, 53.4, 42.4, 40.0, 39.1,
                              42.6, 39.7, 44.1, 40.3, 42.4, 40.8, 43.1, 42.7, 43.8, 42.8, 42.2, 43.6, 41.2,
                              40.2, 54.5, 42.8, 41.8, 47.4, 55.8, 48.8, 55.6, 44.2, 50.9, 45.3, 47.6};
static const double STAND[] = {35.8, 34.3, 34.5, 35.5, 38.6, 42.2, 41.5, 43.2, 43.1, 43.0, 40.6, 36.0, 36.2,
                               35.2, 35.9, 41.5, 43.3, 42.2, 43.6, 44.8, 41.9, 34.7, 37.4, 46.4, 44.9, 76.0,
                               37.1, 37.9, 40.5, 37.6, 37.1, 35.8, 37.1, 35.3, 36.2, 36.0, 35.6, 34.6, 37.9,
                               34.4, 35.1, 33.7, 32.9, 34.0, 34.0, 34.0, 33.6, 33.0, 33.2, 34.4, 35.3, 37.3,
                               37.3, 40.1, 37.1, 37.4, 36.3, 36.1, 35.6, 35.7, 34.6, 36.8, 37.4, 35.1};
#define N(a) (int)(sizeof a / sizeof *a)

static void test_parse(void) {
    Nps5TickClampCfg c;
    CHECK(nps5_tickclamp_parse("0x81c7928,0x743a760,0xa4,4,0xa0:2", &c), "full spec");
    CHECK(c.slot == 0x81c7928 && c.vtable == 0x743a760 && c.off == 0xa4 && c.ticks == 4, "fields %llx %llx %x %u",
          (unsigned long long)c.slot, (unsigned long long)c.vtable, c.off, c.ticks);
    CHECK(c.mode_off == 0xa0 && c.mode_val == 2 && c.hz == 60.0, "mode %x=%u hz %g", c.mode_off, c.mode_val, c.hz);
    CHECK(nps5_tickclamp_parse("81c7928,743a760,a4,3", &c) && c.ticks == 3 && c.mode_off == 0, "no 0x, no mode");
    CHECK(nps5_tickclamp_parse("81c7928,743a760,a4,3,30", &c) && c.hz == 30.0, "hz field");
    CHECK(nps5_tickclamp_parse("81c7928,743a760,a4,6,a0:2,120", &c) && c.hz == 120.0 && c.mode_val == 2, "mode + hz");
    CHECK(!nps5_tickclamp_parse(NULL, &c) && !nps5_tickclamp_parse("", &c), "empty = off");
    CHECK(!nps5_tickclamp_parse("0x81c7928,0x743a760,0xa4", &c), "missing ticks");
    CHECK(!nps5_tickclamp_parse("0x81c7928,0x743a760,0xa4,1", &c), "ticks 1 (would slow the game) refused");
    CHECK(!nps5_tickclamp_parse("0x81c7928,0x743a760,0xa4,17", &c), "ticks 17 refused");
    CHECK(!nps5_tickclamp_parse("0x81c7928,0x743a760,0xa5,4", &c), "unaligned offset");
    CHECK(!nps5_tickclamp_parse("0,0x743a760,0xa4,4", &c), "slot 0");
    CHECK(!nps5_tickclamp_parse("0x81c7928,0,0xa4,4", &c), "vtable 0");
    CHECK(!nps5_tickclamp_parse("0x81c7928,0x743a760,0xa4,4,0xa0", &c),
          "mode word without :value is refused, not read as a tick rate");
    CHECK(!nps5_tickclamp_parse("0x81c7928,0x743a760,0xa4,4,0xa0:", &c), "mode without value");
    CHECK(!nps5_tickclamp_parse("0x81c7928,0x743a760,0xa4,4,5", &c), "hz 5 refused");
    CHECK(!nps5_tickclamp_parse("0x81c7928,0x743a760,0xa4,4,60.5", &c), "fractional hz refused");
    CHECK(!nps5_tickclamp_parse("0x81c7928,0x743a760,0xa4,4x", &c), "junk after ticks");
    CHECK(!nps5_tickclamp_parse("zz,0x743a760,0xa4,4", &c), "junk slot");
}

static void test_whole_and_decide(void) {
    const float g2 = 2.0f * TICK, g4 = 4.0f * TICK; // what the guest's ctor computes / what we write
    CHECK(nps5_tickclamp_whole_ticks(g2, 60.0) == 2, "2/60 as the guest builds it");
    CHECK(nps5_tickclamp_whole_ticks(g4, 60.0) == 4, "4/60");
    CHECK(nps5_tickclamp_whole_ticks(1.0f / 30.0f, 60.0) == 2, "1/30 rounded differently is still 2 ticks");
    CHECK(nps5_tickclamp_whole_ticks(0.05f, 60.0) == 3, "0.05 = 3/60");
    CHECK(nps5_tickclamp_whole_ticks(0.04f, 60.0) == 0, "0.04 is not n/60");
    CHECK(nps5_tickclamp_whole_ticks(0.0f, 60.0) == 0 && nps5_tickclamp_whole_ticks(-g2, 60.0) == 0, "0 / negative");
    CHECK(nps5_tickclamp_whole_ticks(NAN, 60.0) == 0 && nps5_tickclamp_whole_ticks(INFINITY, 60.0) == 0, "nan / inf");
    CHECK(nps5_tickclamp_whole_ticks(17.0f * TICK, 60.0) == 0, "17 ticks out of range");

    Nps5TickClampCfg c;
    nps5_tickclamp_parse("0x81c7928,0x743a760,0xa4,4,0xa0:2", &c);
    CHECK(nps5_tickclamp_target(&c) == g4, "target bits = 4.0f * 1/60f");
    CHECK(nps5_tickclamp_decide(&c, 0, 0, 0, 0) == NPS5_TC_WAIT, "no object yet");
    CHECK(nps5_tickclamp_decide(&c, 0x2000, 0x743a678, 2, g2) == NPS5_TC_WAIT, "base-class vtable (mid-construction)");
    CHECK(nps5_tickclamp_decide(&c, 0x2000, 0x743a760, 0, g2) == NPS5_TC_WAIT,
          "frame-locked mode 0: not ours to change");
    CHECK(nps5_tickclamp_decide(&c, 0x2000, 0x743a760, 2, g2) == NPS5_TC_WRITE, "the game's 2-tick clamp -> write");
    CHECK(nps5_tickclamp_decide(&c, 0x2000, 0x743a760, 2, g4) == NPS5_TC_OK, "already ours");
    CHECK(nps5_tickclamp_decide(&c, 0x2000, 0x743a760, 2, 3.0f * TICK) == NPS5_TC_WRITE,
          "another whole clamp -> write");
    CHECK(nps5_tickclamp_decide(&c, 0x2000, 0x743a760, 2, 0.04f) == NPS5_TC_FOREIGN, "unknown value left alone");
    CHECK(nps5_tickclamp_decide(&c, 0x2000, 0x743a760, 2, NAN) == NPS5_TC_FOREIGN, "nan left alone");
    Nps5TickClampCfg nm;
    nps5_tickclamp_parse("0x81c7928,0x743a760,0xa4,4", &nm);
    CHECK(nps5_tickclamp_decide(&nm, 0x2000, 0x743a760, 7, g2) == NPS5_TC_WRITE,
          "without a mode check the mode is ignored");
}

static void test_speed(void) {
    // the game's own clamp (2 ticks) vs the raised one (4 ticks)
    CHECK(fabs(steady(60.0, 2) - 1.0) < 0.005, "60 fps: real time (%.4f)", steady(60.0, 2));
    CHECK(fabs(steady(40.0, 2) - 1.0) < 0.02, "40 fps (1.5 ticks/frame): real time (%.4f)", steady(40.0, 2));
    CHECK(fabs(steady(30.0, 2) - 1.0) < 0.02, "30 fps: real time (%.4f)", steady(30.0, 2));
    CHECK(fabs(steady(26.5, 2) - 0.8833) < 0.01, "26.5 fps, game clamp: 0.883 (%.4f)", steady(26.5, 2));
    CHECK(fabs(steady(20.0, 2) - 0.6667) < 0.01, "20 fps, game clamp: 0.667 (%.4f)", steady(20.0, 2));
    CHECK(fabs(steady(26.5, 4) - 1.0) < 0.02, "26.5 fps, 4 ticks: real time (%.4f)", steady(26.5, 4));
    CHECK(fabs(steady(20.0, 4) - 1.0) < 0.02, "20 fps, 4 ticks: real time (%.4f)", steady(20.0, 4));
    CHECK(fabs(steady(15.0, 4) - 1.0) < 0.02, "15 fps, 4 ticks: real time (%.4f)", steady(15.0, 4));
    CHECK(fabs(steady(12.0, 4) - 0.8) < 0.02, "12 fps, 4 ticks: clamp again (0.8: %.4f)", steady(12.0, 4));
    const double w2 = speed(WALK, N(WALK), 2, 60), w4 = speed(WALK, N(WALK), 4, 60);
    const double s2 = speed(STAND, N(STAND), 2, 60), s4 = speed(STAND, N(STAND), 4, 60);
    printf("trace WALK  (23 fps): game clamp %.3f  raised %.3f\n", w2, w4);
    printf("trace STAND (27 fps): game clamp %.3f  raised %.3f\n", s2, s4);
    CHECK(w2 > 0.74 && w2 < 0.80, "walk trace slow with the game clamp (%.3f)", w2);
    CHECK(s2 > 0.86 && s2 < 0.94, "stand trace slow with the game clamp (%.3f)", s2);
    CHECK(fabs(w4 - 1.0) < 0.02, "walk trace real time with 4 ticks (%.3f)", w4);
    CHECK(fabs(s4 - 1.0) < 0.02, "stand trace real time with 4 ticks (%.3f)", s4);
    // at or above 30 fps the tick sequence is identical: the raise changes nothing there
    Sched a, b;
    sched_init(&a, 2);
    sched_init(&b, 4);
    int same = 1;
    for (int i = 0; i < 2000; i++) {
        const float dt = (float)((16.0 + (i * 7919 % 173) / 10.0) * 1e-3); // 16.0 .. 33.2 ms, scrambled
        same &= sched_frame(&a, dt) == sched_frame(&b, dt);
    }
    CHECK(same, "dt <= 1/30 s: identical ticks with the raised clamp");
    // after a 0.5 s hitch the raised clamp still bounds the catch-up: at most 4 ticks in that frame, N slews by 1
    sched_init(&b, 4);
    for (int i = 0; i < 50; i++)
        sched_frame(&b, 0.016f);
    const int n1 = sched_frame(&b, 0.5f), n2 = sched_frame(&b, 0.5f), n3 = sched_frame(&b, 0.5f);
    CHECK(n1 == 2 && n2 == 3 && n3 == 4, "hitch: N slews 1->2->3->4 (%d %d %d)", n1, n2, n3);
}

static void test_gametime(void) {
    uint64_t a = 0;
    int f64 = -1;
    CHECK(nps5_gametime_parse("0x8016db8:f32", &a, &f64) && a == 0x8016db8 && f64 == 0, "f32 probe");
    CHECK(nps5_gametime_parse("8016db8", &a, &f64) && f64 == 0, "default f32");
    CHECK(nps5_gametime_parse("0x7e31a50:f64", &a, &f64) && f64 == 1, "f64 probe");
    CHECK(!nps5_gametime_parse("0x8016db8:f16", &a, &f64) && !nps5_gametime_parse("", &a, &f64) &&
              !nps5_gametime_parse("0", &a, &f64) && !nps5_gametime_parse("0x10q", &a, &f64),
          "bad probes");
    Nps5GameTime g;
    memset(&g, 0, sizeof g);
    Nps5GameTimeWin w;
    uint64_t t = 1000000000ull;
    double game = 10.0;
    int wins = 0;
    double sp = 0;
    // 26.5 fps, 2 ticks per frame (the game clamp): 0.883
    for (int i = 0; i < 400; i++) {
        t += (uint64_t)(1e9 / 26.5);
        game += 2 * (double)TICK;
        if (nps5_gametime_feed(&g, t, game, 5000000000ull, &w)) {
            wins++;
            sp = w.speed;
        }
    }
    CHECK(wins == 3, "three 5 s windows in 15.1 s (%d)", wins);
    CHECK(fabs(sp - 0.8833) < 0.002, "window speed 0.883 (%.4f)", sp);
    CHECK(fabs(w.flips / w.wall_s - 26.5) < 0.3, "window fps 26.5 (%.2f)", w.flips / w.wall_s);
    // level reload: the clock restarts at 0 -> window restarts, no negative speed
    game = 0.0;
    t += 37000000ull;
    CHECK(!nps5_gametime_feed(&g, t, game, 5000000000ull, &w) && g.resets == 1, "reset counted");
    wins = 0;
    for (int i = 0; i < 300; i++) {
        t += (uint64_t)(1e9 / 26.5);
        game += 1.0 / 26.5; // raised clamp: real time
        if (nps5_gametime_feed(&g, t, game, 5000000000ull, &w)) {
            wins++;
            sp = w.speed;
        }
    }
    CHECK(wins >= 1 && fabs(sp - 1.0) < 0.002, "after the reset: real time (%.4f)", sp);
    CHECK(w.tot_speed > 0.88 && w.tot_speed < 1.0, "total speed mixes both phases (%.4f)", w.tot_speed);
    CHECK(!nps5_gametime_feed(&g, t + 1000, NAN, 5000000000ull, &w), "nan sample ignored");
}

int main(void) {
    test_parse();
    test_whole_and_decide();
    test_speed();
    test_gametime();
    printf("tickclamp_unit: %d checks, %d failed\n", checks, fails);
    return fails ? 1 : 0;
}
