// SPDX-License-Identifier: GPL-2.0-or-later
//
// NPS5_TROPHIES=1: the NpTrophy2 and NpUniversalDataSystem shims forward to a host (core/nps5_trophy_host.h) that
// implements them; with NPS5_GPU=kyty that is Kyty's trophy library. Each row names a bound shim, the NID of the
// host export and what each guest argument is:
//   i  32-bit integer              q  64-bit integer, passed on unchanged (also a guest callback address)
//   p  guest pointer, translated   h  opaque object the host handed out earlier, passed on unchanged
//   b  bool (0 or 1)               f  float in xmm0..   d  double in xmm0..
// Integer-class arguments take rdi, rsi, rdx, rcx, r8, r9, then the guest stack; floats take xmm0, xmm1, ...
// Without a host the shim's own body answers (the offline stubs in nps5_online_stubs.c).
#include "nps5_online.h"

#include <stdatomic.h>
#include <string.h>

typedef struct Nps5TrophyRow {
    const char *name, *nid, *kinds;
} Nps5TrophyRow;

// Generated from the signatures in Kyty's libs/libTrophy.cpp (LIB_FUNC table) for the shims the emitter binds
// (pkg/emitter/online_stubs.go); sceNpTrophy2UnregisterUnlockCallback has no Kyty implementation and stays a stub.
static const Nps5TrophyRow g_rows[] = {
    {"sceNpTrophy2CreateContext", "Bagshr7OQ6Q", "piiq"},
    {"sceNpTrophy2CreateHandle", "Gz1rmUZpROM", "p"},
    {"sceNpTrophy2DestroyContext", "sysY2FHYff4", "i"},
    {"sceNpTrophy2DestroyHandle", "d8P11CI40KE", "i"},
    {"sceNpTrophy2GetGameInfo", "4IzqhhUQ3nk", "iipp"},
    {"sceNpTrophy2GetTrophyInfoArray", "y3zHpdZO6ME", "iiiippp"},
    {"sceNpTrophy2RegisterContext", "bIDov3wBu5Q", "iiq"},
    {"sceNpTrophy2RegisterUnlockCallback", "sUXGfNMalIo", "qq"},
    {"sceNpUniversalDataSystemCreateContext", "5zBnau1uIEo", "piiq"},
    {"sceNpUniversalDataSystemCreateEvent", "p+GcLqwpL9M", "phpp"},
    {"sceNpUniversalDataSystemCreateEventPropertyArray", "Hm7qubT3b70", "p"},
    {"sceNpUniversalDataSystemCreateEventPropertyObject", "s6W4Zl4Slgk", "p"},
    {"sceNpUniversalDataSystemCreateHandle", "hT0IAEvN+M0", "p"},
    {"sceNpUniversalDataSystemDestroyContext", "wB7IWzGp2v0", "i"},
    {"sceNpUniversalDataSystemDestroyEvent", "wG+84pnNIuo", "h"},
    {"sceNpUniversalDataSystemDestroyEventPropertyArray", "W-0xwY0ZMjw", "h"},
    {"sceNpUniversalDataSystemDestroyEventPropertyObject", "kKUH0Viib3c", "h"},
    {"sceNpUniversalDataSystemDestroyHandle", "AUIHb7jUX3I", "i"},
    {"sceNpUniversalDataSystemEventPropertyArraySetArray", "rdi9BAfDLq8", "hhp"},
    {"sceNpUniversalDataSystemEventPropertyArraySetBool", "0+l4QSWCM4E", "hb"},
    {"sceNpUniversalDataSystemEventPropertyArraySetFloat32", "JmgwKm96Lq4", "hf"},
    {"sceNpUniversalDataSystemEventPropertyArraySetInt32", "BypQuF113-k", "hi"},
    {"sceNpUniversalDataSystemEventPropertyArraySetObject", "XY14n3jNIpE", "hhp"},
    {"sceNpUniversalDataSystemEventPropertyArraySetString", "4llLk7YJRTE", "hp"},
    {"sceNpUniversalDataSystemEventPropertyObjectSetArray", "Wxbg5x3pTXA", "hphp"},
    {"sceNpUniversalDataSystemEventPropertyObjectSetBool", "Fidd8vWgyVE", "hpb"},
    {"sceNpUniversalDataSystemEventPropertyObjectSetFloat32", "lbPlT4+QVcE", "hpf"},
    {"sceNpUniversalDataSystemEventPropertyObjectSetFloat64", "4Fu8tHW+u-k", "hpd"},
    {"sceNpUniversalDataSystemEventPropertyObjectSetInt32", "YE4dbtbz6OE", "hpi"},
    {"sceNpUniversalDataSystemEventPropertyObjectSetInt64", "56QLTqx911s", "hpq"},
    {"sceNpUniversalDataSystemEventPropertyObjectSetObject", "74ASEqxSnkM", "hphp"},
    {"sceNpUniversalDataSystemEventPropertyObjectSetString", "MfDb+4Nln64", "hpp"},
    {"sceNpUniversalDataSystemEventPropertyObjectSetUInt32", "AzD4irAcKE4", "hpi"},
    {"sceNpUniversalDataSystemEventPropertyObjectSetUInt64", "xvsP5Yz6FmY", "hpq"},
    {"sceNpUniversalDataSystemInitialize", "sjaobBgqeB4", "p"},
    {"sceNpUniversalDataSystemPostEvent", "CzkKf7ahIyU", "iihq"},
    {"sceNpUniversalDataSystemRegisterContext", "tpFJ8LIKvPw", "iiq"},
};

