// SPDX-License-Identifier: GPL-2.0-or-later
//
// [ryfog] Rewrites the define list of one shader-request job factory before the guest factory runs (a -hle-replace table
// entry with "wrap": true, docs/m3/function-hle.md section 7). Use: a title builds a shader permutation's define list from
// engine state and looks the permutation up in its precompiled shader cache; when a run-time option changes a block of that
// list to a form the cache does not hold, the lookup returns no shader and the pass is skipped. The rule (below) puts the
// cached form back for that one factory, so the title's own pass runs with the title's own bindings.
//
// Shim: nps5_ryfog_calc_job(GuestContext*). Guest signature (System V): rdi = out job, rsi = request, rdx = 0. Request layout:
//   +0x00 u64  guest pointer to an array of guest `const char *` (the define names)
//   +0x08 u32  count
//   +0x0c u32  capacity; bit 31 set = storage not owned by the request (the guest's move constructor then copies the array
//              instead of taking it over, and nobody frees it)
//   +0x10 u32  permutation key
// With a rewrite, the shim writes the new pointer array into the guest stack below the caller's red zone, points the request
// at it (count = n, capacity = n | bit 31), runs the guest body with its stack below the array, then restores the request's
// three words: the guest factory copies a not-owned list before it returns, and the caller then frees its own array as usual.
//
// Switches (all default off: off = the guest body runs with the request untouched):
//   NPS5_RY_FOG_INJECT=1         on, rule from NPS5_RY_FOG_DEFINES
//   NPS5_RY_FOG_INJECT=<items>   on, rule = these items (+ NPS5_RY_FOG_DEFINES when set); syntax in nps5_ryfog_logic.h:
//                                -NAME drop, +NAME@0xADDR block entry (guest address of the NAME literal), @NAME anchor
//   NPS5_RY_FOG_DEFINES=<file>   rule items from a file (one per line, # comments)
//   NPS5_RY_FOG_INJECT_LOG=1|<n> one "[ryfog] req" line per request (key, count, capacity, every name as NAME@0xADDR), before
//                                and (when rewritten) after, for the first n requests (1 = 512); works with the rewrite off
// Every +NAME@0xADDR is checked once against the guest bytes at ADDR (the NUL-terminated literal must be NAME); a rule with
// a mismatch is refused as a whole (one "[ryfog] rule refused" line, the factory runs untouched).
#include "nps5_funcrepl.h"
#include "nps5_ryfog_logic.h"
#include "nps5_thunk.h"
#include "recomp_runtime.h"

#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct RfState {
    pthread_once_t once;
    int on; // rewrite requested (written once in rf_init, under pthread_once)
    int rule_ok; // rule parsed and non-empty (rf_init)
    atomic_int check; // block addresses: NPS5_RF_UNCHECKED, then the published result (rf_check_block, under mu)
    long log_max; // requests logged
    Nps5RfRule rule;
    _Atomic(void *) body;
    uint64_t guest;
    atomic_long nreq, nrew, nlog;
    pthread_mutex_t mu; // block-address check + log lines
} RfState;
static RfState g_rf = {.once = PTHREAD_ONCE_INIT, .mu = PTHREAD_MUTEX_INITIALIZER};

static void rf_init(void) {
    const char *e = getenv("NPS5_RY_FOG_INJECT_LOG");
    if (e && *e && strcmp(e, "0") != 0) g_rf.log_max = !strcmp(e, "1") ? 512 : atol(e);
    if (g_rf.log_max < 0) g_rf.log_max = 0;
    e = getenv("NPS5_RY_FOG_INJECT");
    if (!e || !*e || !strcmp(e, "0")) return;
    g_rf.on = 1;
    nps5_rf_clear(&g_rf.rule);
    int bad = 0;
    if (strcmp(e, "1") != 0) bad += nps5_rf_parse(&g_rf.rule, e, strlen(e));
    const char *path = getenv("NPS5_RY_FOG_DEFINES");
    if (path && *path) {
        FILE *f = fopen(path, "rb");
        if (!f) {
            fprintf(stderr, "[ryfog] NPS5_RY_FOG_DEFINES %s: cannot open: rule refused\n", path);
            g_rf.on = 0;
            return;
        }
        static char buf[65536];
        const size_t n = fread(buf, 1, sizeof buf - 1, f);
        fclose(f);
        bad += nps5_rf_parse(&g_rf.rule, buf, n);
    }
    if (bad || (g_rf.rule.ndrop == 0 && g_rf.rule.nblock == 0)) {
        fprintf(stderr, "[ryfog] rule refused: %d malformed item(s), %d drop / %d block names\n", bad, g_rf.rule.ndrop,
                g_rf.rule.nblock);
        g_rf.on = 0;
        return;
    }
    g_rf.rule_ok = 1;
    fprintf(stderr, "[ryfog] rule: %d drop names, %d block names, anchor %s\n", g_rf.rule.ndrop, g_rf.rule.nblock,
            g_rf.rule.anchor[0] ? g_rf.rule.anchor : "(end)");
}

