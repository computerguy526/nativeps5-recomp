// SPDX-License-Identifier: GPL-2.0-or-later
//
// Pure decision logic of the real-time-speed block ([framerate], nps5_anyps5.c), kept free of guest memory and clocks so
// tests/framerate/framerate_unit.c can drive it. One call per game frame (AGC flip).
//   freeze   while a video (sceAvPlayer) plays or the title is loading: no measurement, no rewrite; the block keeps its
//            last value. After the freeze ends a warm-up of warm_frames frames runs (EMA restarts from the block value).
//   smooth   EMA (alpha ema_alpha; 0.2 in the first 60 frames and in a warm-up) of the frame PERIOD, rate = 1 / period,
//            clamped to lo..hi. The period is linear in the flip times, so guest flips that come in bunches (16 ms, then
//            90 ms) average to the real rate; the old EMA of the clamped per-frame rate read 9-23 fps too high on them
//            (rebest_a1/a2, work/research/pacefix-2026-11-20.md). One interval counts at most max(3 periods, 2.5 / lo)
//            so a single compile stall does not move the estimate.
//   load     nps5_fr_load_step: a new level phase freezes for 5 s; VFS volume (> 6 MB in a second, +2 s) freezes for
//            at most load_max_ns per run of busy seconds, then counts as streaming (ignored) until 5 quiet seconds.
//            Without the cap, a slow game streams for longer and the freeze held the block for 30-50 s.
//   hysteresis  a rewrite happens only when the smoothed rate differs from the block by more than hyst_frac for longer
//            than hyst_ns, continuously. (Near the limit the rate snaps to hi, as before.)
//   legacy   NPS5_FRAMERATE_LEGACY=1: the old behaviour (fast EMA, rewrite at >= 0.75 fps change, no freeze).
//   up       NPS5_FRAMERATE_UP=1 (or a gain 1.05..2; off by default): the game does not run much faster than its block (ASTRO:
//            about 1.14 x the block's rate, meshfix 2026-12-13: title at 35.9 fps on a block of 31.4 frozen by a video, hub 32 fps
//            on 28.8 frozen by a level's start, both with the GPU half idle), so a block pulled down by a load or a stall
//            can only climb back 14 % a step, one step per 1-2 s: 10-20 s of low frame rate after every load. With the word a
//            rate above the block by more than the band for up_hyst_ns (250 ms) moves the block to gain x the rate at once (1.15;
//            the 0.94 snap to hi stays), also while a level loads (phase / VFS freeze: a load only makes frames slower, so a rate
//            above the block is never one of its stalls) and during the warm-up; downward moves are as before. The step above the
//            rate it can reach costs one downward move (game speed 1/gain for ~1 s).
//   video=scene  NPS5_FRAMERATE_VIDEO=scene (default all = the old rule; meshdesign 2026-12-13 4.3): a player freezes the
//            block only while it counts as full-screen: it has not looped yet and has played for less than
//            NPS5_FRAMERATE_VIDEO_MAX_MS (120000). A looped or over-long video (ASTRO's wall how-to screen inside a level,
//            looped 14 times in psm8 and holding the block at 48.2 for 80 s) is scenery: normal measurement. The rule per
//            player is nps5_fr_video_player_freezes (nps5_fr_video.h, shared with the player shim). With UP on, the upward
//            move is also allowed during a video freeze: a rate above the block is never caused by the video.
//   down     NPS5_FRAMERATE_DOWN_FAST=1 (with UP; meshnow 12-13): the fast EMA below the block by more than 10 % for 300 ms moves
//            the block down at once to that rate, at most 25 % of the block a step (a bounded step; another one may follow after
//            300 ms). Not during a freeze, a warm-up or a probe's verdict. Without it the slow EMA (alpha 0.02) plus the 1-s
//            hysteresis took 2-5 s to follow a heavier view: a scene cycling light/heavy (b2 sky_aztec, mn_vid_scene) ran 26 % of
//            its 100-frame windows under 93 % game speed after the probe had lifted the block in a light phase.
//   probe    NPS5_FRAMERATE_UP_PROBE=1 (with UP): the upward move becomes a probe. Step 1.08 x the rate (snap to hi from
//            0.97 x hi), then a 500-ms verdict on the fast EMA: above the new block by more than the band -> confirmed at
//            once (the next probe may follow); at the end of the window rate >= 0.97 x block -> confirmed; below -> fast
//            down to the measured rate at once (no hysteresis) and no new probe for a back-off that doubles per failure
//            (2, 4, ... 32 s). The back-off resets on a load freeze (phase / VFS: a new scene opens a phase) and when the
//            rate falls more than 10 % under the block. A freeze cancels a pending verdict (no fast down from a load's or a
//            video's frames). In a GPU-bound scene a failed probe costs ~7 % slow motion for 0.5 s, at most every 32 s,
//            instead of 13-18 % for 1-3 s every few seconds (psm8 level: 29 rewrites in 157 s).
//   settle   NPS5_FRAMERATE_SETTLE=1 (with UP; ratchet 2026-12-14, off by default): the block follows the MEAN flip rate
//            (frames / time over whole windows, not an EMA) when no probe verdict is pending: the joint mean of two 500-ms
//            windows in a row more than 3 % above or below the block moves it to that mean (1 s of flips: one long frame
//            pulls a single window ~8 %, and bunched flips alias with one window). While climbing (the last move was up) a
//            250-ms window (>= 8 even frames: none over 2 x the mean) whose mean is > 1.10 x the block moves it at once: the block holds the game back
//            (~1.14 x the block), ~14 % per 0.25 s. An up move never goes above the achieved rate, so it costs no game speed
//            and needs no verdict; a down move goes to what the scene allowed with room to spare. It runs in the probe's
//            back-off, below the probe band, in the warm-up and while a load is measured; DOWN_FAST still takes > 10 % falls
//            first. One flip interval over 250 ms (a save-state write, a compile, a window drag) is a pause: no EMA, no
//            window, a pending probe verdict and the down / hysteresis timers are cancelled (psm15 frame 54553: an 8.6-s F10
//            write failed a pending probe, 54.2 -> 45.9, ~290 frames to climb back). Without the word, on a GPU-bound scene the
//            1.08 x probe failed, landed on the momentary EMA and backed off up to 32 s, and the slow EMA follow is skipped
//            whenever the fast rate is above the block: the block parked 3-7 % under the real rate and the game ran fast for
//            minutes (USER psm15 playtest 12-13: hub 45 fps on a block of 42.6, game speed 1.04-1.07 for ~80 s); after a long
//            heavy stretch a scene that got light stayed on the old block for up to the 32-s back-off.
//   SETTLE=2 with UP selects nps5_fr_tracking_step instead of all of the above
//   automatic decisions. See nps5_fr_tracking.h for evidence and write limits.
#pragma once
#include <math.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include "nps5_fr_video.h"
#include "nps5_fr_tracking.h"

