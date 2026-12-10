// Host unit test of the libSceUlt HLE (pkg/runtime/modules/libSceUlt): work-area sizes, runtime and
// waiting-queue pool records, mutex semantics (exclusion across threads, recursion, TryLock, owner
// checks, destroy while held or waited on, re-creation at a reused address), the shims' register
// handling on a fake GuestContext, and the NPS5_ULT / NPS5_UNRESOLVED_RET0 gate. Synthetic objects
// only (made-up guest addresses); no guest code runs. Built by tools/ult_unit.sh.
#include "nps5_ult.h"
#include "recomp_runtime.h"

#include <pthread.h>
#include <sched.h>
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
            printf("FAIL %s:%d %s\n", __FILE__, __LINE__, #c);                                                         \
            fails++;                                                                                                   \
        }                                                                                                              \
    } while (0)

// ---- runtime stub the shims link against: the unresolved-import counter
static int g_unres_hits;
static char g_unres_last[64];
static pthread_mutex_t g_unres_mu = PTHREAD_MUTEX_INITIALIZER;
void nps5_diag_unresolved_hit(const char *name, const char *nid, const char *lib, uint64_t rip, uint64_t caller) {
    (void)nid;
    (void)rip;
    (void)caller;
    pthread_mutex_lock(&g_unres_mu);
    g_unres_hits++;
    snprintf(g_unres_last, sizeof g_unres_last, "%s/%s", name ? name : "?", lib ? lib : "?");
    pthread_mutex_unlock(&g_unres_mu);
}

#if defined(__has_feature)
#if __has_feature(thread_sanitizer)
#define ULT_TSAN 1
#endif
#endif

#define OK NPS5_ULT_OK
#define E_NULL NPS5_ULT_ERROR_NULL
#define E_ALIGN NPS5_ULT_ERROR_ALIGNMENT
#define E_INVALID NPS5_ULT_ERROR_INVALID
#define E_PERM NPS5_ULT_ERROR_PERMISSION
#define E_STATE NPS5_ULT_ERROR_STATE
#define E_BUSY NPS5_ULT_ERROR_BUSY

static const uint64_t POOL = 0x10000, RT = 0x11000, WORK = 0x12000, M1 = 0x20000, M2 = 0x20100;

static void sleep_ms(int ms) {
    struct timespec ts = {ms / 1000, (long)(ms % 1000) * 1000000L};
    nanosleep(&ts, NULL);
}

static void test_sizes(void) {
    CHECK(nps5_ult_wqpool_work_area_size(4, 4) == 32u * (4 + 8 + 2)); // 448
    CHECK(nps5_ult_wqpool_work_area_size(1, 1) == 32u * 5);
    CHECK(nps5_ult_wqpool_work_area_size(0x80000000u, 0) == 64); // the 32-bit node sum wraps
    CHECK(nps5_ult_runtime_work_area_size(4, 4) == 3568);
    CHECK(nps5_ult_runtime_work_area_size(1, 1) == 1184);
    CHECK((nps5_ult_runtime_work_area_size(7, 3) & 7) == 0);
}

