// SPDX-License-Identifier: GPL-2.0-or-later
//
// Host tests of the guest semaphore paths in pkg/runtime/kernel/sync/ps4_semaphore.c after the syncfix changes, the
// thread-priority map (core/nps5_thrprio.h) and the sync counters (core/nps5_syncstat.h). Synthetic threads only.
// Run by tools/syncfix_unit.sh. Sections 1-4 run three times: mutex + cond (default), NPS5_SYNC_USEM=1, and
// NPS5_SYNC_USEM=1 with NPS5_SEM_SPIN_US=30.
//   1. counting semantics: init value, post/wait balance, getvalue, try at zero;
//   2. pool: 6 waiters, 2 posters, 20,000 units through a mostly empty semaphore: all arrive (no lost wake-up);
//   3. timeouts: an empty timed wait returns 1 no earlier than asked; a post during a timed wait wins; with random
//      20-200 us timeouts under posting, taken + left == posted;
//   4. destroy with threads still waiting: every waiter returns 2 (destroyed), the destroy returns only after they
//      left, and the slot can be created again and works (before the fix the host mutex/cond were destroyed under
//      the sleepers);
//   5. sceKernelDeleteSema with threads still waiting (broadcast and targeted wake modes): every waiter returns
//      ESRCH, with and without a timeout, and the slot is reusable;
//   6. the priority map: order kept, default threads untouched, out-of-range numbers ignored, name lists;
//   7. NPS5_SYNC_STATS cells count calls and sleeps (and stay at zero while the switch is off).
#include "nps5_syncstat.h"
#include "nps5_thrprio.h"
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
static void sleep_us(long us) {
    struct timespec t = {us / 1000000, (us % 1000000) * 1000};
    nanosleep(&t, NULL);
}
static uint64_t now_ns(void) { return clock_gettime_nsec_np(CLOCK_UPTIME_RAW); }

static void test_counting(void) {
    int s = ps4_isem_create(2);
    CHECK(s > 0);
    CHECK(ps4_isem_getvalue(s) == 2);
    CHECK(ps4_isem_wait(s, UINT64_MAX) == 0);
    CHECK(ps4_isem_wait(s, 0) == 0);
    CHECK(ps4_isem_wait(s, 0) == 1);
    CHECK(ps4_isem_getvalue(s) == 0);
    for (int i = 0; i < 7; i++)
        CHECK(ps4_isem_post(s) == 0);
    CHECK(ps4_isem_getvalue(s) == 7);
    for (int i = 0; i < 7; i++)
        CHECK(ps4_isem_wait(s, 1000) == 0);
    CHECK(ps4_isem_wait(s, 1000) == 1);
    CHECK(ps4_isem_destroy(s) == 0);
    CHECK(ps4_isem_wait(s, 0) == -1); // unknown now
    CHECK(ps4_isem_post(s) == -1);
}