typedef struct {
  int legacy;
  double lo, hi, ema_alpha, hyst_frac;
  uint64_t hyst_ns;
  uint32_t warm_frames;
  // state
  uint64_t last_ns, off_since_ns;
  double ema, cur, period; // ema = 1 / period (rate, for logs and legacy); period in s (0 = start from 1 / ema)
  uint32_t frames, warm, rewrites, frozen_frames;
  int was_frozen;
  double up_gain; // NPS5_FRAMERATE_UP: 0 = off
  uint64_t up_hyst_ns, up_since_ns;
  int measured_frozen; // up: the EMA went on through the freeze
  double up_period; // up: a faster EMA of the period (alpha 0.1) that the upward move looks at
  int video_scene; // NPS5_FRAMERATE_VIDEO=scene: up also during a video freeze (the freeze rule is the caller's)
  int probe; // NPS5_FRAMERATE_UP_PROBE=1
  uint64_t probe_until_ns; // probe: end of the pending verdict window (0 = none)
  uint64_t probe_next_ns; // probe: no new probe before this time (back-off)
  uint64_t probe_backoff_ns; // probe: the next failure's back-off
  uint32_t probe_steps, probe_ok, probe_fails;
  int down_fast; // NPS5_FRAMERATE_DOWN_FAST=1
  uint64_t down_since_ns;
  uint32_t down_steps;
  int settle; // 0 off, 1 original, 2 tracker
  uint32_t settle_n, settle_steps; // frames in the current settle window; settle moves
  double settle_t, settle_cur,
      settle_max; // its time (s); the block value the window was started on; its longest interval
  uint32_t settle_pn; // settle: frames of the previous window when its mean was under the block (0 = it was not)
  double settle_pt; // its time (s)
  int settle_climb; // settle: the last move was up
  uint32_t settle_pauses; // settle: intervals > NPS5_FR_PAUSE_S skipped as pauses
  Nps5FrTracker tracker; // SETTLE=2 only, independent of the EMA/probe state above
} Nps5Fr;
#define NPS5_FR_SETTLE_FRAC 0.03
#define NPS5_FR_SETTLE_WINDOW_S 0.5
#define NPS5_FR_PAUSE_S 0.25
#define NPS5_FR_DOWN_FRAC 0.10
#define NPS5_FR_DOWN_HYST_NS 300000000ull
#define NPS5_FR_DOWN_MOST 0.25
#define NPS5_FR_PROBE_STEP 1.08
#define NPS5_FR_PROBE_WINDOW_NS 500000000ull
#define NPS5_FR_PROBE_BACKOFF0_NS 2000000000ull
#define NPS5_FR_PROBE_BACKOFF_MAX_NS 32000000000ull

