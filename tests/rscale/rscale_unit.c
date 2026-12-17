// Unit test of the render-scale controller logic (pkg/runtime/core/nps5_rscale_logic.h).
//   clang -std=c11 -O1 -g -fsanitize=address,undefined -I pkg/runtime/core tests/rscale/rscale_unit.c -o /tmp/rscale_unit && /tmp/rscale_unit
#include <assert.h>
#include <stdio.h>

#include "nps5_rscale_logic.h"

static int fails;
#define CHECK(c)                                                                                                       \
    do {                                                                                                               \
        if (!(c)) {                                                                                                    \
            fprintf(stderr, "FAIL %s:%d %s\n", __FILE__, __LINE__, #c);                                                \
            fails++;                                                                                                   \
        }                                                                                                              \
    } while (0)

// Feeds frames of ms_high (at HIGH) / ms_low (at LOW) for secs seconds; returns the number of level changes.
static int run(Nps5Rs *r, double *t, double secs, double ms_high, double ms_low) {
    int changes = 0, last = r->level;
    const double end = *t + secs;
    while (*t < end) {
        const double ms = r->level == NPS5_RS_HIGH ? ms_high : ms_low;
        *t += ms * 1e-3;
        nps5_rs_frame(r, *t, ms);
        if (r->level != last) changes++, last = r->level;
    }
    return changes;
}

// Fixed 20 ms net budget. Replay timestamps in seconds, including the exact dwell and ban boundaries.
static int sample(Nps5RsBurst *b, double t, double gpu) { return nps5_rs_burst_frame(b, t, gpu, 20, 100); }

static void burst_replay(void) {
    Nps5RsBurst b;
    Nps5RsBan ban[3];
    nps5_rs_burst_defaults(&b, "1", ban, 3);
    CHECK(sample(&b, 0, 21) == 0);
    CHECK(sample(&b, .02, 20) == 0);
    CHECK(sample(&b, .04, 29) == 0);
    CHECK(sample(&b, .06, 21) == 1); // three of four
    for (int i = 1; i < 250; i++)
        CHECK(sample(&b, .06 + i * .02, 22) == 1);
    CHECK(sample(&b, 5.06, 22) == 2);
    CHECK(sample(&b, 6, 15) == 2);
    CHECK(sample(&b, 9, 15) == 2); // dwell blocks return
    CHECK(sample(&b, 10, 16) == 2); // exactly 80% breaks headroom
    CHECK(sample(&b, 11, 15) == 2);
    CHECK(sample(&b, 12.99, 15) == 2);
    CHECK(sample(&b, 13, 15) == 1);

    // A burst during dwell can still jump, and only the rung just restored gets a ban.
    CHECK(sample(&b, 13.02, 22) == 1);
    CHECK(sample(&b, 13.04, 22) == 1);
    CHECK(sample(&b, 13.06, 22) == 2);
    CHECK(sample(&b, 13.08, 30) == 2);
    CHECK(sample(&b, 13.10, 30) == 3);
    CHECK(nps5_rs_burst_level(&b) == NPS5_RS_LOW);
    CHECK(ban[0].ban_until == 0 && ban[1].ban_until == 13.06 + 60 && ban[2].ban_until == 0);
    CHECK(sample(&b, 14, 18) == 3);
    CHECK(sample(&b, 19, 18) == 2);
    CHECK(sample(&b, 20, 18) == 2);
    CHECK(sample(&b, 73, 18) == 2);
    CHECK(sample(&b, 74, 18) == 1);

    // Nonconsecutive spikes, inclusive threshold. Recovery accepts 90%, a fresh interval per rung.
    nps5_rs_burst_defaults(&b, "1", ban, 3);
    CHECK(sample(&b, 0, 30) == 0);
    CHECK(sample(&b, .02, 18) == 0);
    CHECK(sample(&b, .04, 30) == 3);
    CHECK(sample(&b, 1, 18) == 3);
    CHECK(sample(&b, 5, 18) == 3);
    CHECK(sample(&b, 5.04, 18) == 2);
    CHECK(sample(&b, 6, 18) == 2);
    CHECK(sample(&b, 7, 20) == 2);
    CHECK(sample(&b, 8, 18) == 2);
    CHECK(sample(&b, 10, 18) == 1);
    CHECK(sample(&b, 11, 18) == 1);
    CHECK(sample(&b, 13, 18) == 0);

    CHECK(nps5_rs_burst_level(&b) == NPS5_RS_HIGH);

    // A rise of exactly 1500 is safe. The original low expires after ten frames.
    for (int age = 10; age <= 11; age++) {
        nps5_rs_burst_defaults(&b, "1", ban, 3);
        b.burst_rung = 2;
        CHECK(sample(&b, 0, 10) == 0);
        for (int i = 1; i < age; i++)
            CHECK(nps5_rs_burst_frame(&b, i * .02, 10, 20, 1600) == 0);
        CHECK(nps5_rs_burst_frame(&b, age * .02, 10, 20, 1601) == (age == 10 ? 2 : 0));
    }

    // Drop the same restored rung twice, checking the actual lockout on each return.
    nps5_rs_burst_defaults(&b, "1", ban, 3);
    double t = 0;
    for (int seconds = 0; seconds <= 120; seconds += 60) {
        CHECK(sample(&b, t, 22) == 0);
        CHECK(sample(&b, t + .02, 22) == 0);
        t += .04;
        CHECK(sample(&b, t, 22) == 1);
        CHECK(ban[0].ban_until == (seconds ? t + seconds : 0));
        CHECK(sample(&b, t + 1, 12) == 1);
        t += seconds ? seconds : 5;
        CHECK(sample(&b, t - .01, 12) == 1);
        CHECK(sample(&b, t, 12) == 0);
        t += .02;
    }
    nps5_rs_burst_scene(&b);
    CHECK(ban[0].backoff_cur == 60 && ban[0].ban_until == 0);

    // Disabled input leaves the ladder untouched. Replay the same flips through the original controller.
    const char *words[] = {NULL, "0", "10"};
    for (int i = 0; i < 3; i++) {
        nps5_rs_burst_defaults(&b, words[i], ban, 3);
        Nps5RsBurst before;
        memcpy(&before, &b, sizeof b);
        Nps5Rs legacy, actual;
        nps5_rs_defaults(&legacy, 33.3);
        memcpy(&actual, &legacy, sizeof actual);
        for (int j = 1; j <= 1000; j++) {
            double now = j * .05;
            int expected = nps5_rs_frame(&legacy, now, 50);
            int level = b.enabled ? sample(&b, now, 50) : nps5_rs_frame(&actual, now, 50);
            CHECK(level == expected);
            CHECK(sample(&b, now, 50) == 0);
        }
        CHECK(legacy.switches == 1 && !memcmp(&actual, &legacy, sizeof actual));
        CHECK(!memcmp(&before, &b, sizeof b));
    }
}

int main(void) {
    burst_replay();
    Nps5Rs r;
    double t = 100;
    // A light level holds the budget: never switches.
    nps5_rs_defaults(&r, 33.3);
    nps5_rs_scene(&r, t);
    CHECK(run(&r, &t, 300, 25, 23) == 0 && r.level == NPS5_RS_HIGH);
    // Sky Garden on the laptop: 50 ms at 720p, 47 at 540p: goes low once and stays (no oscillation).
    nps5_rs_defaults(&r, 33.3);
    nps5_rs_scene(&r, t);
    const double t0 = t;
    CHECK(run(&r, &t, 600, 50, 47) == 1 && r.level == NPS5_RS_LOW);
    // ... after the warm-up (3 s) plus the 2 s sustain at a level start, not before
    nps5_rs_defaults(&r, 33.3);
    nps5_rs_scene(&r, t);
    const double ts = t;
    run(&r, &t, 4.8, 50, 47);
    CHECK(r.level == NPS5_RS_HIGH);
    run(&r, &t, 0.4, 50, 47);
    CHECK(r.level == NPS5_RS_LOW);
    // ... and the next switch waits for the dwell (20 s) even with headroom
    run(&r, &t, 19, 20, 18);
    CHECK(r.level == NPS5_RS_LOW);
    (void)t0;
    (void)ts;
    // Borderline: 720p a little over, 540p a little under the budget: the gain margin keeps it at LOW (no ping-pong).
    nps5_rs_defaults(&r, 33.3);
    nps5_rs_scene(&r, t);
    CHECK(run(&r, &t, 900, 35.5, 32.0) == 1 && r.level == NPS5_RS_LOW);
    // A level that gets lighter: LOW, then back HIGH after up_s of real headroom (20 ms at 540p).
    nps5_rs_defaults(&r, 33.3);
    nps5_rs_scene(&r, t);
    run(&r, &t, 60, 50, 47);
    CHECK(r.level == NPS5_RS_LOW);
    CHECK(run(&r, &t, 60, 22, 20) == 1 && r.level == NPS5_RS_HIGH);
    // Bounce: back up, then over budget within 60 s: down again and the next return is banned for 120 s.
    run(&r, &t, 25, 40, 30);
    CHECK(r.level == NPS5_RS_LOW && r.bounces == 1);
    const double tb = t;
    while (t < tb + 100) {
        t += 0.02;
        nps5_rs_frame(&r, t, 20);
    }
    CHECK(r.level == NPS5_RS_LOW); // banned
    while (t < tb + 140) {
        t += 0.02;
        nps5_rs_frame(&r, t, 20);
    }
    CHECK(r.level == NPS5_RS_HIGH); // ban over
    // Hitches (loads) are not counted and restart the warm-up.
    nps5_rs_defaults(&r, 33.3);
    nps5_rs_scene(&r, t);
    for (int i = 0; i < 2000; i++) {
        t += (i % 20 == 0) ? 1.0 : 0.02;
        nps5_rs_frame(&r, t, (i % 20 == 0) ? 1000 : 20);
    }
    CHECK(r.level == NPS5_RS_HIGH && r.ema_ms < 21);
    // Hold on load: a level that streams at 130 ms (not a hitch: under hitch_ms) does not switch to LOW; the same series switches
    // without the gate; after hold_s with a normal-but-slow frame time it does switch.
    for (int gate = 0; gate < 2; gate++) {
        Nps5Rs h;
        nps5_rs_defaults(&h, 33.3);
        h.hold_on_load = gate;
        double th = 1000;
        nps5_rs_scene(&h, th);
        CHECK(nps5_rs_hold(&h, th + 1) == gate);
        for (int i = 0; i < 20 * 8; i++) { // 20 s at 130 ms: over budget, during the hold
            th += 0.13;
            nps5_rs_frame(&h, th, 130);
        }
        CHECK((h.level == NPS5_RS_LOW) == !gate);
        if (gate) {
            CHECK(nps5_rs_hold(&h, th) == 1);
            for (int i = 0; i < 75 * 8; i++) { // past hold_s, still streaming: held up to stream_max_s
                th += 0.13;
                nps5_rs_frame(&h, th, 130);
            }
            CHECK(th - 1000 > 90 && h.level == NPS5_RS_HIGH);
            for (int i = 0; i < 80 * 8; i++) { // past stream_max_s: released
                th += 0.13;
                nps5_rs_frame(&h, th, 130);
            }
            CHECK(h.level == NPS5_RS_LOW);
            CHECK(nps5_rs_hold(&h, th) == 0);
            nps5_rs_scene(&h, th); // a new scene restarts the hold
            CHECK(nps5_rs_hold(&h, th + 5) == 1 && nps5_rs_hold(&h, th + 61) == 0);
            h.hold_on_load = 0;
            CHECK(nps5_rs_hold(&h, th + 5) == 0);
        }
    }
    { // slow but not streaming (50 ms, under stream_ms): switched once hold_s is over, not before
        Nps5Rs h;
        nps5_rs_defaults(&h, 33.3);
        h.hold_on_load = 1;
        double th = 0;
        nps5_rs_scene(&h, th);
        int at = -1;
        for (int i = 0; i < 100 * 20 && at < 0; i++) {
            th += 0.05;
            nps5_rs_frame(&h, th, 50);
            if (h.level == NPS5_RS_LOW) at = (int)th;
        }
        CHECK(at >= 60 && at <= 66);
    }
    // Modes and the per-level table.
    CHECK(nps5_rs_mode("auto") == NPS5_RS_AUTO && nps5_rs_mode("720") == NPS5_RS_FORCE_HIGH &&
          nps5_rs_mode(" 540\n") == NPS5_RS_FORCE_LOW && nps5_rs_mode("1080") == -1 && nps5_rs_mode(NULL) == -1 &&
          nps5_rs_mode("LOW") == NPS5_RS_FORCE_LOW);
    CHECK(nps5_rs_table("underwater_aerial_garden=540,*=720", "underwater_aerial_garden", 0) == NPS5_RS_FORCE_LOW);
    CHECK(nps5_rs_table("underwater_aerial_garden=540,*=720", "hub", 0) == NPS5_RS_FORCE_HIGH);
    CHECK(nps5_rs_table("a=540,b=auto", "c", NPS5_RS_FORCE_HIGH) == NPS5_RS_FORCE_HIGH);
    CHECK(nps5_rs_table("a=540,b=auto", "b", NPS5_RS_FORCE_HIGH) == NPS5_RS_AUTO);
    CHECK(nps5_rs_table("a=9", "a", 0) == -2 && nps5_rs_table("=540", "a", 0) == -2 &&
          nps5_rs_table("a b=540", "a", 0) == -2);
    CHECK(nps5_rs_table(NULL, "a", 1) == 1 && nps5_rs_table("", "a", 2) == 2);
    if (fails) return 1;
    printf("rscale_unit: ok\n");
    return 0;
}