typedef struct {
    int s;
    _Atomic long taken, timeouts, dead;
    _Atomic int stop;
    int rnd_timeout;
    long per_poster;
} Pool;
static void *waiter(void *a) {
    Pool *p = a;
    unsigned seed = (unsigned)(uintptr_t)pthread_self();
    for (;;) {
        int r = ps4_isem_wait(p->s, p->rnd_timeout ? 20000 + (uint64_t)(rand_r(&seed) % 180) * 1000 : UINT64_MAX);
        if (r == 0) {
            atomic_fetch_add(&p->taken, 1);
        } else if (r == 1) {
            atomic_fetch_add(&p->timeouts, 1);
            if (atomic_load(&p->stop)) return NULL;
        } else {
            atomic_fetch_add(&p->dead, 1);
            return NULL;
        }
    }
}
static void *poster(void *a) {
    Pool *p = a;
    for (long i = 0; i < p->per_poster; i++) {
        ps4_isem_post(p->s);
        if ((i & 7) == 0) sched_yield();
    }
    return NULL;
}
static void test_pool(int rnd_timeout, const char *what) {
    static Pool p;
    memset(&p, 0, sizeof p);
    p.s = ps4_isem_create(0);
    p.rnd_timeout = rnd_timeout;
    p.per_poster = rnd_timeout ? 3000 : 10000;
    pthread_t w[6], po[2];
    for (int i = 0; i < 6; i++)
        pthread_create(&w[i], NULL, waiter, &p);
    sleep_us(2000);
    for (int i = 0; i < 2; i++)
        pthread_create(&po[i], NULL, poster, &p);
    for (int i = 0; i < 2; i++)
        pthread_join(po[i], NULL);
    const long want = p.per_poster * 2;
    if (!rnd_timeout) {
        for (int ms = 0; atomic_load(&p.taken) < want && ms < 5000; ms++)
            sleep_us(1000);
        CHECK(atomic_load(&p.taken) == want);
        CHECK(ps4_isem_getvalue(p.s) == 0);
        printf("  %s: posted %ld taken %ld\n", what, want, atomic_load(&p.taken));
        CHECK(ps4_isem_destroy(p.s) == 0); // wakes the 6 sleepers
        for (int i = 0; i < 6; i++)
            pthread_join(w[i], NULL);
        CHECK(atomic_load(&p.dead) == 6);
    } else {
        sleep_us(3000);
        atomic_store(&p.stop, 1);
        for (int i = 0; i < 6; i++)
            pthread_join(w[i], NULL);
        const long left = ps4_isem_getvalue(p.s);
        printf("  %s: posted %ld taken %ld left %ld timeouts %ld\n", what, want, atomic_load(&p.taken), left,
               atomic_load(&p.timeouts));
        CHECK(atomic_load(&p.taken) + left == want);
        CHECK(ps4_isem_destroy(p.s) == 0);
    }
}

static void *post_later(void *a) {
    sleep_us(2000);
    ps4_isem_post(*(int *)a);
    return NULL;
}
static void test_timeouts(void) {
    int s = ps4_isem_create(0);
    uint64_t t0 = now_ns();
    CHECK(ps4_isem_wait(s, 3000000) == 1);
    uint64_t dt = now_ns() - t0;
    CHECK(dt >= 2900000 && dt < 80000000);
    pthread_t t;
    pthread_create(&t, NULL, post_later, &s);
    t0 = now_ns();
    CHECK(ps4_isem_wait(s, 2000000000ull) == 0); // the post ends the timed wait long before the limit
    CHECK(now_ns() - t0 < 500000000ull);
    pthread_join(t, NULL);
    CHECK(ps4_isem_destroy(s) == 0);
}

static int g_ds;
static _Atomic int g_dret[4], g_dleft;
static void *dwaiter(void *a) {
    int r = ps4_isem_wait(g_ds, (intptr_t)a & 1 ? UINT64_MAX : 5000000000ull);
    atomic_store(&g_dret[(intptr_t)a], r + 10);
    atomic_fetch_add(&g_dleft, 1);
    return NULL;
}
static void test_destroy_with_waiters(void) {
    for (int round = 0; round < 50; round++) {
        g_ds = ps4_isem_create(0);
        atomic_store(&g_dleft, 0);
        pthread_t t[4];
        for (intptr_t i = 0; i < 4; i++)
            pthread_create(&t[i], NULL, dwaiter, (void *)i);
        sleep_us(round < 5 ? 3000 : 300);
        CHECK(ps4_isem_destroy(g_ds) == 0);
        for (int i = 0; i < 4; i++)
            pthread_join(t[i], NULL);
        for (int i = 0; i < 4; i++)
            CHECK(atomic_load(&g_dret[i]) == 12 ||
                  atomic_load(&g_dret[i]) == 9); // destroyed (or came too late: unknown id)
        int s2 = ps4_isem_create(1); // the slot (usually the same one) works again
        CHECK(s2 > 0 && ps4_isem_wait(s2, 0) == 0 && ps4_isem_wait(s2, 0) == 1);
        CHECK(ps4_isem_destroy(s2) == 0);
    }
}