static inline void nps5_fr_defaults(Nps5Fr *f, double lo, double hi) {
  f->legacy = 0; f->lo = lo; f->hi = hi; f->ema_alpha = 0.02; f->hyst_frac = 0.05; f->hyst_ns = 1000000000ull; f->warm_frames = 60;
  f->last_ns = f->off_since_ns = 0;
  f->ema = f->cur = hi;
  f->period = 0;
  f->frames = f->warm = f->rewrites = f->frozen_frames = 0;
  f->was_frozen = 0;
  f->up_gain = 0;
  f->up_hyst_ns = 250000000ull;
  f->up_since_ns = 0;
  f->measured_frozen = 0;
  f->up_period = 0;
  f->video_scene = 0;
  f->probe = 0;
  f->probe_until_ns = f->probe_next_ns = 0;
  f->probe_backoff_ns = NPS5_FR_PROBE_BACKOFF0_NS;
  f->probe_steps = f->probe_ok = f->probe_fails = 0;
  f->down_fast = 0;
  f->down_since_ns = 0;
  f->down_steps = 0;
  f->settle = 0;
  f->settle_n = f->settle_steps = 0;
  f->settle_t = f->settle_cur = f->settle_max = 0;
  f->settle_pauses = 0;
  f->settle_pn = 0;
  f->settle_pt = 0;
  f->settle_climb = 0;
  f->tracker = (Nps5FrTracker){0};
}
// NPS5_FRAMERATE_SETTLE text: unset / "0" -> off, "1" -> original, "2" -> tracker (both need UP).
static inline int nps5_fr_settle_cfg(Nps5Fr *f, const char *text) {
    if (!text || !*text || !strcmp(text, "0")) {
        f->settle = 0;
        return 0;
    }
    if (!strcmp(text, "1")) {
        f->settle = 1;
        return 0;
    }
    if (!strcmp(text, "2")) {
        f->settle = 2;
        return 0;
    }
    f->settle = 0;
    return 1;
}
// NPS5_FRAMERATE_DOWN_FAST text: unset / "0" -> off, "1" -> on (with UP). Returns 1 when the text was ignored.
static inline int nps5_fr_down_cfg(Nps5Fr *f, const char *text) {
    if (!text || !*text || !strcmp(text, "0")) {
        f->down_fast = 0;
        return 0;
    }
    if (!strcmp(text, "1")) {
        f->down_fast = 1;
        return 0;
    }
    f->down_fast = 0;
    return 1;
}

// NPS5_FRAMERATE_VIDEO text: unset / "" / "all" -> 0 (every playing video freezes, the old rule), "scene" -> 1. Returns 1
// when the text was ignored (the default stays).
static inline int nps5_fr_video_cfg(Nps5Fr *f, const char *text) {
    if (!text || !*text || !strcmp(text, "all")) {
        f->video_scene = 0;
        return 0;
    }
    if (!strcmp(text, "scene")) {
        f->video_scene = 1;
        return 0;
    }
    f->video_scene = 0;
    return 1;
}
// NPS5_FRAMERATE_UP_PROBE text: unset / "0" -> off, "1" -> on. Takes effect only with UP on (the caller logs otherwise).
// Returns 1 when the text was ignored.
static inline int nps5_fr_probe_cfg(Nps5Fr *f, const char *text) {
    if (!text || !*text || !strcmp(text, "0")) {
        f->probe = 0;
        return 0;
    }
    if (!strcmp(text, "1")) {
        f->probe = 1;
        return 0;
    }
    f->probe = 0;
    return 1;
}
static inline void nps5_fr_probe_reset(Nps5Fr *f) {
    f->probe_next_ns = 0;
    f->probe_backoff_ns = NPS5_FR_PROBE_BACKOFF0_NS;
}

// NPS5_FRAMERATE_UP text -> gain: unset / "0" -> 0 (off), "1" -> 1.15, 1.05..2 -> that. Returns 1 when the text was ignored.
static inline int nps5_fr_up_cfg(Nps5Fr *f, const char *text) {
    if (!text || !*text) return 0;
    char *end = NULL;
    const double v = strtod(text, &end);
    if (end == text || *end != 0) return 1;
    if (v == 0.0) {
        f->up_gain = 0;
        return 0;
    }
    if (v == 1.0) {
        f->up_gain = 1.15;
        return 0;
    }
    if (!(v >= 1.05 && v <= 2.0)) return 1;
    f->up_gain = v;
    return 0;
}

// Tuning from the environment texts (NULL = not set, the default stays): NPS5_FRAMERATE_EMA (0 < v <= 1), _HYST_PCT
// (0..50), _HYST_MS (0..60000), _WARM (0..36000 frames). A text that is not a number in its range is ignored: the
// default stays (a negative band would rewrite every second, a negative time or frame count converts to a huge
// unsigned value and the block would never follow again, an EMA weight above 1 oscillates). Returns how many were ignored.
static inline int nps5_fr_tune_one(const char *text, double lo, double hi, int lo_open, double *out) {
  if (!text) return 0;
  char *end = NULL;
  const double v = strtod(text, &end);
  if (end == text || *end != 0 || !(v >= lo && v <= hi) || (lo_open && v == lo)) return 1;
  *out = v;
  return 0;
}
static inline int nps5_fr_tune(Nps5Fr *f, const char *ema, const char *hyst_pct, const char *hyst_ms, const char *warm) {
  double a = f->ema_alpha, pct = f->hyst_frac * 100.0, ms = (double)f->hyst_ns / 1e6, w = (double)f->warm_frames;
  const int bad = nps5_fr_tune_one(ema, 0.0, 1.0, 1, &a) + nps5_fr_tune_one(hyst_pct, 0.0, 50.0, 0, &pct) +
                  nps5_fr_tune_one(hyst_ms, 0.0, 60000.0, 0, &ms) + nps5_fr_tune_one(warm, 0.0, 36000.0, 0, &w);
  f->ema_alpha = a; f->hyst_frac = pct / 100.0; f->hyst_ns = (uint64_t)(ms * 1e6); f->warm_frames = (uint32_t)w;
  return bad;
}

