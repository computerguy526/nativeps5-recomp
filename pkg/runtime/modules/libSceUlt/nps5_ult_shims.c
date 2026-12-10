// SPDX-License-Identifier: GPL-2.0-or-later
//
// libSceUlt shims: guest registers -> nps5_ult.c. Bound by NID (pkg/emitter/ult_shims.go) to exactly
// the system-module exports below; with NPS5_ULT off each one gives the answer the import had while
// unbound under NPS5_UNRESOLVED_RET0=1 (0, nothing done, counted as an unresolved import).

#include "nps5_diag.h"
#include "nps5_ult.h"
#include "recomp_runtime.h"

#include <stdbool.h>
#include <stdio.h>

static uint64_t ult_caller(const GuestContext *ctx) {
    if (RECOMP_MEM_OK(ctx) && ctx->rsp + 8 <= ctx->mem_size) return *(const uint64_t *)(ctx->mem_base + ctx->rsp);
    return 0;
}

static bool ult_legacy(GuestContext *ctx, const char *name, const char *nid) {
    if (nps5_ult_enabled()) return false;
    uint64_t caller = ult_caller(ctx);
    nps5_diag_unresolved_hit(name, nid, "libSceUlt", ctx->rip, caller);
    fprintf(stderr,
            "[ps4-recomp] WARN: Called unimplemented function '%s' (NID: %s, Lib: libSceUlt) at RIP=0x%llx (caller "
            "RIP=0x%llx, RSP=0x%llx)\n",
            name, nid, (unsigned long long)ctx->rip, (unsigned long long)caller, (unsigned long long)ctx->rsp);
    fflush(stderr);
    ctx->rax = 0;
    return true;
}

#define ULT_LEGACY(name, nid)                                                                                          \
    do {                                                                                                               \
        if (ult_legacy(ctx, (name), (nid))) SHIM_RETURN();                                                             \
    } while (0)

#define ULT_RET32(v)                                                                                                   \
    do {                                                                                                               \
        ctx->rax = (uint64_t)(int64_t)(int32_t)(v);                                                                    \
        SHIM_RETURN();                                                                                                 \
    } while (0)

// Object names are for the log only: at most 31 bytes, nothing when unreadable.
static const char *ult_name(const GuestContext *ctx, uint64_t g, char buf[32]) {
    buf[0] = 0;
    if (!g || !RECOMP_MEM_OK(ctx) || g >= ctx->mem_size) return buf;
    const char *s = (const char *)(ctx->mem_base + g);
    uint64_t lim = ctx->mem_size - g;
    if (lim > 31) lim = 31;
    uint64_t i = 0;
    for (; i < lim && s[i]; i++)
        buf[i] = s[i];
    buf[i] = 0;
    return buf;
}

static uint32_t ult_u32(const GuestContext *ctx, uint64_t g) {
    if (!g || !RECOMP_MEM_OK(ctx) || g + 4 > ctx->mem_size) return 0;
    return *(const uint32_t *)(ctx->mem_base + g);
}

// uint64_t sceUltUlthreadRuntimeGetWorkAreaSize(uint32_t maxNumUlthread, uint32_t numWorkerThread)
void shim_nps5_ult_runtime_get_work_area_size(GuestContext *ctx) {
    ULT_LEGACY("sceUltUlthreadRuntimeGetWorkAreaSize", "grs2pbc2awM");
    ctx->rax = nps5_ult_runtime_work_area_size((uint32_t)ctx->rdi, (uint32_t)ctx->rsi);
    SHIM_RETURN();
}

// int _sceUltUlthreadRuntimeCreate(runtime, name, maxNumUlthread, numWorkerThread, workArea, optParam[, buildVersion])
void shim_nps5_ult_runtime_create(GuestContext *ctx) {
    ULT_LEGACY("_sceUltUlthreadRuntimeCreate", "jw9FkZBXo-g");
    char name[32];
    ULT_RET32(nps5_ult_runtime_create(ctx->rdi, ult_name(ctx, ctx->rsi, name), (uint32_t)ctx->rdx, (uint32_t)ctx->rcx,
                                      ctx->r8));
}

