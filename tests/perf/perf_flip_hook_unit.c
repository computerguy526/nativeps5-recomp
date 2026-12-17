// SPDX-License-Identifier: GPL-2.0-or-later
//
// Host test of the guest-flip hook (core/nps5_perf.h g_nps5_guest_flip_hook): every call of a registered flip shim, and
// only those, reaches the hook; no hook set = nothing happens. The guest stall watchdog (PS4_STALL_WATCHDOG) uses it to
// count frames on the AnyPS5/Kyty renderers, where the runtime's own VideoOut never presents. tools/perf_flip_hook_unit.sh.
#include "nps5_perf.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

// Normally defined by nps5_diag.c (as in perf_sampler_stress.c).
void (*g_nps5_perf_hle_enter)(void *) = 0;
void (*g_nps5_perf_finish)(const char *) = 0;
void (*g_nps5_hle_exit_hook)(void *, void *) = 0;
uint64_t g_recomp_call_model = 0;
void nps5_lean_require_hooks(void) {}

static int g_hook_calls;
static void hook(void) { g_hook_calls++; }

// Two stand-in shims: their addresses are what the HLE entry hook sees.
static void flip_shim(void) {}
static void other_shim(void) {}
static void second_flip_shim(void) {}

static int g_fail;
#define CHECK(c, ...)                                                                                                  \
    do {                                                                                                               \
        if (!(c)) {                                                                                                    \
            fprintf(stderr, "FAIL: " __VA_ARGS__);                                                                     \
            fprintf(stderr, "\n");                                                                                     \
            g_fail = 1;                                                                                                \
        }                                                                                                              \
    } while (0)

int main(void) {
    CHECK(g_nps5_perf_hle_enter != NULL, "the perf constructor did not install the HLE entry hook");
    if (!g_nps5_perf_hle_enter) return 1;

    // Negative control: nothing registered, hook set -> never called.
    g_nps5_guest_flip_hook = hook;
    for (int i = 0; i < 10; i++)
        g_nps5_perf_hle_enter((void *)flip_shim);
    CHECK(g_hook_calls == 0, "unregistered shim reached the hook (%d)", g_hook_calls);

    // Registered flip shims reach it once per call; other shims never.
    nps5_perf_register_flip_fn((void *)flip_shim);
    nps5_perf_register_flip_fn((void *)second_flip_shim);
    nps5_perf_register_flip_fn((void *)flip_shim); // a repeat registration is one entry
    for (int i = 0; i < 5; i++)
        g_nps5_perf_hle_enter((void *)flip_shim);
    for (int i = 0; i < 7; i++)
        g_nps5_perf_hle_enter((void *)other_shim);
    for (int i = 0; i < 3; i++)
        g_nps5_perf_hle_enter((void *)second_flip_shim);
    CHECK(g_hook_calls == 8, "flip calls reaching the hook: %d, want 8", g_hook_calls);

    // No hook (the default: the stall words are not set) -> the flip path runs as before, nothing is called.
    g_nps5_guest_flip_hook = NULL;
    for (int i = 0; i < 4; i++)
        g_nps5_perf_hle_enter((void *)flip_shim);
    CHECK(g_hook_calls == 8, "hook called after it was cleared (%d)", g_hook_calls);

    if (g_fail) return 1;
    printf("perf_flip_hook: ok (8 flips of 2 registered shims, 0 from others, 0 without a hook)\n");
    return 0;
}
