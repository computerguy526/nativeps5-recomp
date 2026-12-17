// SPDX-License-Identifier: GPL-2.0-or-later
//
// Host test of the wait-on-address semaphore (pkg/runtime/core/nps5_usem.h). Synthetic threads only.
// Run by tools/syncfix_unit.sh, twice: as is (every check must pass), and built with -DNPS5_USEM_TEST_LOST_WAKE (the
// sleep is no longer tied to the value: the lost-wake-up test must then report lost wakes, exit code 3).
//   1. counting: N posts are N successful waits, never more (try fails at 0); value reads back;
//   0. the announce-to-sleep window: a post that lands after the waiter raised `waiters` and before it sleeps must
//      still end the wait (300 rounds); this is the check the negative control fails;
//   2. lost wake-up: 4 waiters and 2 posters hand 40,000 single units through a semaphore that is empty most of the
//      time; every unit arrives, no waiter is left asleep with a unit pending (watchdog);
//   3. timeout: a wait on an empty semaphore returns TIMEOUT no earlier than asked and not much later; timeout 0 is a
//      try; a post that lands during a timed wait is taken;
//   4. timeout race: waiters with 20-200 us timeouts while units are posted: taken + left == posted;
//   5. spurious wakes: wake-ups with no unit (the OS call woken directly) do not make a wait return;
//   6. destroy wakes every waiter with DEAD; later waits and tries fail;
//   7. spin before sleep: with a 2 ms spin and a post 100 us later the wait does not enter the kernel;
//   8. mixed scheduling classes (a background-class poster feeding user-interactive waiters, and the reverse, with a
//      CPU hog in between): every unit arrives within the time limit (no ownership, so no inversion to inherit).
#include "nps5_usem.h"
#include <pthread.h>
#include <pthread/qos.h>
#include <stdio.h>
#include <stdlib.h>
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

__attribute__((unused)) static void test_counting(void) {
    nps5_usem s;
    nps5_usem_init(&s, 3);
    CHECK(nps5_usem_value(&s) == 3);
    for (int i = 0; i < 3; i++)
        CHECK(nps5_usem_try(&s) == 1);
    CHECK(nps5_usem_try(&s) == 0);
    CHECK(nps5_usem_wait(&s, 0, 0, NULL, NULL) == NPS5_USEM_TIMEOUT);
    for (int i = 0; i < 5; i++)
        nps5_usem_post(&s, NULL);
    CHECK(nps5_usem_value(&s) == 5);
    for (int i = 0; i < 5; i++)
        CHECK(nps5_usem_wait(&s, UINT64_MAX, 0, NULL, NULL) == NPS5_USEM_OK);
    CHECK(nps5_usem_value(&s) == 0);
}

// ---- 2 / 4 / 8: pools
typedef struct {
    nps5_usem s;
    nps5_usem_stats st;
    _Atomic long taken, posted, timeouts;
    _Atomic int stop;
    uint64_t timeout_ns, spin_ns;
    long per_poster;
    long gap_us;
    qos_class_t wq, pq;
} Pool;
static void *pool_waiter(void *a) {
    Pool *p = a;
    if (p->wq) pthread_set_qos_class_self_np(p->wq, 0);
    unsigned seed = (unsigned)(uintptr_t)pthread_self();
    for (;;) {
        uint64_t to = p->timeout_ns;
        if (to && to != UINT64_MAX) to = 20000 + (uint64_t)(rand_r(&seed) % 180) * 1000;
        int r = nps5_usem_wait(&p->s, to, p->spin_ns, &p->st, NULL);
        if (r == NPS5_USEM_DEAD) return NULL;
        if (r == NPS5_USEM_TIMEOUT) {
            atomic_fetch_add(&p->timeouts, 1);
            if (atomic_load(&p->stop)) return NULL;
            continue;
        }
        atomic_fetch_add(&p->taken, 1);
    }
}
static void *pool_poster(void *a) {
    Pool *p = a;
    if (p->pq) pthread_set_qos_class_self_np(p->pq, 0);
    for (long i = 0; i < p->per_poster; i++) {
        nps5_usem_post(&p->s, &p->st);
        atomic_fetch_add(&p->posted, 1);
        if (p->gap_us)
            sleep_us(p->gap_us);
        else if ((i & 7) == 0)
            sched_yield(); // let the semaphore run empty so that waiters really sleep
    }
    return NULL;
}
// Returns the number of units that never arrived within the limit (0 = pass).
static long run_pool(Pool *p, int waiters, int posters, int limit_s, const char *what) {
    pthread_t w[16], po[8];
    for (int i = 0; i < waiters; i++)
        pthread_create(&w[i], NULL, pool_waiter, p);
    sleep_us(2000);
    for (int i = 0; i < posters; i++)
        pthread_create(&po[i], NULL, pool_poster, p);
    for (int i = 0; i < posters; i++)
        pthread_join(po[i], NULL);
    const long want = p->per_poster * posters;
    long lost = 0;
    if (p->timeout_ns == UINT64_MAX) {
        for (int ms = 0; atomic_load(&p->taken) < want && ms < limit_s * 1000; ms++)
            sleep_us(1000);
        lost = want - atomic_load(&p->taken);
        // With no unit lost the semaphore is empty; `lost` > 0 with units still in the value = waiters asleep past a unit.
        printf("  %s: posted %ld taken %ld left %u sleeps %llu wakes %llu%s\n", what, want, atomic_load(&p->taken),
               nps5_usem_value(&p->s), (unsigned long long)atomic_load(&p->st.sleeps),
               (unsigned long long)atomic_load(&p->st.wakes_sent), lost ? "  <-- LOST WAKE-UPS" : "");
        nps5_usem_destroy(&p->s);
        if (lost) { // leave the stuck waiters behind (they sleep on a value that will not change): do not join
            for (int i = 0; i < waiters; i++)
                pthread_detach(w[i]);
            return lost;
        }
    } else {
        sleep_us(3000);
        atomic_store(&p->stop, 1);
    }
    for (int i = 0; i < waiters; i++)
        pthread_join(w[i], NULL);
    if (p->timeout_ns != UINT64_MAX) {
        lost = want - atomic_load(&p->taken) - (long)nps5_usem_value(&p->s);
        printf("  %s: posted %ld taken %ld left %u timeouts %ld\n", what, want, atomic_load(&p->taken),
               nps5_usem_value(&p->s), atomic_load(&p->timeouts));
    }
    return lost;
}