// Copies the NUL-terminated guest string at g into out (NPS5_RF_NAME bytes). 0 when unreadable or too long.
static int rf_read_name(GuestContext *ctx, uint64_t g, char *out) {
    const char *h = (const char *)NPS5_G2H(ctx, g);
    if (!h) return 0;
    for (int i = 0; i < NPS5_RF_NAME; i++) {
        out[i] = h[i];
        if (!h[i]) return 1;
    }
    out[NPS5_RF_NAME - 1] = 0;
    return 0;
}

static int rf_read_name_cb(void *ctx, uint64_t g, char *out) { return rf_read_name((GuestContext *)ctx, g, out); }

// rayreview 12-09: the check used to mark itself done BEFORE it verified (and cleared rule_ok only after), so a second
// thread's first request could apply a rule whose addresses were still being checked (or failed). Now the whole check runs
// under mu and only its result is published (release; requests load it with acquire).
static int rf_check_block(GuestContext *ctx) {
    pthread_mutex_lock(&g_rf.mu);
    int state = atomic_load_explicit(&g_rf.check, memory_order_acquire);
    if (state == NPS5_RF_UNCHECKED) {
        char got[NPS5_RF_NAME];
        const int bad = nps5_rf_verify_block(&g_rf.rule, rf_read_name_cb, ctx, got);
        if (bad >= 0) {
            fprintf(stderr, "[ryfog] rule refused: block name %s at 0x%llx reads \"%.40s\"\n", g_rf.rule.block[bad],
                    (unsigned long long)g_rf.rule.block_addr[bad], got);
        }
        state = nps5_rf_check_state(bad);
        atomic_store_explicit(&g_rf.check, state, memory_order_release);
    }
    pthread_mutex_unlock(&g_rf.mu);
    return state;
}

static void rf_log(const char *what, long nreq, uint32_t key, uint32_t cnt, uint32_t cap, const Nps5RfName *l, int n) {
    static char line[NPS5_RF_MAX_LIST * (NPS5_RF_NAME + 24) + 160];
    pthread_mutex_lock(&g_rf.mu);
    int k =
        snprintf(line, sizeof line, "[ryfog] req %ld key 0x%x cnt %u cap 0x%x %s(%d):", nreq, key, cnt, cap, what, n);
    for (int i = 0; i < n && k > 0 && (size_t)k < sizeof line - 1; i++)
        k += snprintf(line + k, sizeof line - (size_t)k, " %s@0x%llx", l[i].name, (unsigned long long)l[i].ptr);
    fprintf(stderr, "%s\n", line);
    pthread_mutex_unlock(&g_rf.mu);
}

// Runs the translated guest factory. floor: lowest guest stack byte the shim uses (0 = none); the body's stack starts below.
static void rf_call_body(GuestContext *ctx, uint64_t floor) {
    void *body = atomic_load_explicit(&g_rf.body, memory_order_acquire);
    if (!body) {
        uint64_t g = 0;
        body = nps5_repl_wrap_body("nps5_ryfog_calc_job", &g);
        if (!body) {
            fprintf(
                stderr,
                "[ryfog] FATAL: nps5_ryfog_calc_job is bound but the translation kept no guest body for it (the table "
                "entry needs \"wrap\": true)\n");
            abort();
        }
        g_rf.guest = g;
        atomic_store_explicit(&g_rf.body, body, memory_order_release);
    }
    const uint64_t rsp0 = ctx->rsp;
    const uint64_t top = floor ? floor : rsp0 - 128;
    const uint64_t sp = (top & ~15ULL) - 8;
    *(uint64_t *)NPS5_G2H(ctx, sp) = 0;
    ctx->rsp = sp;
    ctx->rip = g_rf.guest;
    recomp_call_entry(ctx, (recomp_fn_t)body);
    ctx->rsp = rsp0;
}