static void test_records(void) {
    nps5_ult_reset_for_test();
    CHECK(nps5_ult_runtime_create(0, "rt", 4, 4, WORK) == E_NULL);
    CHECK(nps5_ult_runtime_create(RT, "rt", 4, 4, 0) == E_NULL);
    CHECK(nps5_ult_runtime_create(RT + 4, "rt", 4, 4, WORK) == E_ALIGN);
    CHECK(nps5_ult_runtime_create(RT, "rt", 4, 4, WORK + 2) == E_ALIGN);
    CHECK(nps5_ult_runtime_create(RT, "rt", 0, 4, WORK) == E_INVALID);
    CHECK(nps5_ult_runtime_create(RT, "rt", 4, 4, WORK) == OK);
    CHECK(nps5_ult_runtime_create(RT, "rt2", 4, 4, WORK) == OK); // re-created without Destroy: replaces
    CHECK(nps5_ult_wqpool_create(POOL, "pool", 4, 0, WORK + 0x1000) == E_INVALID);
    CHECK(nps5_ult_wqpool_create(POOL, "pool", 4, 4, WORK + 0x1000) == OK);
    Nps5UltStats s;
    nps5_ult_stats(&s);
    CHECK(s.runtimes == 1 && s.pools == 1 && s.mutexes == 0);
    CHECK(nps5_ult_runtime_destroy(0) == E_NULL);
    CHECK(nps5_ult_runtime_destroy(RT + 8) == E_STATE);
    CHECK(nps5_ult_runtime_destroy(RT) == OK);
    CHECK(nps5_ult_runtime_destroy(RT) == E_STATE);
    CHECK(nps5_ult_wqpool_destroy(POOL) == OK);
    CHECK(nps5_ult_wqpool_destroy(POOL) == E_STATE);
    nps5_ult_stats(&s);
    CHECK(s.runtimes == 0 && s.pools == 0);
}

static void test_mutex_single_thread(void) {
    nps5_ult_reset_for_test();
    CHECK(nps5_ult_mutex_create(M1, "m", POOL, 0) == E_INVALID); // pool not created
    CHECK(nps5_ult_wqpool_create(POOL, "pool", 4, 4, WORK) == OK);
    CHECK(nps5_ult_mutex_create(0, "m", POOL, 0) == E_NULL);
    CHECK(nps5_ult_mutex_create(M1, "m", 0, 0) == E_NULL);
    CHECK(nps5_ult_mutex_create(M1 + 4, "m", POOL, 0) == E_ALIGN);
    CHECK(nps5_ult_mutex_create(M1, "m", POOL, 0) == OK);
    CHECK(nps5_ult_mutex_lock(0) == E_NULL);
    CHECK(nps5_ult_mutex_lock(M2) == E_STATE); // never created
    CHECK(nps5_ult_mutex_unlock(M1) == E_PERM); // not held
    CHECK(nps5_ult_mutex_lock(M1) == OK);
    CHECK(nps5_ult_mutex_lock(M1) == E_STATE); // non-recursive relock by the owner
    CHECK(nps5_ult_mutex_trylock(M1) == E_STATE); // same through TryLock
    CHECK(nps5_ult_mutex_destroy(M1) == E_STATE); // held
    CHECK(nps5_ult_mutex_create(M1, "m", POOL, 0) == E_STATE); // re-created while held
    CHECK(nps5_ult_mutex_unlock(M1) == OK);
    CHECK(nps5_ult_mutex_unlock(M1) == E_PERM);
    CHECK(nps5_ult_mutex_trylock(M1) == OK);
    CHECK(nps5_ult_mutex_unlock(M1) == OK);
    CHECK(nps5_ult_mutex_create(M1, "m-again", POOL, 0) == OK); // idle record at a reused address: replaced
    CHECK(nps5_ult_mutex_destroy(M1) == OK);
    CHECK(nps5_ult_mutex_destroy(M1) == E_STATE);
    CHECK(nps5_ult_mutex_lock(M1) == E_STATE); // destroyed
    CHECK(nps5_ult_mutex_unlock(M1) == E_STATE);

    // recursive (option attribute bit 0)
    CHECK(nps5_ult_mutex_create(M2, "r", POOL, NPS5_ULT_MUTEX_ATTR_RECURSIVE) == OK);
    CHECK(nps5_ult_mutex_lock(M2) == OK);
    CHECK(nps5_ult_mutex_lock(M2) == OK);
    CHECK(nps5_ult_mutex_trylock(M2) == OK);
    CHECK(nps5_ult_mutex_unlock(M2) == OK);
    CHECK(nps5_ult_mutex_unlock(M2) == OK);
    CHECK(nps5_ult_mutex_destroy(M2) == E_STATE); // still held once
    CHECK(nps5_ult_mutex_unlock(M2) == OK);
    CHECK(nps5_ult_mutex_unlock(M2) == E_PERM);
    CHECK(nps5_ult_mutex_destroy(M2) == OK);
    Nps5UltStats s;
    nps5_ult_stats(&s);
    CHECK(s.mutexes == 0 && s.locks == 2 + 3 + 0 && s.unlocks == 2 + 3);
}