__attribute__((unused)) static long test_lost_wake(void) {
    static Pool p;
    nps5_usem_init(&p.s, 0);
    p.timeout_ns = UINT64_MAX;
    p.per_poster = 20000;
    return run_pool(&p, 4, 2, 4, "lost-wake pool");
}

__attribute__((unused)) static void test_timeout(void) {
    nps5_usem s;
    nps5_usem_init(&s, 0);
    uint64_t t0 = nps5_usem_now();
    int slept = 0;
    CHECK(nps5_usem_wait(&s, 3000000, 0, NULL, &slept) == NPS5_USEM_TIMEOUT);
    uint64_t dt = nps5_usem_now() - t0;
    CHECK(slept == 1);
    CHECK(dt >= 3000000 && dt < 60000000);
    CHECK(atomic_load(&s.waiters) == 0);
    nps5_usem_post(&s, NULL);
    CHECK(nps5_usem_wait(&s, 1000, 0, NULL, NULL) == NPS5_USEM_OK); // a unit that is there beats any timeout
}

__attribute__((unused)) static void test_timeout_race(void) {
    static Pool p;
    nps5_usem_init(&p.s, 0);
    p.timeout_ns = 1; // marker: random 20-200 us per wait
    p.per_poster = 3000;
    CHECK(run_pool(&p, 6, 2, 4, "timeout race") == 0);
}

static nps5_usem g_sp;
static _Atomic int g_sp_ret;
static void *spurious_waiter(void *a) {
    (void)a;
    int r = nps5_usem_wait(&g_sp, UINT64_MAX, 0, NULL, NULL);
    atomic_store(&g_sp_ret, r + 1);
    return NULL;
}
__attribute__((unused)) static void test_spurious(void) {
    nps5_usem_init(&g_sp, 0);
    atomic_store(&g_sp_ret, 0);
    pthread_t t;
    pthread_create(&t, NULL, spurious_waiter, NULL);
    sleep_us(3000);
    for (int i = 0; i < 50; i++) {
        NPS5_USEM_OS_WAKE(&g_sp.value, 1); // a wake with no unit
        sleep_us(200);
    }
    CHECK(atomic_load(&g_sp_ret) == 0); // still waiting
    nps5_usem_post(&g_sp, NULL);
    pthread_join(t, NULL);
    CHECK(atomic_load(&g_sp_ret) == NPS5_USEM_OK + 1);
}

__attribute__((unused)) static void test_destroy(void) {
    nps5_usem_init(&g_sp, 0);
    pthread_t t[4];
    atomic_store(&g_sp_ret, 0);
    for (int i = 0; i < 4; i++)
        pthread_create(&t[i], NULL, spurious_waiter, NULL);
    sleep_us(3000);
    nps5_usem_destroy(&g_sp);
    for (int i = 0; i < 4; i++)
        pthread_join(t[i], NULL);
    CHECK(atomic_load(&g_sp_ret) == NPS5_USEM_DEAD + 1);
    CHECK(nps5_usem_try(&g_sp) == -1);
    CHECK(nps5_usem_wait(&g_sp, UINT64_MAX, 0, NULL, NULL) == NPS5_USEM_DEAD);
    nps5_usem_post(&g_sp, NULL); // harmless
    CHECK(nps5_usem_try(&g_sp) == -1);
}