// The period EMA (not legacy): one interval dt (s).
static inline void nps5_fr_measure(Nps5Fr *f, double dt) {
    if (!(f->period > 0)) f->period = 1.0 / f->ema;
    const double cap = 3.0 * f->period > 2.5 / f->lo ? 3.0 * f->period : 2.5 / f->lo;
    f->period += ((dt < cap ? dt : cap) - f->period) * (f->frames < 60 || f->warm ? 0.2 : f->ema_alpha);
    f->ema = 1.0 / f->period;
    if (f->up_gain > 1.0) {
        if (!(f->up_period > 0)) f->up_period = f->period;
        f->up_period += ((dt < cap ? dt : cap) - f->up_period) * 0.1;
        if (f->settle) {
            if (f->cur != f->settle_cur) {
                f->settle_cur = f->cur;
                f->settle_n = 0;
                f->settle_t = 0;
                f->settle_max = 0;
                f->settle_pn = 0;
                f->settle_pt = 0;
            } // a new block: a new window
            f->settle_n++;
            f->settle_t += dt;
            if (dt > f->settle_max) f->settle_max = dt;
        }
    }
}

// NPS5_FRAMERATE_SETTLE: at the end of a 500-ms window, a mean rate more than 3 % above or below the block moves the block to
// it (up: not above the rate, so the step costs no game speed; down: the game had room to run 1.14 x the block and did not,
// so the mean is what the scene allows). A mean within 3 % of the cap keeps the cap. Returns 1 with *want_out.
static inline int nps5_fr_settle(Nps5Fr *f, uint64_t now_ns, double *want_out) {
    (void)now_ns;
    if (!f->settle || !(f->up_gain > 1.0) || f->probe_until_ns || f->cur != f->settle_cur ||
        f->settle_t < NPS5_FR_SETTLE_WINDOW_S / 2)
        return 0;
    const double mean = f->settle_n / f->settle_t;
    // climbing (the last move was up and this window is 10 % over the block: the block holds the game back): one window of
    // 250 ms (>= 8 frames) is enough
    // and even flips (no interval over 2 x the mean: bunched flips alias with a 250-ms window)
    const int climb =
        f->settle_climb && mean > f->cur * 1.10 && f->cur < f->hi && f->settle_n >= 8 && f->settle_max * mean < 2.0;
    if (f->settle_t < NPS5_FR_SETTLE_WINDOW_S && !climb) return 0;
    const uint32_t n = f->settle_n;
    const double t = f->settle_t;
    f->settle_n = 0;
    f->settle_t = 0;
    f->settle_max = 0;
    double want;
    if (climb)
        want = mean;
    else {
        // otherwise the joint mean of two 500-ms windows in a row more than 3 % off the block (one long frame in 500 ms pulls
        // a window's mean down ~8 %, and bunched flips alias with a single window: 1 s of flips is the sample)
        const uint32_t pn = f->settle_pn;
        const double pt = f->settle_pt;
        f->settle_pn = n;
        f->settle_pt = t;
        if (mean < f->cur) f->settle_climb = 0;
        if (!pn) return 0;
        want = (pn + n) / (pt + t);
        const int side = want > f->cur ? 1 : -1;
        if (side > 0 ? !(want > f->cur * (1.0 + NPS5_FR_SETTLE_FRAC)) || f->cur >= f->hi
                     : !(want < f->cur * (1.0 - NPS5_FR_SETTLE_FRAC)) || f->cur <= f->lo || want >= f->hi * 0.97)
            return 0;
    }
    if (want >= f->hi * 0.97) want = f->hi;
    if (want < f->lo) want = f->lo;
    f->settle_climb = want > f->cur;
    f->settle_pn = 0;
    *want_out = want;
    f->cur = want;
    f->settle_cur = want;
    f->rewrites++;
    f->settle_steps++;
    f->up_since_ns = 0;
    f->off_since_ns = 0;
    f->down_since_ns = 0;
    f->period = 1.0 / want;
    f->ema = want;
    return 1;
}

// Probe verdict (NPS5_FRAMERATE_UP_PROBE). Returns 0 = no verdict pending (go on), -1 = pending (no other move this
// frame), 1 = the probe failed and the block went down to *want_out.
static inline int nps5_fr_probe_verdict(Nps5Fr *f, uint64_t now_ns, double *want_out) {
    if (!f->probe || !f->probe_until_ns || !(f->up_period > 0)) return 0;
    const double rate = 1.0 / f->up_period;
    if (rate > f->cur * (1.0 + f->hyst_frac)) {
        f->probe_until_ns = 0;
        f->probe_ok++;
        return 0;
    } // clearly above: confirmed
    if (now_ns < f->probe_until_ns) return -1;
    f->probe_until_ns = 0;
    if (rate >= 0.97 * f->cur) {
        f->probe_ok++;
        return 0;
    }
    double want = rate < f->lo ? f->lo : rate;
    if (want > f->hi) want = f->hi;
    *want_out = want;
    f->cur = want;
    f->rewrites++;
    f->probe_fails++;
    f->up_since_ns = 0;
    f->off_since_ns = 0;
    f->period = f->up_period;
    f->ema = rate;
    f->probe_next_ns = now_ns + f->probe_backoff_ns;
    f->probe_backoff_ns =
        f->probe_backoff_ns * 2 > NPS5_FR_PROBE_BACKOFF_MAX_NS ? NPS5_FR_PROBE_BACKOFF_MAX_NS : f->probe_backoff_ns * 2;
    return 1;
}

