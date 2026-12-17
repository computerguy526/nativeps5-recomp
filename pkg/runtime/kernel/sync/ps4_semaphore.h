#ifndef PS4_SEMAPHORE_H
#define PS4_SEMAPHORE_H

#include "recomp_runtime.h"
#include <stdint.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

// Re-reads NPS5_SEMA_WAKE / NPS5_SEMA_STATS (tests).
void ps4_ksem_reload_config(void);

// POSIX semaphore shims
void shim_sem_init(GuestContext *ctx);
void shim_sem_destroy(GuestContext *ctx);
void shim_sem_wait(GuestContext *ctx);
void shim_sem_trywait(GuestContext *ctx);
void shim_sem_timedwait(GuestContext *ctx);
void shim_sem_post(GuestContext *ctx);
void shim_sem_getvalue(GuestContext *ctx);

// scePthread semaphore shims
void shim_scePthreadSemInit(GuestContext *ctx);
void shim_scePthreadSemDestroy(GuestContext *ctx);
void shim_scePthreadSemWait(GuestContext *ctx);
void shim_scePthreadSemTrywait(GuestContext *ctx);
void shim_scePthreadSemTimedwait(GuestContext *ctx);
void shim_scePthreadSemPost(GuestContext *ctx);
void shim_scePthreadSemGetvalue(GuestContext *ctx);

// POSIX-style guest semaphores from the host side (tests): slot id as stored in the guest sem_t.
// ps4_isem_wait: timeout_ns UINT64_MAX = no limit; returns 0 = unit taken, 1 = timed out, 2 = destroyed, -1 = unknown id.
int ps4_isem_create(unsigned value);
int ps4_isem_destroy(int id);
int ps4_isem_wait(int id, uint64_t timeout_ns);
int ps4_isem_post(int id);
int ps4_isem_getvalue(int id);
void ps4_isem_reload_config(void);       // re-reads NPS5_SYNC_USEM / NPS5_SEM_SPIN_US (only while no semaphore exists)
void ps4_isem_usem_stats(uint64_t out[3]); // NPS5_SYNC_USEM: kernel sleeps, wakes sent, waits won by the spin
void ps4_ksem_reload_config(void);

// Orbis Kernel Semaphores
typedef int32_t OrbisKernelSema;

int sceKernelCreateSema(OrbisKernelSema *sem, const char *pName, uint32_t attr, int32_t initCount, int32_t maxCount, const void *pOptParam);
int sceKernelDeleteSema(OrbisKernelSema sem);
// NPS5_SEMA_STATS counters (signals, sleeps, wakes, futile wakes) of one kernel semaphore; tests. 0 or -1 (unknown id).
int ps4_ksem_stats(OrbisKernelSema sem, uint64_t out[4]);
int sceKernelWaitSema(OrbisKernelSema sem, int32_t needCount, uint32_t *pTimeout);
int sceKernelSignalSema(OrbisKernelSema sem, int32_t signalCount);
int sceKernelPollSema(OrbisKernelSema sem, int32_t needCount);
int sceKernelCancelSema(OrbisKernelSema sem, int32_t setCount, int32_t *pNumWaitThreads);

void shim_sceKernelCreateSema(GuestContext *ctx);
void shim_sceKernelDeleteSema(GuestContext *ctx);
void shim_sceKernelWaitSema(GuestContext *ctx);
void shim_sceKernelSignalSema(GuestContext *ctx);
void shim_sceKernelPollSema(GuestContext *ctx);
void shim_sceKernelCancelSema(GuestContext *ctx);

#ifdef __cplusplus
}
#endif

#endif // PS4_SEMAPHORE_H