// ---- threads

typedef struct {
    uint64_t obj;
    int iters;
    volatile long *counter;
    atomic_int *started;
    atomic_int phase; // test 2: 1 = trying to lock, 2 = got the lock, 3 = released
    int32_t rc;
} Arg;

static void *inc_worker(void *p) {
    Arg *a = p;
    atomic_fetch_add(a->started, 1);
    while (atomic_load(a->started) < 8)
        sched_yield();
    for (int i = 0; i < a->iters; i++) {
        if (nps5_ult_mutex_lock(a->obj) != OK) {
            a->rc = -1;
            return NULL;
        }
        long v = *a->counter; // read-modify-write with a window: lost updates without exclusion
        if ((i & 63) == 0) sched_yield();
        *a->counter = v + 1;
        if (nps5_ult_mutex_unlock(a->obj) != OK) {
            a->rc = -2;
            return NULL;
        }
    }
    return NULL;
}

static void test_exclusion(void) {
    nps5_ult_reset_for_test();
    CHECK(nps5_ult_wqpool_create(POOL, "pool", 8, 4, WORK) == OK);
    CHECK(nps5_ult_mutex_create(M1, "count", POOL, 0) == OK);
    volatile long counter = 0;
    atomic_int started = 0;
    pthread_t th[8];
    Arg args[8];
    for (int i = 0; i < 8; i++) {
        args[i] = (Arg){.obj = M1, .iters = 20000, .counter = &counter, .started = &started};
        pthread_create(&th[i], NULL, inc_worker, &args[i]);
    }
    for (int i = 0; i < 8; i++) {
        pthread_join(th[i], NULL);
        CHECK(args[i].rc == 0);
    }
    CHECK(counter == 8 * 20000);
    Nps5UltStats s;
    nps5_ult_stats(&s);
    CHECK(s.locks == 8 * 20000 && s.unlocks == 8 * 20000);
    printf("exclusion: 8 threads x 20000, counter %ld, contended %llu\n", counter, (unsigned long long)s.contended);
}

static void *blocker(void *p) {
    Arg *a = p;
    atomic_store(&a->phase, 1);
    a->rc = nps5_ult_mutex_lock(a->obj);
    atomic_store(&a->phase, 2);
    if (a->rc == OK) {
        sleep_ms(20);
        atomic_store(&a->phase, 3);
        a->rc = nps5_ult_mutex_unlock(a->obj);
    }
    return NULL;
}

static void *try_other(void *p) {
    Arg *a = p;
    a->rc = nps5_ult_mutex_trylock(a->obj);
    if (a->rc == OK) a->rc = nps5_ult_mutex_unlock(a->obj);
    return NULL;
}

static void *unlock_other(void *p) {
    Arg *a = p;
    a->rc = nps5_ult_mutex_unlock(a->obj);
    return NULL;
}