// int sceUltUlthreadRuntimeDestroy(runtime)
void shim_nps5_ult_runtime_destroy(GuestContext *ctx) {
    ULT_LEGACY("sceUltUlthreadRuntimeDestroy", "-gxcs521SvA");
    ULT_RET32(nps5_ult_runtime_destroy(ctx->rdi));
}

// uint64_t sceUltWaitingQueueResourcePoolGetWorkAreaSize(uint32_t numThreads, uint32_t numSyncObjects)
void shim_nps5_ult_wqpool_get_work_area_size(GuestContext *ctx) {
    ULT_LEGACY("sceUltWaitingQueueResourcePoolGetWorkAreaSize", "WIWV1Qd7PFU");
    ctx->rax = nps5_ult_wqpool_work_area_size((uint32_t)ctx->rdi, (uint32_t)ctx->rsi);
    SHIM_RETURN();
}

// int _sceUltWaitingQueueResourcePoolCreate(pool, name, numThreads, numSyncObjects, workArea, optParam[, buildVersion])
void shim_nps5_ult_wqpool_create(GuestContext *ctx) {
    ULT_LEGACY("_sceUltWaitingQueueResourcePoolCreate", "YiHujOG9vXY");
    char name[32];
    ULT_RET32(nps5_ult_wqpool_create(ctx->rdi, ult_name(ctx, ctx->rsi, name), (uint32_t)ctx->rdx, (uint32_t)ctx->rcx,
                                     ctx->r8));
}

// int sceUltWaitingQueueResourcePoolDestroy(pool)
void shim_nps5_ult_wqpool_destroy(GuestContext *ctx) {
    ULT_LEGACY("sceUltWaitingQueueResourcePoolDestroy", "or55417wcDk");
    ULT_RET32(nps5_ult_wqpool_destroy(ctx->rdi));
}

// int _sceUltMutexCreate(mutex, name, waitingQueueResourcePool, optParam[, buildVersion])
void shim_nps5_ult_mutex_create(GuestContext *ctx) {
    ULT_LEGACY("_sceUltMutexCreate", "mmt8Sa6tL6c");
    char name[32];
    uint32_t attr = ctx->rcx ? ult_u32(ctx, ctx->rcx + NPS5_ULT_MUTEX_OPT_ATTRIBUTE_OFFSET) : 0;
    ULT_RET32(nps5_ult_mutex_create(ctx->rdi, ult_name(ctx, ctx->rsi, name), ctx->rdx, attr));
}

// int sceUltMutexDestroy(mutex)
void shim_nps5_ult_mutex_destroy(GuestContext *ctx) {
    ULT_LEGACY("sceUltMutexDestroy", "jW+HnafeS3Y");
    ULT_RET32(nps5_ult_mutex_destroy(ctx->rdi));
}

// int sceUltMutexLock(mutex)
void shim_nps5_ult_mutex_lock(GuestContext *ctx) {
    ULT_LEGACY("sceUltMutexLock", "8hEGkR1pfr8");
    ULT_RET32(nps5_ult_mutex_lock(ctx->rdi));
}

// int sceUltMutexTryLock(mutex)
void shim_nps5_ult_mutex_trylock(GuestContext *ctx) {
    ULT_LEGACY("sceUltMutexTryLock", "jOsUG0BJI-Y");
    ULT_RET32(nps5_ult_mutex_trylock(ctx->rdi));
}

// int sceUltMutexUnlock(mutex)
void shim_nps5_ult_mutex_unlock(GuestContext *ctx) {
    ULT_LEGACY("sceUltMutexUnlock", "h0XebKiMBtk");
    ULT_RET32(nps5_ult_mutex_unlock(ctx->rdi));
}
