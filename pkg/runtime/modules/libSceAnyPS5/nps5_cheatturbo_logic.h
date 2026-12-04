// SPDX-License-Identifier: GPL-2.0-or-later
//
// Playtest aid (opt-in, off by default; shipped since v1.4.8): auto-repeat of the jump button while the cheat_jump patch is on.
// Pure decision logic, free of guest memory and clocks; tests/cheatturbo/cheatturbo_unit.c drives it.
// The pad state the guest reads (after the host/virtual pad) is rewritten: Cross held longer than delay_us is pulsed:
// released for rel_us, pressed for the rest of period_us, repeating, so the game sees a fresh press every period.
// Flag off, Cross not held, or any other button: unchanged. Release of Cross restarts the hold timer.
#pragma once
#include <stdint.h>
#include <stdlib.h>

#define NPS5_CT_CROSS 0x4000u

typedef struct {
    uint64_t delay_us, period_us, rel_us;
    uint64_t held_since; // 0 = Cross not held
    int released; // caller bookkeeping: the last step released Cross (log edge only)
} Nps5CheatTurbo;

static inline void nps5_ct_defaults(Nps5CheatTurbo *t, int period_ms) {
    if (period_ms < 100) period_ms = 100;
    if (period_ms > 2000) period_ms = 2000;
    t->delay_us = 150000;
    t->period_us = (uint64_t)period_ms * 1000;
    t->rel_us = t->period_us / 3 < 70000 ? t->period_us / 3 : 70000; // >= 2 frames at 30 fps for the usual period
    t->held_since = 0;
    t->released = 0;
}

// period from NPS5_CHEAT_JUMP_REPEAT_MS (default 220)
static inline int nps5_ct_env_period_ms(void) {
    const char *e = getenv("NPS5_CHEAT_JUMP_REPEAT_MS");
    return e && *e ? atoi(e) : 220;
}

// buttons as read from the pad; returns what the guest gets. now_us must be > 0. A state nps5_ct_defaults has not set up
// yet (period 0) passes the buttons through unchanged.
static inline uint32_t nps5_ct_step(Nps5CheatTurbo *t, uint32_t buttons, int on, uint64_t now_us) {
    if (!on || !(buttons & NPS5_CT_CROSS) || !t->period_us) {
        t->held_since = 0;
        return buttons;
    }
    if (!t->held_since) t->held_since = now_us;
    uint64_t held = now_us - t->held_since;
    if (held < t->delay_us) return buttons;
    uint64_t phase = (held - t->delay_us) % t->period_us;
    return phase < t->rel_us ? (buttons & ~NPS5_CT_CROSS) : buttons;
}