static void test_blocking(void) {
    nps5_ult_reset_for_test();
    CHECK(nps5_ult_wqpool_create(POOL, "pool", 4, 4, WORK) == OK);
    CHECK(nps5_ult_mutex_create(M1, "b", POOL, 0) == OK);
    CHECK(nps5_ult_mutex_lock(M1) == OK);

    // another thread: TryLock -> BUSY, Unlock -> PERMISSION (not the owner)
    Arg t = {.obj = M1};
    pthread_t th;
    pthread_create(&th, NULL, try_other, &t);
    pthread_join(th, NULL);
    CHECK(t.rc == E_BUSY);
    Arg u = {.obj = M1};
    pthread_create(&th, NULL, unlock_other, &u);
    pthread_join(th, NULL);
    CHECK(u.rc == E_PERM);

    // a second thread blocks in Lock until the owner unlocks
    Arg b = {.obj = M1};
    pthread_create(&th, NULL, blocker, &b);
    while (atomic_load(&b.phase) < 1)
        sched_yield();
    sleep_ms(50);
    CHECK(atomic_load(&b.phase) == 1); // still waiting
    CHECK(nps5_ult_mutex_destroy(M1) == E_STATE); // held and waited on
    CHECK(nps5_ult_wqpool_destroy(POOL) == E_STATE); // a thread waits on a mutex of the pool
    CHECK(nps5_ult_mutex_unlock(M1) == OK);
    while (atomic_load(&b.phase) < 2)
        sched_yield();
    CHECK(b.rc == OK);
    int32_t tr = nps5_ult_mutex_trylock(M1); // the waiter owns it now (BUSY), unless its 20 ms hold already ended
    if (tr == OK) CHECK(nps5_ult_mutex_unlock(M1) == OK);
    CHECK(tr == E_BUSY || (tr == OK && atomic_load(&b.phase) == 3));
    pthread_join(th, NULL);
    CHECK(b.rc == OK);
    Nps5UltStats s;
    nps5_ult_stats(&s);
    CHECK(s.contended >= 1);
    CHECK(nps5_ult_mutex_destroy(M1) == OK);
    CHECK(nps5_ult_wqpool_destroy(POOL) == OK); // nothing waits any more
}

// ---- shims on a fake GuestContext

#define ARENA (1u << 20)
static GuestContext *C;
#define H(a) ((uint8_t *)C->mem_base + (a))
#define CALL(fn)                                                                                                       \
    do {                                                                                                               \
        uint64_t rsp0 = C->rsp;                                                                                        \
        fn(C);                                                                                                         \
        CHECK(C->rsp == rsp0 + 8);                                                                                     \
        C->rsp = rsp0;                                                                                                 \
    } while (0)

void shim_nps5_ult_runtime_get_work_area_size(GuestContext *);
void shim_nps5_ult_runtime_create(GuestContext *);
void shim_nps5_ult_runtime_destroy(GuestContext *);
void shim_nps5_ult_wqpool_get_work_area_size(GuestContext *);
void shim_nps5_ult_wqpool_create(GuestContext *);
void shim_nps5_ult_wqpool_destroy(GuestContext *);
void shim_nps5_ult_mutex_create(GuestContext *);
void shim_nps5_ult_mutex_destroy(GuestContext *);
void shim_nps5_ult_mutex_lock(GuestContext *);
void shim_nps5_ult_mutex_trylock(GuestContext *);
void shim_nps5_ult_mutex_unlock(GuestContext *);

static void regs(uint64_t a, uint64_t b, uint64_t c, uint64_t d, uint64_t e, uint64_t f) {
    C->rdi = a;
    C->rsi = b;
    C->rdx = c;
    C->rcx = d;
    C->r8 = e;
    C->r9 = f;
    C->rax = 0xdeadbeefdeadbeefull;
}