// NPS5_FRAMERATE_UP: the smoothed rate above the block by more than the band for up_hyst_ns -> gain x the rate (snap to hi).
// With the probe: step NPS5_FR_PROBE_STEP x the rate (snap from 0.97 x hi), a verdict window follows, none during back-off.
static inline int nps5_fr_up(Nps5Fr *f, uint64_t now_ns, double *want_out) {
    if (!(f->up_gain > 1.0) || !(f->up_period > 0)) return 0;
    if (f->probe) {
        const int v = nps5_fr_probe_verdict(f, now_ns, want_out);
        if (v) return v > 0;
        if (now_ns < f->probe_next_ns) {
            f->up_since_ns = 0;
            return nps5_fr_settle(f, now_ns, want_out);
        }
    }
    const double rate = 1.0 / f->up_period;
    // (the probe does not wait for the slow EMA to pass the block: its verdict window catches a step that was too high)
    if (rate > f->cur * (1.0 + f->hyst_frac) && (f->probe || f->ema > f->cur) && f->cur < f->hi) {
        if (!f->up_since_ns) f->up_since_ns = now_ns;
        if (now_ns - f->up_since_ns >= f->up_hyst_ns) {
            double want = rate * (f->probe ? NPS5_FR_PROBE_STEP : f->up_gain);
            if (want >= f->hi * (f->probe ? 0.97 : 0.94)) want = f->hi;
            *want_out = want;
            f->cur = want;
            f->rewrites++;
            f->up_since_ns = 0;
            f->off_since_ns = 0;
            f->period = f->up_period;
            f->ema = rate; // the slow EMA starts from what the fast one saw
            if (f->probe) {
                f->probe_until_ns = now_ns + NPS5_FR_PROBE_WINDOW_NS;
                f->probe_steps++;
            }
            return 1;
        }
    } else
        f->up_since_ns = 0;
    return nps5_fr_settle(f, now_ns, want_out);
}

// SETTLE=2 owns all automatic decisions, including UP and DOWN_FAST.
// No fall-through to the original EMA, probe verdict, or SETTLE=1.
static inline int nps5_fr_tracking(const Nps5Fr *f) { return !f->legacy && f->settle == 2 && f->up_gain > 1.0; }

static inline void nps5_fr_reseed(Nps5Fr *f) {
    f->tracker.history = (Nps5FrEvidence){0};
    f->off_since_ns = f->up_since_ns = f->down_since_ns = f->probe_until_ns = 0;
    nps5_fr_probe_reset(f);
    f->ema = f->cur;
    f->up_period = f->period = 1.0 / f->cur;
}

static inline int nps5_fr_tracking_step(Nps5Fr *f, uint64_t now, int frozen, double *out) {
    const uint64_t prev = f->last_ns;
    f->frames++;
    if (now > prev) f->last_ns = now;
    if (frozen) {
        if (!f->was_frozen) nps5_fr_reseed(f);
        f->was_frozen = 1;
        f->frozen_frames++;
        return 0;
    }
    if (f->was_frozen) {
        f->was_frozen = 0;
        f->warm = f->warm_frames;
        return 0; // discard the interval straddling thaw
    }
    if (!prev || now <= prev) {
        nps5_fr_reseed(f);
        return 0;
    }
    const uint64_t dt = now - prev;
    // At low configured floors a legitimate frame can exceed 250 ms.
    if (dt > 250000000ull && dt * f->lo > 1.5e9) {
        f->settle_pauses++;
        nps5_fr_reseed(f);
        return 0;
    }
    if (f->warm) {
        f->warm--;
        return 0;
    }

    // The existing rate log field reports the last complete short window in mode 2.
    const int move = nps5_fr_track(&f->tracker, now, dt, f->cur, f->lo, f->hi, f->probe, f->down_fast, &f->ema, out);
    f->period = 1.0 / f->ema;
    if (!move) return 0;
    f->cur = *out;
    f->rewrites++;
    if (move == NPS5_FR_FAST_FALL)
        f->down_steps++;
    else
        f->settle_steps++;
    return 1;
}

