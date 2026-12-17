// SPDX-License-Identifier: GPL-2.0-or-later
//
// Publishing the guest-visible result of one AIO request (OrbisKernelAioResult: returnValue first, then state).
// The default order is the historical one: state, then returnValue, plain stores. A guest thread that polls
// the result struct while the request is being completed (it does not go through the submit id, which is ordered by
// g_aio_mutex) can then see COMPLETED with the old returnValue, and on arm64 the stores may also become visible out
// of program order. NPS5_AIO_ORDER=1 (default off): returnValue first, then state with a release store, so a reader
// that acquire-loads a terminal state sees the final returnValue (what a console reader relies on; x86-TSO guest code
// reads state with plain loads and expects this order). raycrash-2026-12-15 hypothesis 2.
#ifndef PS4_AIO_PUBLISH_H
#define PS4_AIO_PUBLISH_H

#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>

static inline bool ps4_aio_order_enabled(void) {
    static int v = -1;
    int c = __atomic_load_n(&v, __ATOMIC_RELAXED);
    if (c < 0) {
        const char *e = getenv("NPS5_AIO_ORDER");
        c = e && e[0] == '1' ? 1 : 0;
        __atomic_store_n(&v, c, __ATOMIC_RELAXED);
    }
    return c == 1;
}

// res: the guest result struct (returnValue at +0, state at +8). `ordered` selects the order; tests pass it directly.
static inline void ps4_aio_publish_result(int64_t *returnValue, uint32_t *state, uint32_t st, int64_t rv,
                                          bool ordered) {
    if (ordered) {
        __atomic_store_n(returnValue, rv, __ATOMIC_RELAXED);
        __atomic_store_n(state, st, __ATOMIC_RELEASE);
    } else {
        *state = st;
        *returnValue = rv;
    }
}

#endif