// The caller's sequence: sizes, aligned work areas, runtime + pool, three mutexes, lock/unlock, teardown.
static void shim_sequence(int expect_on) {
    const uint64_t name = 0x3000, opt = 0x3100, ga_rt = 0x4000, ga_pool = 0x5000, rt = 0x6000, pool = 0x7000,
                   m[3] = {0x8000, 0x8200, 0x8400};
    strcpy((char *)H(name), "TestMutex-with-a-name-longer-than-31-bytes");
    memset(H(opt), 0, 128);
    *(uint32_t *)H(opt + 16) = NPS5_ULT_MUTEX_ATTR_RECURSIVE;
    int hits0 = g_unres_hits;

    regs(4, 4, 0, 0, 0, 0);
    CALL(shim_nps5_ult_runtime_get_work_area_size);
    CHECK(C->rax == (expect_on ? 3568u : 0));
    regs(4, 4, 0, 0, 0, 0);
    CALL(shim_nps5_ult_wqpool_get_work_area_size);
    CHECK(C->rax == (expect_on ? 448u : 0));
    regs(rt, name, 4, 4, ga_rt, 0);
    CALL(shim_nps5_ult_runtime_create);
    CHECK(C->rax == 0);
    regs(pool, name, 4, 4, ga_pool, 0);
    CALL(shim_nps5_ult_wqpool_create);
    CHECK(C->rax == 0);
    for (int i = 0; i < 3; i++) {
        regs(m[i], name, pool, i == 2 ? opt : 0, 0x10000000, 0);
        CALL(shim_nps5_ult_mutex_create);
        CHECK(C->rax == 0);
    }
    regs(m[0], 0, 0, 0, 0, 0);
    CALL(shim_nps5_ult_mutex_lock);
    CHECK(C->rax == 0);
    regs(m[0], 0, 0, 0, 0, 0);
    CALL(shim_nps5_ult_mutex_trylock); // non-recursive, held by this thread
    CHECK(C->rax == (expect_on ? (uint64_t)(int64_t)E_STATE : 0));
    CHECK(!expect_on || C->rax == 0xffffffff80810006ull); // sign-extended 32-bit error
    regs(m[2], 0, 0, 0, 0, 0);
    CALL(shim_nps5_ult_mutex_lock);
    CALL(shim_nps5_ult_mutex_lock); // recursive via the option block
    CHECK(C->rax == 0);
    CALL(shim_nps5_ult_mutex_unlock);
    CALL(shim_nps5_ult_mutex_unlock);
    CHECK(C->rax == 0);
    regs(m[0], 0, 0, 0, 0, 0);
    CALL(shim_nps5_ult_mutex_unlock);
    CHECK(C->rax == 0);
    regs(m[1], 0, 0, 0, 0, 0);
    CALL(shim_nps5_ult_mutex_unlock); // never locked
    CHECK(C->rax == (expect_on ? (uint64_t)(int64_t)E_PERM : 0));
    Nps5UltStats s;
    nps5_ult_stats(&s);
    if (expect_on) {
        CHECK(s.runtimes == 1 && s.pools == 1 && s.mutexes == 3);
        CHECK(s.locks == 3 && s.unlocks == 3);
        CHECK(g_unres_hits == hits0);
    } else {
        CHECK(s.runtimes == 0 && s.pools == 0 && s.mutexes == 0 && s.locks == 0);
        CHECK(g_unres_hits == hits0 + 15); // every call counted as an unresolved import
        CHECK(strcmp(g_unres_last, "sceUltMutexUnlock/libSceUlt") == 0);
    }
    for (int i = 0; i < 3; i++) {
        regs(m[i], 0, 0, 0, 0, 0);
        CALL(shim_nps5_ult_mutex_destroy);
        CHECK(C->rax == 0);
    }
    regs(pool, 0, 0, 0, 0, 0);
    CALL(shim_nps5_ult_wqpool_destroy);
    CHECK(C->rax == 0);
    regs(rt, 0, 0, 0, 0, 0);
    CALL(shim_nps5_ult_runtime_destroy);
    CHECK(C->rax == 0);
    nps5_ult_stats(&s);
    CHECK(s.runtimes == 0 && s.pools == 0 && s.mutexes == 0);
}

// The same counter workload through the shims with the gate off (the unbound answer: Lock/Unlock do nothing).
// Informational: shows the lost updates the module prevents; not a CHECK (a lucky schedule may lose none).
static void *inc_worker_shims(void *p) {
    Arg *a = p;
    GuestContext *ctx = calloc(1, sizeof *ctx);
    ctx->mem_size = 0x10000;
    ctx->mem_base = calloc(1, 0x10000);
    ctx->rsp = 0x8000;
    atomic_fetch_add(a->started, 1);
    while (atomic_load(a->started) < 8)
        sched_yield();
    for (int i = 0; i < a->iters; i++) {
        ctx->rdi = a->obj;
        shim_nps5_ult_mutex_lock(ctx);
        ctx->rsp -= 8;
        long v = *a->counter;
        if ((i & 63) == 0) sched_yield();
        *a->counter = v + 1;
        ctx->rdi = a->obj;
        shim_nps5_ult_mutex_unlock(ctx);
        ctx->rsp -= 8;
    }
    free(ctx->mem_base);
    free(ctx);
    return NULL;
}