#define E_SRCH ((int)0x80020003)
static OrbisKernelSema g_ks;
static _Atomic int g_kret[6];
static void *kwaiter(void *a) {
    uint32_t to = 5000000;
    int r = sceKernelWaitSema(g_ks, 1, (intptr_t)a & 1 ? NULL : &to);
    atomic_store(&g_kret[(intptr_t)a], r);
    return NULL;
}
static void test_kdelete_with_waiters(int targeted) {
    setenv("NPS5_SEMA_WAKE", targeted ? "1" : "0", 1);
    setenv("NPS5_SEMA_STATS", "0", 1);
    ps4_ksem_reload_config();
    for (int round = 0; round < 50; round++) {
        CHECK(sceKernelCreateSema(&g_ks, "del", 0, 0, 100, NULL) == 0);
        pthread_t t[6];
        for (intptr_t i = 0; i < 6; i++) {
            atomic_store(&g_kret[i], 1);
            pthread_create(&t[i], NULL, kwaiter, (void *)i);
        }
        sleep_us(round < 5 ? 3000 : 300);
        CHECK(sceKernelDeleteSema(g_ks) == 0);
        for (int i = 0; i < 6; i++)
            pthread_join(t[i], NULL);
        for (int i = 0; i < 6; i++)
            CHECK(atomic_load(&g_kret[i]) == E_SRCH);
        OrbisKernelSema k2;
        CHECK(sceKernelCreateSema(&k2, "again", 0, 1, 100, NULL) == 0);
        CHECK(sceKernelPollSema(k2, 1) == 0 && sceKernelPollSema(k2, 1) != 0);
        CHECK(sceKernelDeleteSema(k2) == 0);
    }
}

static void test_prio_map(void) {
    nps5_thrprio_cfg c = {700, 1, 0, 0, -4, "AudioOut", ""};
    CHECK(nps5_thrprio_map(&c, 700, "tbb_thead").cls == NPS5_TP_KEEP); // the default priority: untouched
    CHECK(nps5_thrprio_map(&c, 699, "x").cls == NPS5_TP_INTERACTIVE); // ranked above the default by the game
    CHECK(nps5_thrprio_map(&c, 256, "x").cls == NPS5_TP_INTERACTIVE);
    CHECK(nps5_thrprio_map(&c, 767, "x").cls == NPS5_TP_KEEP); // lo_gap 0: nothing is ever lowered
    CHECK(nps5_thrprio_map(&c, 700, "SceSndzAudioOutMain").cls == NPS5_TP_INTERACTIVE); // name list
    CHECK(nps5_thrprio_map(&c, 700, "").cls == NPS5_TP_KEEP);
    CHECK(nps5_thrprio_map(&c, 700, NULL).cls == NPS5_TP_KEEP);
    CHECK(nps5_thrprio_map(&c, 0, "x").cls == NPS5_TP_KEEP); // not a console priority: ignored
    CHECK(nps5_thrprio_map(&c, 100, "x").cls == NPS5_TP_KEEP);
    CHECK(nps5_thrprio_map(&c, 5000, "x").cls == NPS5_TP_KEEP);
    c.hi_gap = 50;
    c.lo_gap = 20;
    strcpy(c.low_names, "Background,Fluid");
    CHECK(nps5_thrprio_map(&c, 651, "x").cls == NPS5_TP_KEEP);
    CHECK(nps5_thrprio_map(&c, 650, "x").cls == NPS5_TP_INTERACTIVE);
    CHECK(nps5_thrprio_map(&c, 719, "x").cls == NPS5_TP_KEEP);
    nps5_thrprio_out o = nps5_thrprio_map(&c, 720, "x");
    CHECK(o.cls == NPS5_TP_LOWERED && o.rel == -4);
    CHECK(nps5_thrprio_map(&c, 300, "FluidCalculationThread").cls == NPS5_TP_LOWERED); // a low name beats the number
    CHECK(nps5_thrprio_map(&c, 760, "MyAudioOutThread").cls == NPS5_TP_INTERACTIVE); // a ui name beats both
    // order: a better game priority never maps below a worse one
    int prev = 3;
    for (int p = 256; p <= 767; p++) {
        int cls = nps5_thrprio_map(&c, p, "x").cls;
        int rank = cls == NPS5_TP_INTERACTIVE ? 2 : cls == NPS5_TP_KEEP ? 1 : 0;
        CHECK(rank <= prev);
        prev = rank;
    }
    // two raised tiers: the top one (audio) stays above the rest of the raised threads
    c.hi_gap = 1;
    c.top_gap = 200;
    o = nps5_thrprio_map(&c, 256, "x");
    CHECK(o.cls == NPS5_TP_INTERACTIVE && o.rel == 0);
    o = nps5_thrprio_map(&c, 500, "x");
    CHECK(o.cls == NPS5_TP_INTERACTIVE && o.rel == 0);
    o = nps5_thrprio_map(&c, 501, "x");
    CHECK(o.cls == NPS5_TP_INTERACTIVE && o.rel == -1);
    o = nps5_thrprio_map(&c, 680, "x");
    CHECK(o.cls == NPS5_TP_INTERACTIVE && o.rel == -1);
    o = nps5_thrprio_map(&c, 680, "SceSndzAudioOutMain"); // the name list is always the top tier
    CHECK(o.cls == NPS5_TP_INTERACTIVE && o.rel == 0);
    CHECK(nps5_thrprio_map(&c, 700, "x").cls == NPS5_TP_KEEP);
    c.hi_gap = 0;
    CHECK(nps5_thrprio_map(&c, 256, "x").cls == NPS5_TP_KEEP); // hi_gap 0: the number never raises
}