static _Atomic(const Nps5TrophyHost *) g_host;

void nps5_trophy_set_host(const Nps5TrophyHost *host) { atomic_store_explicit(&g_host, host, memory_order_release); }

static const Nps5TrophyRow *find_row(const char *name) {
    for (size_t i = 0; i < sizeof g_rows / sizeof *g_rows; i++)
        if (strcmp(g_rows[i].name, name) == 0) return &g_rows[i];
    return NULL;
}

// Forwards the guest call in progress. Returns 1 with rax set (the caller returns to the guest), or 0 when no host
// serves it (the caller's own body runs). `cache` is the call site's own lookup result.
int nps5_trophy_forward(GuestContext *ctx, const char *name, const void **cache) {
    const Nps5TrophyHost *host = atomic_load_explicit(&g_host, memory_order_acquire);
    if (!host) return 0;
    const Nps5TrophyRow *row = *cache;
    if (!row) {
        row = find_row(name);
        if (!row) return 0;
        *cache = row;
    }
    const uint64_t regs[6] = {ctx->rdi, ctx->rsi, ctx->rdx, ctx->rcx, ctx->r8, ctx->r9};
    uint64_t args[7] = {0};
    unsigned gi = 0, fi = 0, n = 0;
    double fvalue = 0;
    int is_f32 = 0, has_float = 0;
    for (const char *k = row->kinds; *k && n < 7; k++) {
        if (*k == 'f' || *k == 'd') {
            // A floating-point argument takes the next xmm register. xmm0 holds it for the three setters that have one.
            fvalue = *k == 'f' ? (double)ctx->xmm[fi].f32[0] : ctx->xmm[fi].f64[0];
            is_f32 = *k == 'f';
            has_float = 1;
            fi++;
            continue;
        }
        const uint64_t raw = gi < 6 ? regs[gi] : NPS5_GUEST_STACK_ARG(ctx, gi - 6);
        gi++;
        switch (*k) {
            case 'i': args[n] = (uint32_t)raw; break;
            case 'b': args[n] = (raw & 0xff) != 0; break;
            case 'p': args[n] = (uint64_t)(uintptr_t)NPS5_G2H(ctx, raw); break;
            default: args[n] = raw; break; // q, h
        }
        n++;
    }
    int32_t result = 0;
    int served = has_float ? host->call_float(row->nid, args[0], args[1], fvalue, is_f32, &result)
                           : host->call(row->nid, args, &result);
    if (!served) return 0;
    ctx->rax = (uint64_t)(int64_t)result;
    return 1;
}
