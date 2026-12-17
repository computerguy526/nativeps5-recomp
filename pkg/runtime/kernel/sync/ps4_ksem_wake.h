// Kernel semaphore wake policy (sceKernelSignalSema), pure logic, unit-tested in tests/threading/ksema_unit.c.
//
// The default wakes every waiter on each signal (pthread_cond_broadcast): with N threads parked on one semaphore
// (a job system's worker pool), a signal of 1 wakes all N, one takes the unit and N-1 go back to sleep. Each futile
// wake is a kernel wake-up, a mutex re-acquire and a new cvwait on the host: CPU that the game's real threads
// (audio, render) need, for nothing.
//
// NPS5_SEMA_WAKE=1 (default off) wakes only as many waiters as units were signalled, when every waiter needs
// one unit. If any waiter needs more than one unit (needCount > 1), the signal still wakes all of them: a targeted
// wake could pick a waiter that cannot proceed and leave one that could asleep. Cancel and delete always wake all.
#ifndef PS4_KSEM_WAKE_H
#define PS4_KSEM_WAKE_H
#include <stdint.h>

// Number of pthread_cond_signal calls for one sceKernelSignalSema(signalCount); -1 = pthread_cond_broadcast.
// targeted: NPS5_SEMA_WAKE on; waiters: threads inside the wait loop; big_waiters: those of them with needCount > 1.
static inline int ps4_ksem_wake_count(int targeted, int waiters, int big_waiters, int32_t signal_count) {
    if (!targeted || big_waiters > 0) return -1;
    if (waiters <= 0 || signal_count <= 0) return 0;
    return signal_count < waiters ? (int)signal_count : waiters;
}

#endif