static void control_gate_off(void) {
    setenv("NPS5_ULT", "0", 1);
    nps5_ult_reset_for_test();
    volatile long counter = 0;
    atomic_int started = 0;
    pthread_t th[8];
    Arg args[8];
    for (int i = 0; i < 8; i++) {
        args[i] = (Arg){.obj = M1, .iters = 2000, .counter = &counter, .started = &started};
        pthread_create(&th[i], NULL, inc_worker_shims, &args[i]);
    }
    for (int i = 0; i < 8; i++)
        pthread_join(th[i], NULL);
    printf("control (NPS5_ULT=0, unbound answer): counter %ld of %d\n", counter, 8 * 2000);
    unsetenv("NPS5_ULT");
    nps5_ult_reset_for_test();
}

static void test_shims_and_gate(void) {
    C = calloc(1, sizeof(GuestContext));
    C->mem_size = ARENA;
    C->mem_base = calloc(1, ARENA);
    C->rsp = 0xf000;
    *(uint64_t *)H(C->rsp) = 0x401234; // return address the legacy log reports as the caller

    // unset + not a RET0 title: on
    unsetenv("NPS5_ULT");
    unsetenv("NPS5_UNRESOLVED_RET0");
    nps5_ult_reset_for_test();
    CHECK(nps5_ult_enabled() == 1);
    shim_sequence(1);

    // RET0 title, switch unset: the unbound answer it was validated with
    setenv("NPS5_UNRESOLVED_RET0", "1", 1);
    nps5_ult_reset_for_test();
    CHECK(nps5_ult_enabled() == 0);
    shim_sequence(0);

    // RET0 title with NPS5_ULT=1: on
    setenv("NPS5_ULT", "1", 1);
    nps5_ult_reset_for_test();
    CHECK(nps5_ult_enabled() == 1);
    shim_sequence(1);

    // NPS5_ULT=0 on any title: the unbound answer
    unsetenv("NPS5_UNRESOLVED_RET0");
    setenv("NPS5_ULT", "0", 1);
    nps5_ult_reset_for_test();
    CHECK(nps5_ult_enabled() == 0);
    shim_sequence(0);
    unsetenv("NPS5_ULT");
    nps5_ult_reset_for_test();

    // an unreadable name does not fault (object names are log-only)
    regs(0x9000, ARENA + 0x100, 0, 0, 0, 0);
    C->rdx = 4;
    C->rcx = 4;
    C->r8 = 0xa000;
    CALL(shim_nps5_ult_wqpool_create);
    CHECK(C->rax == 0);
    regs(0x9100, ARENA - 4, 0x9000, ARENA - 8, 0, 0); // option block past the arena: attribute 0
    CALL(shim_nps5_ult_mutex_create);
    CHECK(C->rax == 0);
    regs(0x9100, 0, 0, 0, 0, 0);
    CALL(shim_nps5_ult_mutex_lock);
    CALL(shim_nps5_ult_mutex_lock);
    CHECK(C->rax == (uint64_t)(int64_t)E_STATE); // not recursive
    nps5_ult_reset_for_test();
}

int main(void) {
    test_sizes();
    test_records();
    test_mutex_single_thread();
    test_exclusion();
    test_blocking();
    test_shims_and_gate();
#ifndef ULT_TSAN
    control_gate_off(); // races on purpose: not in the thread-sanitizer build
#endif
    if (fails) {
        printf("ult_unit: %d FAILED\n", fails);
        return 1;
    }
    printf("ult_unit: all passed\n");
    return 0;
}