// Returns 1 when the block must be rewritten to *want.
static inline int nps5_fr_step(Nps5Fr *f, uint64_t now_ns, int frozen, double *want_out) {
    if (nps5_fr_tracking(f)) return nps5_fr_tracking_step(f, now_ns, frozen, want_out);
    const uint64_t prev = f->last_ns;
    f->last_ns = now_ns;
    f->frames++;
    if (!f->legacy && frozen) {
        f->was_frozen = 1;
        f->frozen_frames++;
        f->off_since_ns = 0;
        f->down_since_ns = 0;
        if (f->probe) { // a freeze's frames say nothing about the probe: no verdict, no fast down; a load re-arms the probe
            f->probe_until_ns = 0;
            if (frozen >= 2) nps5_fr_probe_reset(f);
        }
        // up: a level's load (2 phase, 3 VFS) goes on being measured; only an upward move may come of it. A video (1) is not,
        // unless NPS5_FRAMERATE_VIDEO=scene (a video only freezes the block then while it is full-screen; a rate above the
        // block is not the video's doing).
        if (f->up_gain > 1.0 && frozen >= (f->video_scene ? 1 : 2) && prev && now_ns > prev) {
            if (!f->measured_frozen) {
                f->measured_frozen = 1;
                f->up_since_ns = 0;
                return 0;
            } // its first interval spans the freeze's start
            nps5_fr_measure(f, (double)(now_ns - prev) * 1e-9);
            return nps5_fr_up(f, now_ns, want_out);
        }
        f->measured_frozen = 0;
        return 0;
    }
  if (!f->legacy && f->was_frozen) { // first frame after a freeze: dt is meaningless; restart from the block value
      f->was_frozen = 0;
      f->warm = f->warm_frames;
      f->off_since_ns = 0;
      if (f->measured_frozen) { // up: measured all through, the EMA stays (a restart from the block would hide a block set too low)
          f->measured_frozen = 0;
      } else {
          f->ema = f->cur;
          f->period = 1.0 / f->cur;
          f->up_since_ns = 0;
          return 0;
      }
  }
  if (!prev || now_ns <= prev) return 0;
  const double dt = (double)(now_ns - prev) * 1e-9;
  if (!f->legacy && f->settle && f->up_gain > 1.0 && dt > NPS5_FR_PAUSE_S) {
      // settle: one interval over 250 ms (a save-state write, a compile, a window drag) is a pause, not a rate: it enters no
      // EMA and no window, cancels a pending probe verdict and the down / hysteresis timers; the estimate goes on from before
      f->settle_pauses++;
      f->probe_until_ns = 0;
      f->down_since_ns = 0;
      f->off_since_ns = 0;
      f->up_since_ns = 0;
      f->settle_n = 0;
      f->settle_t = 0;
      f->settle_max = 0;
      f->settle_pn = 0;
      if (f->warm) f->warm--;
      return 0;
  }
  if (f->legacy) {
      double inst = 1.0 / dt;
      if (inst < f->lo) inst = f->lo;
      if (inst > f->hi) inst = f->hi;
      f->ema += (inst - f->ema) * (f->frames < 60 ? 0.2 : 0.05);
  } else {
      nps5_fr_measure(f, dt);
  }
  if (!f->legacy && f->probe && f->up_gain > 1.0) {
      const int v = nps5_fr_probe_verdict(f, now_ns, want_out);
      if (v) {
          if (f->warm) f->warm--;
          return v > 0;
      }
      if (f->up_period > 0 && 1.0 / f->up_period < 0.9 * f->cur) nps5_fr_probe_reset(f); // the scene got heavier
  }
  if (!f->legacy && f->down_fast && f->up_gain > 1.0 && !f->warm && !f->probe_until_ns && f->up_period > 0) {
      const double rate = 1.0 / f->up_period;
      if (rate < f->cur * (1.0 - NPS5_FR_DOWN_FRAC) && f->cur > f->lo) {
          if (!f->down_since_ns) f->down_since_ns = now_ns;
          if (now_ns - f->down_since_ns >= NPS5_FR_DOWN_HYST_NS) {
              double want = rate > f->cur * (1.0 - NPS5_FR_DOWN_MOST) ? rate : f->cur * (1.0 - NPS5_FR_DOWN_MOST);
              if (want < f->lo) want = f->lo;
              *want_out = want;
              f->cur = want;
              f->rewrites++;
              f->down_steps++;
              f->down_since_ns = 0;
              f->off_since_ns = 0;
              f->up_since_ns = 0;
              f->period = f->up_period;
              f->ema = rate;
              return 1;
          }
      } else
          f->down_since_ns = 0;
  }
  if (!f->legacy && f->warm) {
      f->warm--;
      return nps5_fr_up(f, now_ns, want_out);
  }
  if (!f->legacy && f->settle && nps5_fr_settle(f, now_ns, want_out)) return 1;
  if (!f->legacy && f->up_gain > 1.0 && f->up_period > 0 && 1.0 / f->up_period > f->cur) {
      f->off_since_ns = 0;
      return nps5_fr_up(f, now_ns, want_out);
  }
  double want = f->ema;
  if (want >= f->hi * 0.94) want = f->hi;
  if (want < f->lo) want = f->lo;
  if (f->legacy) {
    if (fabs(want - f->cur) >= 0.75 || (want == f->hi && f->cur != f->hi)) { *want_out = want; f->cur = want; f->rewrites++; return 1; }
    return 0;
  }
  if (fabs(want - f->cur) > f->hyst_frac * f->cur) {
    if (!f->off_since_ns) f->off_since_ns = now_ns;
    if (now_ns - f->off_since_ns > f->hyst_ns) { *want_out = want; f->cur = want; f->rewrites++; f->off_since_ns = 0; return 1; }
  } else f->off_since_ns = 0;
  return 0;
}

// The block as found before the first rewrite. Pristine = f64 60, f32 1/60, u64 16666/16667. A restored guest memory image brings
// back guest memory with the block as this feature last wrote it (drawcost 12-13: "unexpected values (f64 41.284, f32
// 0.0242225, u64 24222): feature off" after every load, all frame-rate words dead for the session): a triple this feature
// could have written (f64 rate in 10..240, f32 = (float)(1 / rate) within 2e-5, u64 = (uint64)(1e6 / rate), +-1 us) is accepted too
// and adopted as the current value. Returns 2 = pristine, 1 = consistent rewritten, 0 = anything else (feature off).
static inline int nps5_fr_block_check_min(double d, float f, uint64_t us, double min_rate) {
    if (d == 60.0 && f == (float)(1.0 / 60.0) && (us == 16666 || us == 16667)) return 2;
    if (!(d >= min_rate && d <= 240.0)) return 0;
    const double fe = (double)(float)(1.0 / d);
    if (fabs((double)f - fe) > 2e-5 * fe)
        return 0; // (the f64 itself may be a rounded print in a test; in memory it is exact)
    const uint64_t ue = (uint64_t)(1e6 / d);
    if (us + 1 < ue || us > ue + 1) return 0;
    return 1;
}