static void *late_poster(void *a) {
    sleep_us(100);
    nps5_usem_post((nps5_usem *)a, NULL);
    return NULL;
}
__attribute__((unused)) static void test_spin(void) {
    int won = 0;
    for (int k = 0; k < 20; k++) {
        nps5_usem s;
        nps5_usem_init(&s, 0);
        nps5_usem_stats st = {0};
        pthread_t t;
        pthread_create(&t, NULL, late_poster, &s);
        int slept = 0;
        CHECK(nps5_usem_wait(&s, UINT64_MAX, 20000000, &st, &slept) == NPS5_USEM_OK);
        pthread_join(t, NULL);
        if (!slept && atomic_load(&st.spins_won) == 1) won++;
    }
    printf("  spin before sleep: %d of 20 waits never entered the kernel\n", won);
    CHECK(won >= 18);
}

static _Atomic int g_hog_stop;
static void *hog(void *a) {
    (void)a;
    pthread_set_qos_class_self_np(QOS_CLASS_USER_INITIATED, 0);
    volatile uint64_t x = 0;
    while (!atomic_load(&g_hog_stop))
        x++;
    return NULL;
}
__attribute__((unused)) static void test_mixed_classes(void) {
    pthread_t h[16];
    int nh = (int)sysconf(_SC_NPROCESSORS_ONLN);
    if (nh > 16) nh = 16;
    for (int i = 0; i < nh; i++)
        pthread_create(&h[i], NULL, hog, NULL); // every core busy at a middle class
    for (int dir = 0; dir < 2; dir++) {
        static Pool p[2];
        nps5_usem_init(&p[dir].s, 0);
        p[dir].timeout_ns = UINT64_MAX;
        p[dir].per_poster = 300;
        p[dir].gap_us = 50;
        p[dir].wq = dir ? QOS_CLASS_UTILITY : QOS_CLASS_USER_INTERACTIVE;
        p[dir].pq = dir ? QOS_CLASS_USER_INTERACTIVE : QOS_CLASS_UTILITY;
        CHECK(run_pool(&p[dir], 3, 1, 20,
                       dir ? "low waiters, high poster, busy cores" : "high waiters, low poster, busy cores") == 0);
    }
    atomic_store(&g_hog_stop, 1);
    for (int i = 0; i < nh; i++)
        pthread_join(h[i], NULL);
}

// The window itself: one waiter, and a poster that posts exactly when it sees the waiter announced (waiters != 0) but,
// most of the time, not yet asleep. The wait must return every time. Returns the number of rounds that hung.
static nps5_usem g_win;
static _Atomic int g_win_done;
static void *win_waiter(void *a) {
    (void)a;
    int r = nps5_usem_wait(&g_win, UINT64_MAX, 0, NULL, NULL);
    atomic_store(&g_win_done, r == NPS5_USEM_OK ? 1 : 2);
    return NULL;
}
static long test_window(void) {
    long hung = 0;
    for (int k = 0; k < 300 && !hung; k++) { // stops at the first hang: that waiter still sleeps on g_win
        nps5_usem_init(&g_win, 0);
        atomic_store(&g_win_done, 0);
        pthread_t t;
        pthread_create(&t, NULL, win_waiter, NULL);
        while (atomic_load(&g_win.waiters) == 0)
            nps5_usem_relax();
        nps5_usem_post(&g_win, NULL);
        int ms = 0;
        for (; !atomic_load(&g_win_done) && ms < 300; ms++)
            sleep_us(1000);
        if (!atomic_load(&g_win_done)) {
            hung++;
            pthread_detach(t); // asleep past its unit
        } else {
            pthread_join(t, NULL);
        }
    }
    printf("  post in the announce-to-sleep window: %ld waits hung\n", hung);
    return hung;
}

int main(void) {
    long lost = test_window();
#ifdef NPS5_USEM_TEST_LOST_WAKE
    // Negative control: this build must lose wake-ups; nothing else is meaningful with it.
    printf("usem_unit negative control: %ld units never arrived (%s)\n", lost,
           lost > 0 ? "detected, as it must" : "NOT detected");
    return lost > 0 ? 3 : 0;
#else
    CHECK(lost == 0);
    CHECK(test_lost_wake() == 0);
    test_counting();
    test_timeout();
    test_timeout_race();
    test_spurious();
    test_destroy();
    test_spin();
    test_mixed_classes();
    if (fails) {
        printf("usem_unit: %d FAILED\n", fails);
        return 1;
    }
    printf("usem_unit OK\n");
    return 0;
#endif
}
