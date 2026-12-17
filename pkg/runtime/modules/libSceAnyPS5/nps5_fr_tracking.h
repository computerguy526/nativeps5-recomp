// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include <stdint.h>
#include <math.h>

// SETTLE=2. All durations here are monotonic ns. One owner (the flip thread).
// A sample counts *completed* intervals, including the one crossing the boundary.
typedef struct {
    uint64_t ns, longest;
    uint32_t count;
} Nps5FrSample;

typedef struct {
    Nps5FrSample short_window, previous, group, evidence;
    unsigned parts, votes, quiet, falling;
    int side, settled, climbing;
} Nps5FrEvidence;

typedef struct {
    Nps5FrEvidence history;
    uint64_t writes[6]; // newest first, independent of evidence resets
    uint32_t limited;    // candidates suppressed by the rolling budget
} Nps5FrTracker;

static inline double nps5_fr_rate(Nps5FrSample s) {
    return 1e9 * s.count / (double)s.ns;
}

static inline void nps5_fr_accumulate(Nps5FrSample *dest, Nps5FrSample s) {
    dest->ns += s.ns;
    dest->count += s.count;
    if (s.longest > dest->longest) dest->longest = s.longest;
}

enum { NPS5_FR_HOLD, NPS5_FR_FOLLOW, NPS5_FR_FAST_FALL };

// Returns a candidate only on a fresh measurement. Never queue a denied write.
static inline int nps5_fr_track(Nps5FrTracker *tracker, uint64_t now, uint64_t dt,
                                double cur, double lo, double hi, int probe, int down_fast,
                                double *measured, double *target) {
    Nps5FrEvidence *h = &tracker->history;
    nps5_fr_accumulate(&h->short_window, (Nps5FrSample){dt, dt, 1});
    if (h->short_window.ns < 100000000ull || h->short_window.count < 4) return NPS5_FR_HOLD;
    const Nps5FrSample a = h->previous, b = h->short_window;
    h->previous = b;
    h->short_window = (Nps5FrSample){0};
    *measured = nps5_fr_rate(b);
    nps5_fr_accumulate(&h->group, b);
    h->parts++;

    // A real step has two adjacent, similar, fairly even samples. One hitch
    // can't vote twice. Never form a fast target from a single EMA crossing.
    double want = cur;
    int fast_down = 0;
    if (*measured < 0.90 * cur) {
        if (h->falling < 4) h->falling++;
    } else h->falling = 0;
    if (a.count) {
        const double x = nps5_fr_rate(a), y = *measured;
        const double rate = 1e9 * (a.count + b.count) / (double)(a.ns + b.ns);
        const double up = cur * (h->climbing ? 1.03 : 1.10);
        if (fabs(x - y) <= 0.08 * rate &&
            a.longest * x < 1.7e9 && b.longest * y < 1.7e9) {
            if (down_fast && h->falling >= (rate < 0.85 * cur ? 3u : 4u)) {
                // Prefer the less severe estimate to avoid chasing a dip.
                // Keep the result within 2% of the measured joint mean.
                want = fmin(1.02 * rate, fmax(x, y));
                fast_down = 1;
            } else if (x > up && y > up) {
                want = rate;
                // Only probe the observed ASTRO ceiling on a continuing ramp.
                // Bound the speculation inside the deadband. No timed rollback.
                if (probe && h->climbing && rate >= 1.12 * cur && rate <= 1.16 * cur)
                    want *= 1.02;
            }
        }
    }

    // Ordinary corrections need consecutive, independently out-of-band
    // groups on the SAME side. Lock after three quiet groups. A locked
    // block requires one extra vote on small changes, until write/reset.
    if (h->parts == 4) {
        const double rate = nps5_fr_rate(h->group);
        const int side = rate > 1.03 * cur ? 1 : rate < 0.97 * cur ? -1 : 0;
        if (side <= 0) h->climbing = 0;
        if (!side || side != h->side) {
            h->evidence = (Nps5FrSample){0};
            h->votes = 0;
        }
        h->side = side;
        if (!side) {
            if (h->quiet < 3) h->quiet++;
            if (h->quiet == 3) h->settled = 1;
        } else {
            h->quiet = 0;
            nps5_fr_accumulate(&h->evidence, h->group);
            const double mean = nps5_fr_rate(h->evidence);
            const int large = fabs(mean - cur) > 0.07 * cur;
            const unsigned need = large ? 2u : (h->settled ? 4u : 3u);
            if (++h->votes >= need) {
                // Reject a stale average. Leave one percentage point of
                // small errors uncorrected to damp reversals at the band.
                if (want == cur && fabs(mean - rate) < 0.035 * rate)
                    want = large ? mean : mean - side * 0.01 * cur;
                h->votes = 0;
                h->evidence = (Nps5FrSample){0};
            }
        }
        h->group = (Nps5FrSample){0};
        h->parts = 0;
    }
    want = fmin(hi, fmax(lo, want));
    if (want == cur) return NPS5_FR_HOLD;

    // At most six automatic writes in (now-10s, now]. Reserve the last
    // slot for a large drop, including immediately after a rapid climb.
    uint64_t *writes = tracker->writes;
    const unsigned slot = want < 0.90 * cur ? 5 : 4;
    if (writes[slot] && (now <= writes[slot] || now - writes[slot] < 10000000000ull)) {
        tracker->limited++;
        return NPS5_FR_HOLD;
    }
    for (int i = 5; i > 0; --i) writes[i] = writes[i - 1];
    writes[0] = now;
    *h = (Nps5FrEvidence){0};
    h->climbing = want > 1.10 * cur;
    *target = want;
    return fast_down ? NPS5_FR_FAST_FALL : NPS5_FR_FOLLOW;
}