static inline int nps5_fr_block_check(double d, float f, uint64_t us) {
    return nps5_fr_block_check_min(d, f, us, 10.0);
}

// Per-level and live clamp (apesoft-2026-11-26, Apes on the Loose soft-lock at the 20 fps floor).
//   NPS5_FRAMERATE_MIN_LEVELS=<scene>=<fps>[,<scene>=<fps>...]  floor for a level while its scene is current ([scene-open]
//            names); unlisted scenes keep the configured floor. nps5_fr_level_floor returns that floor, def when the scene
//            is not listed (or tab is NULL/empty), and -2 when the table is malformed (the caller ignores it, logs once).
//   NPS5_FRAMERATE_FILE=<path>  live override, polled twice a second: "<min>" (floor) or "<min> <max>" / "<min>-<max>"
//            (e.g. "20 20" pins the laptop's 50 ms step, "60 60" = fixed 1/60). Missing / empty / unparsable = no override.
static inline int nps5_fr_name_ok(const char *p, size_t n) {
    if (!n) return 0;
    for (size_t i = 0; i < n; i++) {
        const char c = p[i];
        if (!(c == '_' || (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z'))) return 0;
    }
    return 1;
}
static inline double nps5_fr_level_floor(const char *tab, const char *scene, double def) {
    if (!tab || !*tab) return def;
    double hit = -1;
    const char *p = tab;
    for (;;) {
        const char *eq = strchr(p, '=');
        if (!eq || !nps5_fr_name_ok(p, (size_t)(eq - p))) return -2;
        char *end = NULL;
        const double v = strtod(eq + 1, &end);
        if (end == eq + 1 || (*end && *end != ',') || !(v >= 1.0 && v <= 240.0)) return -2;
        const size_t nl = (size_t)(eq - p);
        if (hit < 0 && scene && strlen(scene) == nl && !strncmp(scene, p, nl)) hit = v;
        if (!*end) break;
        p = end + 1;
    }
    return hit >= 0 ? hit : def;
}
// Live file text -> clamp. Returns 1 and sets *lo (and *hi when a max is given, else leaves it) when valid.
static inline int nps5_fr_live_parse(const char *t, double *lo, double *hi) {
    if (!t) return 0;
    while (*t == ' ' || *t == '\t')
        t++;
    char *end = NULL;
    const double l = strtod(t, &end);
    if (end == t || !(l >= 1.0 && l <= 240.0)) return 0;
    const char *q = end;
    while (*q == ' ' || *q == '\t')
        q++;
    int dash = 0;
    if (*q == '-') {
        q++;
        dash = 1;
    }
    while (*q == ' ' || *q == '\t')
        q++;
    double h = -1;
    if (dash && (!*q || *q == '\n' || *q == '\r')) return 0; // "30-": a max is missing
    if (*q && *q != '\n' && *q != '\r') {
        h = strtod(q, &end);
        if (end == q || !(h >= l && h <= 240.0)) return 0;
        q = end;
        while (*q == ' ' || *q == '\t')
            q++;
    }
    if (*q && *q != '\n' && *q != '\r') return 0;
    *lo = l;
    if (h > 0) *hi = h;
    return 1;
}
// The clamp that applies: a valid live file wins (file_lo > 0; file_hi > 0 also sets the max), else the level table
// floor for the scene (base_lo when unlisted or the table is malformed), with the configured max; lo never above hi.
static inline void nps5_fr_effective(const char *tab, const char *scene, double base_lo, double base_hi, double file_lo,
                                     double file_hi, double *lo, double *hi) {
    double l = file_lo > 0 ? file_lo : nps5_fr_level_floor(tab, scene, base_lo);
    const double h = file_lo > 0 && file_hi > 0 ? file_hi : base_hi;
    if (l < 0) l = base_lo;
    if (l > h) l = h;
    *lo = l;
    *hi = h;
}
// Keyboard hotkey (NPS5_FRAMERATE_HOTKEY=1 or a floor in fps 20..240; Cmd+Shift+F). States: 0 = configured (level
//   table / live file / base clamp; the start state only), 1 = floor <fps> (default 30), 2 = off (the base clamp only:
//   no level floor, no live file). A press toggles 1 <-> 2 (first press 0 -> 1), so every press visibly changes the clamp.
//   The hotkey beats the live file and the level table while it is not 0.
// nps5_fr_hotkey_cfg: env text -> floor fps, 0 = hotkey off (unset, "0", junk, or outside 20..240; "1" means 30).
static inline double nps5_fr_hotkey_cfg(const char *t) {
    if (!t || !*t) return 0;
    char *end = NULL;
    const double v = strtod(t, &end);
    if (end == t || *end) return 0;
    if (v == 1.0) return 30.0;
    return (v >= 20.0 && v <= 240.0) ? v : 0;
}
static inline int nps5_fr_hotkey_next(int s) { return s == 1 ? 2 : 1; }
// Two key handlers (the Metal window's and Kyty's SDL window) may both see one key press: a call within
// NPS5_FR_HOTKEY_DEBOUNCE_NS of the last accepted one is dropped. *last_ns is updated when the call is accepted.
#define NPS5_FR_HOTKEY_DEBOUNCE_NS 250000000ull
static inline int nps5_fr_hotkey_accept(unsigned long long *last_ns, unsigned long long now_ns) {
    if (*last_ns && now_ns >= *last_ns && now_ns - *last_ns < NPS5_FR_HOTKEY_DEBOUNCE_NS) return 0;
    *last_ns = now_ns ? now_ns : 1;
    return 1;
}
// Claim one press atomically (debounce + shared timestamp). accept() writes the accepted time into the local copy, so the
// CAS must publish that copy while expecting the value it read; passing the same variable as both (the first version) never
// succeeded and the window thread spun forever on the first accepted press (apediag_local_2 hang, 2026-11-26).
static inline int nps5_fr_hotkey_claim(_Atomic unsigned long long *last_ns, unsigned long long now_ns) {
    unsigned long long seen = atomic_load(last_ns);
    for (;;) {
        unsigned long long upd = seen;
        if (!nps5_fr_hotkey_accept(&upd, now_ns)) return 0;
        if (atomic_compare_exchange_weak(last_ns, &seen, upd)) return 1;
    }
}
static inline void nps5_fr_effective_hk(const char *tab, const char *scene, double base_lo, double base_hi,
                                        double file_lo, double file_hi, int hk, double hk_fps, double *lo, double *hi) {
    if (hk == 1 && hk_fps > 0) {
        *hi = base_hi;
        *lo = hk_fps > base_hi ? base_hi : hk_fps;
        return;
    }
    if (hk == 2) {
        *lo = base_lo > base_hi ? base_hi : base_lo;
        *hi = base_hi;
        return;
    }
    nps5_fr_effective(tab, scene, base_lo, base_hi, file_lo, file_hi, lo, hi);
}
// Change the clamp at run time (level change or live file). lo is limited to hi. When the block value is outside the
// new range it must follow at once (entering a floor-30 level must not wait for the hysteresis): returns 1 with *want_out.
// Inside the range nothing is rewritten; the normal step moves it later (e.g. back down after leaving the level).
static inline int nps5_fr_set_clamp(Nps5Fr *f, double lo, double hi, double *want_out) {
    if (lo > hi) lo = hi;
    const int changed = f->lo != lo || f->hi != hi;
    f->lo = lo;
    f->hi = hi;
    f->off_since_ns = 0;
    double want = f->cur;
    if (want < lo) want = lo;
    if (want > hi) want = hi;
    const int write = want != f->cur;
    f->cur = want;
    if (nps5_fr_tracking(f) && (changed || write)) {
        nps5_fr_reseed(f);
        f->last_ns = 0;
    }
    if (!write) return 0;
    f->rewrites++;
    *want_out = want;
    return 1;
}

// Load freeze (pure; the caller samples the VFS phase and byte counter). One call per frame.
typedef struct {
    uint64_t max_ns; // longest VFS-volume freeze per run of busy seconds (0 = unlimited, the old behaviour)
    uint64_t bytes_ns, phase_until_ns, vfs_until_ns, run_since_ns, quiet_since_ns;
    unsigned long long last_bytes;
    int last_phase, streaming;
} Nps5FrLoad;
static inline void nps5_fr_load_init(Nps5FrLoad *s, uint64_t max_ns) {
    s->max_ns = max_ns;
    s->bytes_ns = s->phase_until_ns = s->vfs_until_ns = s->run_since_ns = s->quiet_since_ns = 0;
    s->last_bytes = 0;
    s->last_phase = 0;
    s->streaming = 0;
}
// Returns 0 = not loading, 1 = new level phase, 2 = VFS volume.
static inline int nps5_fr_load_step(Nps5FrLoad *s, uint64_t now, int phase, unsigned long long bytes) {
    if (phase != s->last_phase) {
        s->last_phase = phase;
        s->phase_until_ns = now + 5000000000ull;
    }
    if (now - s->bytes_ns >= 1000000000ull) {
        if (s->bytes_ns) {
            if (bytes - s->last_bytes > 6ull * 1024 * 1024) {
                s->quiet_since_ns = 0;
                if (!s->run_since_ns) s->run_since_ns = now;
                if (s->max_ns && now - s->run_since_ns > s->max_ns) s->streaming = 1;
                if (!s->streaming) s->vfs_until_ns = now + 2000000000ull;
            } else {
                if (!s->quiet_since_ns) s->quiet_since_ns = now;
                if (now - s->quiet_since_ns >= (s->streaming ? 5000000000ull : 2000000000ull)) {
                    s->run_since_ns = 0;
                    s->streaming = 0;
                }
            }
        }
        s->last_bytes = bytes;
        s->bytes_ns = now;
    }
    if (now < s->phase_until_ns) return 1;
    return now < s->vfs_until_ns ? 2 : 0;
}

// SETTLE=2 snapshot hook. Call under the restore barrier on a coherent triple.
// -1 = invalid (disable writes), 0 = adopted, 1 = publish *out for the new clamp.
// Reset the load sampler as well: restored counters can move backwards.
static inline int nps5_fr_tracking_adopt(Nps5Fr *f, Nps5FrLoad *load, double fps, float seconds, uint64_t us,
                                         double *out) {
    // Same range as nps5_framerate_clamp. Reject NaN before the tolerance test.
    if (!nps5_fr_tracking(f) || !isfinite(seconds) || !nps5_fr_block_check_min(fps, seconds, us, 1.0)) return -1;
    nps5_fr_load_init(load, load->max_ns);
    f->cur = fps;
    f->last_ns = 0;
    f->warm = f->was_frozen = f->measured_frozen = 0;
    nps5_fr_reseed(f);
    return nps5_fr_set_clamp(f, f->lo, f->hi, out);
}