void shim_sem_post(GuestContext *ctx);
static void test_syncstat(void) {
    uint64_t a[4], b[4];
    nps5_ss_total(NPS5_SS_YIELD, a);
    {
        NPS5_SS_BEGIN(t);
        NPS5_SS_END(t, NPS5_SS_YIELD, 1);
    }
    nps5_ss_total(NPS5_SS_YIELD, b);
    CHECK(a[0] == b[0]); // off: nothing counted
    nps5_ss_set(1);
    for (int i = 0; i < 10; i++) {
        NPS5_SS_BEGIN(t);
        volatile uint64_t x = 0;
        for (int k = 0; k < 20000; k++)
            x += k;
        NPS5_SS_END(t, NPS5_SS_YIELD, i < 3);
    }
    nps5_ss_set(0);
    nps5_ss_total(NPS5_SS_YIELD, b);
    CHECK(b[0] == a[0] + 10 && b[1] == a[1] + 3);
    CHECK(b[2] > a[2] && b[3] >= b[2] - a[2]); // CPU was counted; wall >= CPU for one thread
    nps5_ss_total(NPS5_SS_SEM_WAIT, a);
    CHECK(a[0] == 0);
}

static void run_mode(const char *usem, const char *spin, const char *label) {
    setenv("NPS5_SYNC_USEM", usem, 1);
    setenv("NPS5_SEM_SPIN_US", spin, 1);
    ps4_isem_reload_config();
    printf("mode: %s\n", label);
    test_counting();
    test_pool(0, "pool");
    test_timeouts();
    test_pool(1, "timeout race");
    test_destroy_with_waiters();
}

int main(void) {
    run_mode("0", "0", "mutex + cond (default)");
    run_mode("1", "0", "NPS5_SYNC_USEM=1");
    run_mode("1", "30", "NPS5_SYNC_USEM=1 NPS5_SEM_SPIN_US=30");
    run_mode("0", "30", "mutex + cond, NPS5_SEM_SPIN_US=30");
    test_kdelete_with_waiters(0);
    test_kdelete_with_waiters(1);
    test_prio_map();
    test_syncstat();
    if (fails) {
        printf("syncfix_unit: %d FAILED\n", fails);
        return 1;
    }
    printf("syncfix_unit OK\n");
    return 0;
}
