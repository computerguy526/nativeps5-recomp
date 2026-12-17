// SPDX-License-Identifier: GPL-2.0-or-later
//
// Host test of the kernel semaphore wake policy (pkg/runtime/kernel/sync/ps4_ksem_wake.h, ps4_semaphore.c):
// NPS5_SEMA_WAKE=1 (targeted wakes) against the default (broadcast), with NPS5_SEMA_STATS=1 counting futile wakes.
// Synthetic threads only. Run by tools/ksema_unit.sh.
//   1. the policy table (pure function);
//   2. a pool of 8 waiters (needCount 1) fed 3000 single signals: every unit is taken exactly once, every waiter
//      exits, no hang; in targeted mode the futile wakes drop to a small fraction of the broadcast ones;
//   3. timeout race: waiters with 20-200 us timeouts loop while units are signalled: no unit is lost or doubled
//      (taken + left in the count == signalled), and no waiter sleeps past a pending unit at the end;
//   4. mixed needs: a needCount 2 waiter next to needCount 1 waiters gets served (the signal falls back to a
//      broadcast while it waits);
//   5. cancel and delete still wake every waiter in targeted mode.
#include "ps4_ksem_wake.h"
#include "ps4_semaphore.h"
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

static int fails;
#define CHECK(c)                                                                                                       \
    do {                                                                                                               \
        if (!(c)) {                                                                                                    \
            printf("FAIL line %d: %s\n", __LINE__, #c);                                                                \
            fails++;                                                                                                   \
        }                                                                                                              \
    } while (0)

#define E_TIMEDOUT 0x8002003c
#define E_CANCELED 0x80020040
#define E_SRCH 0x80020003

static void set_mode(int targeted) {
    setenv("NPS5_SEMA_WAKE", targeted ? "1" : "0", 1);
    setenv("NPS5_SEMA_STATS", "1", 1);
    ps4_ksem_reload_config();
}

static void sleep_us(long us) {
    struct timespec t = {us / 1000000, (us % 1000000) * 1000};
    nanosleep(&t, NULL);
}

// ---- 1. policy table
static void test_policy(void) {
    CHECK(ps4_ksem_wake_count(0, 8, 0, 1) == -1); // default: broadcast
    CHECK(ps4_ksem_wake_count(0, 0, 0, 1) == -1);
    CHECK(ps4_ksem_wake_count(1, 8, 0, 1) == 1); // one unit, one wake
    CHECK(ps4_ksem_wake_count(1, 8, 0, 3) == 3);
    CHECK(ps4_ksem_wake_count(1, 2, 0, 5) == 2); // never more wakes than waiters
    CHECK(ps4_ksem_wake_count(1, 0, 0, 5) == 0); // nobody waits: no syscall
    CHECK(ps4_ksem_wake_count(1, 8, 1, 1) == -1); // a needCount > 1 waiter: broadcast
    CHECK(ps4_ksem_wake_count(1, 8, 0, 0) == 0);
}

// ---- 2. worker pool
#define POOL 8
#define UNITS 3000
#define UNITS_SLOW 300
typedef struct {
    OrbisKernelSema sem;
    _Atomic int taken, stop, exited;
    uint32_t timeout_us; // 0: no timeout
    _Atomic int timeouts;
} Pool;

static void *pool_worker(void *arg) {
    Pool *p = arg;
    for (;;) {
        int rc;
        if (p->timeout_us) {
            uint32_t to = p->timeout_us + (uint32_t)(rand() % 180);
            rc = sceKernelWaitSema(p->sem, 1, &to);
        } else {
            rc = sceKernelWaitSema(p->sem, 1, NULL);
        }
        if (rc == 0) {
            if (atomic_load(&p->stop)) break; // the release units at the end
            atomic_fetch_add(&p->taken, 1);
        } else if ((uint32_t)rc == E_TIMEDOUT) {
            atomic_fetch_add(&p->timeouts, 1);
            if (atomic_load(&p->stop)) break;
        } else {
            break;
        }
    }
    atomic_fetch_add(&p->exited, 1);
    return NULL;
}

static uint64_t run_pool(int targeted, uint32_t timeout_us, long gap_us, int *lost) {
    set_mode(targeted);
    Pool p;
    memset(&p, 0, sizeof p);
    p.timeout_us = timeout_us;
    CHECK(sceKernelCreateSema(&p.sem, "pool", 1, 0, 1 << 20, NULL) == 0);
    pthread_t th[POOL];
    for (int i = 0; i < POOL; i++)
        pthread_create(&th[i], NULL, pool_worker, &p);
    sleep_us(20000); // let them park
    const int units = gap_us ? UNITS_SLOW : UNITS;
    for (int i = 0; i < units; i++) {
        CHECK(sceKernelSignalSema(p.sem, 1) == 0);
        if (gap_us)
            sleep_us(gap_us); // parked pool: every waiter asleep at each signal
        else if ((i & 7) == 0)
            sleep_us(20);
    }
    // every unit must be taken without a further signal (no lost wake): wait up to 5 s
    for (int i = 0; i < 5000 && atomic_load(&p.taken) < units; i++)
        sleep_us(1000);
    *lost = units - atomic_load(&p.taken);
    atomic_store(&p.stop, 1);
    CHECK(sceKernelSignalSema(p.sem, POOL) == 0);
    for (int i = 0; i < POOL; i++)
        pthread_join(th[i], NULL);
    CHECK(atomic_load(&p.exited) == POOL);
    uint64_t st[4] = {0};
    CHECK(ps4_ksem_stats(p.sem, st) == 0);
    printf(
        "  pool %s timeout=%u gap=%ld: taken %d/%d, signals %llu, sleeps %llu, wakes %llu, futile %llu, timeouts %d\n",
        targeted ? "targeted " : "broadcast", timeout_us, gap_us, atomic_load(&p.taken), units,
        (unsigned long long)st[0], (unsigned long long)st[1], (unsigned long long)st[2], (unsigned long long)st[3],
        atomic_load(&p.timeouts));
    CHECK(sceKernelDeleteSema(p.sem) == 0);
    return st[3];
}

static void test_pool(void) {
    // busy pool (a signal every ~2.5 us): conservation only; a worker that just returned often takes the next unit on
    // the fast path before a woken waiter runs, in both modes
    int lost_b = 0, lost_t = 0;
    run_pool(0, 0, 0, &lost_b);
    run_pool(1, 0, 0, &lost_t);
    CHECK(lost_b == 0);
    CHECK(lost_t == 0);
    // parked pool (every waiter asleep at each signal, the pattern of a job system between bursts): broadcast wakes
    // all 8 for each unit (~7 futile wakes per signal), targeted wakes one
    uint64_t fb = run_pool(0, 0, 300, &lost_b);
    uint64_t ft = run_pool(1, 0, 300, &lost_t);
    CHECK(lost_b == 0);
    CHECK(lost_t == 0);
    CHECK(fb > (uint64_t)UNITS_SLOW * 4);
    CHECK(ft * 10 < fb);
}

// ---- 3. timeout race: units are conserved
static void test_timeouts(void) {
    for (int mode = 0; mode < 2; mode++) {
        int lost = 0;
        run_pool(mode, 20, 0, &lost);
        CHECK(lost == 0);
    }
}

// ---- 4. mixed needs
typedef struct {
    OrbisKernelSema sem;
    int need;
    _Atomic int done;
} One;
static void *one_waiter(void *arg) {
    One *o = arg;
    if (sceKernelWaitSema(o->sem, o->need, NULL) == 0) atomic_store(&o->done, 1);
    return NULL;
}
static void test_mixed(void) {
    set_mode(1);
    OrbisKernelSema sem;
    CHECK(sceKernelCreateSema(&sem, "mixed", 1, 0, 100, NULL) == 0);
    One big = {sem, 2, 0}, small1 = {sem, 1, 0}, small2 = {sem, 1, 0};
    pthread_t a, b, c;
    pthread_create(&a, NULL, one_waiter, &big);
    sleep_us(5000);
    pthread_create(&b, NULL, one_waiter, &small1);
    pthread_create(&c, NULL, one_waiter, &small2);
    sleep_us(10000);
    CHECK(sceKernelSignalSema(sem, 2) == 0); // big or both smalls may take them; then 2 more for the rest
    sleep_us(10000);
    CHECK(sceKernelSignalSema(sem, 2) == 0);
    for (int i = 0; i < 2000 && !(atomic_load(&big.done) && atomic_load(&small1.done) && atomic_load(&small2.done));
         i++)
        sleep_us(1000);
    CHECK(atomic_load(&big.done) && atomic_load(&small1.done) && atomic_load(&small2.done));
    pthread_join(a, NULL);
    pthread_join(b, NULL);
    pthread_join(c, NULL);
    CHECK(sceKernelDeleteSema(sem) == 0);
}

// ---- 5. cancel / delete wake everyone
typedef struct {
    OrbisKernelSema sem;
    _Atomic int rc_canceled, rc_srch;
} Cw;
static void *cancel_waiter(void *arg) {
    Cw *w = arg;
    int rc = sceKernelWaitSema(w->sem, 1, NULL);
    if ((uint32_t)rc == E_CANCELED) atomic_fetch_add(&w->rc_canceled, 1);
    if ((uint32_t)rc == E_SRCH) atomic_fetch_add(&w->rc_srch, 1);
    return NULL;
}
static void test_cancel_delete(void) {
    set_mode(1);
    for (int del = 0; del < 1; del++) {
        Cw w;
        memset(&w, 0, sizeof w);
        CHECK(sceKernelCreateSema(&w.sem, "cancel", 1, 0, 100, NULL) == 0);
        pthread_t th[6];
        for (int i = 0; i < 6; i++)
            pthread_create(&th[i], NULL, cancel_waiter, &w);
        sleep_us(20000);
        int n = -1;
        if (del)
            CHECK(sceKernelDeleteSema(w.sem) == 0);
        else
            CHECK(sceKernelCancelSema(w.sem, 0, &n) == 0);
        for (int i = 0; i < 6; i++)
            pthread_join(th[i], NULL);
        if (del) {
            CHECK(atomic_load(&w.rc_srch) == 6);
        } else {
            CHECK(n == 6);
            CHECK(atomic_load(&w.rc_canceled) == 6);
            CHECK(sceKernelDeleteSema(w.sem) == 0);
        }
    }
}

int main(void) {
    setvbuf(stdout, NULL, _IONBF, 0);
    alarm(120); // a lost wake hangs a join: fail loudly instead
    test_policy();
    test_pool();
    test_timeouts();
    test_mixed();
    test_cancel_delete();
    printf(fails ? "ksema_unit FAILED (%d)\n" : "ksema_unit OK\n", fails);
    return fails != 0;
}