static inline uint32_t rf_rd32(GuestContext *ctx, uint64_t g) {
    uint32_t v;
    memcpy(&v, NPS5_G2H(ctx, g), 4);
    return v;
}
static inline uint64_t rf_rd64(GuestContext *ctx, uint64_t g) {
    uint64_t v;
    memcpy(&v, NPS5_G2H(ctx, g), 8);
    return v;
}
static inline void rf_wr32(GuestContext *ctx, uint64_t g, uint32_t v) { memcpy(NPS5_G2H(ctx, g), &v, 4); }
static inline void rf_wr64(GuestContext *ctx, uint64_t g, uint64_t v) { memcpy(NPS5_G2H(ctx, g), &v, 8); }

void nps5_ryfog_calc_job(GuestContext *ctx) {
    pthread_once(&g_rf.once, rf_init);
    const uint64_t req = ctx->rsi;
    if ((!g_rf.on && !g_rf.log_max) || !req || !NPS5_G2H(ctx, req)) {
        rf_call_body(ctx, 0);
        SHIM_RETURN();
    }
    const long nreq = atomic_fetch_add(&g_rf.nreq, 1) + 1;
    const uint64_t arr = rf_rd64(ctx, req);
    const uint32_t cnt = rf_rd32(ctx, req + 8), cap = rf_rd32(ctx, req + 12), key = rf_rd32(ctx, req + 16);
    static _Thread_local Nps5RfName in[NPS5_RF_MAX_LIST], out[NPS5_RF_MAX_LIST];
    int n = 0, readable = cnt <= NPS5_RF_MAX_LIST && (cnt == 0 || (arr && NPS5_G2H(ctx, arr)));
    for (uint32_t i = 0; readable && i < cnt; i++) {
        in[i].ptr = rf_rd64(ctx, arr + 8ULL * i);
        if (!rf_read_name(ctx, in[i].ptr, in[i].name)) readable = 0;
        n++;
    }
    const int logit = g_rf.log_max && atomic_fetch_add(&g_rf.nlog, 1) < g_rf.log_max;
    if (logit) {
        if (readable)
            rf_log("before", nreq, key, cnt, cap, in, n);
        else
            fprintf(stderr, "[ryfog] req %ld key 0x%x cnt %u cap 0x%x: list not readable (left as it is)\n", nreq, key,
                    cnt, cap);
    }
    int m = -1;
    if (g_rf.on && g_rf.rule_ok && readable) {
        int state = atomic_load_explicit(&g_rf.check, memory_order_acquire);
        if (state == NPS5_RF_UNCHECKED) state = rf_check_block(ctx);
        if (state == NPS5_RF_CHECK_OK) m = nps5_rf_apply(&g_rf.rule, in, n, out, NPS5_RF_MAX_LIST);
    }
    if (m < 0 || !nps5_rf_differs(in, n, out, m)) {
        rf_call_body(ctx, 0);
        SHIM_RETURN();
    }
    // the new array below the caller's red zone; the body runs below it
    const uint64_t base = (ctx->rsp - 128 - 8ULL * (uint64_t)m) & ~15ULL;
    for (int i = 0; i < m; i++)
        rf_wr64(ctx, base + 8ULL * (uint64_t)i, out[i].ptr);
    rf_wr64(ctx, req, base);
    rf_wr32(ctx, req + 8, (uint32_t)m);
    rf_wr32(ctx, req + 12, (uint32_t)m | 0x80000000u);
    const long nrew = atomic_fetch_add(&g_rf.nrew, 1) + 1;
    if (logit)
        rf_log("after", nreq, key, (uint32_t)m, (uint32_t)m | 0x80000000u, out, m);
    else if (nrew == 1 || nrew % 256 == 0)
        fprintf(stderr, "[ryfog] rewrote %ld of %ld requests (key 0x%x: %d -> %d names)\n", nrew, nreq, key, n, m);
    rf_call_body(ctx, base);
    rf_wr64(ctx, req, arr);
    rf_wr32(ctx, req + 8, cnt);
    rf_wr32(ctx, req + 12, cap);
    SHIM_RETURN();
}
