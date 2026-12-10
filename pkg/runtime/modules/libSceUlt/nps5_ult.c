// SPDX-License-Identifier: GPL-2.0-or-later
//
// libSceUlt (user-level threads) HLE: ulthread runtimes, waiting-queue resource pools and mutexes.
//
// The caller this was written for is a native layer inside a Unity PS5 title's user-assemblies module:
// at start it asks for a runtime's and a waiting-queue resource pool's work-area size, allocates them,
// creates the runtime and the pool, then builds its mutex class on ULT mutex objects
// (_sceUltMutexCreate with the pool, no option block) that ordinary threads lock and unlock;
// Destroy runs at teardown. It never creates an ulthread, so
// there is no scheduler here: a runtime is a record, and a mutex is a host mutex + condition
// variable with an owner, usable from any guest thread. Unbound, these imports answered 0 and did
// nothing (NPS5_UNRESOLVED_RET0): Create "succeeded" without an object and Lock gave no exclusion.
//
// State is host-side, keyed by the guest address of the object; the guest object is not written.
// Technique (host state keyed by the object address, host mutex/condition per ULT mutex) as in the
// AnyPS5 libSceUlt and its Ryty fork (both GPL-2.0), reimplemented here in C; the work-area sizes
// follow what AnyPS5 documents from the system module. Error choices that no console measurement
// backs are marked "assumed".

#include "nps5_ult.h"

#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum { ULT_RUNTIME = 0, ULT_POOL = 1, ULT_MUTEX = 2, ULT_KINDS = 3 };
#define ULT_BUCKETS 64

typedef struct UltObj {
    struct UltObj *next;
    uint64_t key;
    char name[32];
    uint64_t work_area; // runtime, pool
    uint32_t n1, n2; // runtime: max ulthreads, workers; pool: threads, sync objects
    // mutex
    uint64_t pool;
    bool recursive;
    bool alive; // false once destroyed (the record lives on while a thread still holds a reference)
    uint32_t refs; // threads inside a Lock/TryLock/Unlock of this record (guarded by g_mu)
    pthread_mutex_t mu;
    pthread_cond_t cv;
    pthread_t owner; // valid while owned
    bool owned;
    uint32_t count; // recursion depth while owned
    uint32_t waiters; // threads blocked in Lock
} UltObj;

static pthread_mutex_t g_mu = PTHREAD_MUTEX_INITIALIZER;
static UltObj *g_tab[ULT_KINDS][ULT_BUCKETS];
static _Atomic uint64_t g_live[ULT_KINDS];
static _Atomic uint64_t g_locks, g_contended, g_unlocks, g_errors;
static int g_enabled = -1;

static unsigned ult_bucket(uint64_t key) { return (unsigned)((key >> 3) ^ (key >> 11)) & (ULT_BUCKETS - 1); }

static UltObj *ult_find(int kind, uint64_t key) { // caller holds g_mu
    for (UltObj *o = g_tab[kind][ult_bucket(key)]; o; o = o->next)
        if (o->key == key) return o;
    return NULL;
}

static void ult_unlink(int kind, UltObj *obj) { // caller holds g_mu
    for (UltObj **pp = &g_tab[kind][ult_bucket(obj->key)]; *pp; pp = &(*pp)->next) {
        if (*pp == obj) {
            *pp = obj->next;
            obj->next = NULL;
            atomic_fetch_sub(&g_live[kind], 1);
            return;
        }
    }
}

static void ult_insert(int kind, UltObj *obj) { // caller holds g_mu
    unsigned b = ult_bucket(obj->key);
    obj->next = g_tab[kind][b];
    g_tab[kind][b] = obj;
    atomic_fetch_add(&g_live[kind], 1);
}

static void ult_free_mutex(UltObj *m) {
    pthread_mutex_destroy(&m->mu);
    pthread_cond_destroy(&m->cv);
    free(m);
}

static int32_t ult_err(int32_t rc) {
    if (rc != NPS5_ULT_OK) atomic_fetch_add(&g_errors, 1);
    return rc;
}

static void ult_copy_name(char dst[32], const char *name) {
    dst[0] = 0;
    if (name) {
        strncpy(dst, name, 31);
        dst[31] = 0;
    }
}

static const char *kind_name(int kind) { return kind == ULT_RUNTIME ? "runtime" : kind == ULT_POOL ? "pool" : "mutex"; }

// ---- work-area sizes

uint64_t nps5_ult_runtime_work_area_size(uint32_t max_ulthreads, uint32_t worker_threads) {
    uint64_t u = max_ulthreads, w = worker_threads;
    uint64_t thread_nodes = 32u * (2u * u + 4u);
    uint64_t thread_area = (thread_nodes + 4u * u + 7u) & ~7ull;
    uint64_t scheduler = 32u * (2u * w + 4u) + 32u * (2u * (u + w) + 4u);
    return thread_area + scheduler + 512u * w + 8u * (u + u + w);
}

uint64_t nps5_ult_wqpool_work_area_size(uint32_t num_threads, uint32_t num_sync_objects) {
    uint32_t nodes = num_sync_objects + 2u * num_threads + 2u; // 32-bit sum, as the module computes it
    return 32ull * nodes;
}

// ---- runtimes and pools (records only: no ulthread is ever run)

static int32_t ult_record_create(int kind, uint64_t obj, const char *name, uint32_t n1, uint32_t n2,
                                 uint64_t work_area) {
    if (!obj || !work_area) return ult_err(NPS5_ULT_ERROR_NULL);
    if ((obj | work_area) & 7u) return ult_err(NPS5_ULT_ERROR_ALIGNMENT);
    if (n1 == 0 || n2 == 0) return ult_err(NPS5_ULT_ERROR_INVALID); // assumed: a runtime/pool for nobody
    UltObj *o = calloc(1, sizeof *o);
    if (!o) return ult_err(NPS5_ULT_ERROR_STATE);
    o->key = obj;
    o->n1 = n1;
    o->n2 = n2;
    o->work_area = work_area;
    o->alive = true;
    ult_copy_name(o->name, name);
    pthread_mutex_lock(&g_mu);
    UltObj *old = ult_find(kind, obj);
    bool replaced = old != NULL;
    if (old) { // the guest re-created at the same address without a Destroy: the new record replaces it
        ult_unlink(kind, old);
        free(old);
    }
    ult_insert(kind, o);
    pthread_mutex_unlock(&g_mu);
    fprintf(stderr, "[nps5-ult] %s create '%s' obj=0x%llx %u/%u work=0x%llx%s\n", kind_name(kind), o->name,
            (unsigned long long)obj, n1, n2, (unsigned long long)work_area,
            replaced ? " (replaces a stale record)" : "");
    return NPS5_ULT_OK;
}

static int32_t ult_record_destroy(int kind, uint64_t obj) {
    if (!obj) return ult_err(NPS5_ULT_ERROR_NULL);
    pthread_mutex_lock(&g_mu);
    UltObj *o = ult_find(kind, obj);
    if (!o) {
        pthread_mutex_unlock(&g_mu);
        return ult_err(NPS5_ULT_ERROR_STATE);
    }
    if (kind == ULT_POOL) {
        // A pool still in use by a waiting thread refuses (a bound but idle mutex does not hold it).
        for (unsigned b = 0; b < ULT_BUCKETS; b++) {
            for (UltObj *m = g_tab[ULT_MUTEX][b]; m; m = m->next) {
                if (m->pool != obj) continue;
                pthread_mutex_lock(&m->mu);
                uint32_t w = m->waiters;
                pthread_mutex_unlock(&m->mu);
                if (w) {
                    pthread_mutex_unlock(&g_mu);
                    return ult_err(NPS5_ULT_ERROR_STATE);
                }
            }
        }
    }
    ult_unlink(kind, o);
    pthread_mutex_unlock(&g_mu);
    fprintf(stderr, "[nps5-ult] %s destroy '%s' obj=0x%llx\n", kind_name(kind), o->name, (unsigned long long)obj);
    free(o);
    return NPS5_ULT_OK;
}

int32_t nps5_ult_runtime_create(uint64_t obj, const char *name, uint32_t max_ulthreads, uint32_t worker_threads,
                                uint64_t work_area) {
    return ult_record_create(ULT_RUNTIME, obj, name, max_ulthreads, worker_threads, work_area);
}
int32_t nps5_ult_runtime_destroy(uint64_t obj) { return ult_record_destroy(ULT_RUNTIME, obj); }
int32_t nps5_ult_wqpool_create(uint64_t obj, const char *name, uint32_t num_threads, uint32_t num_sync_objects,
                               uint64_t work_area) {
    return ult_record_create(ULT_POOL, obj, name, num_threads, num_sync_objects, work_area);
}
int32_t nps5_ult_wqpool_destroy(uint64_t obj) { return ult_record_destroy(ULT_POOL, obj); }

// ---- mutexes

int32_t nps5_ult_mutex_create(uint64_t obj, const char *name, uint64_t pool, uint32_t attribute) {
    if (!obj || !pool) return ult_err(NPS5_ULT_ERROR_NULL);
    if ((obj | pool) & 7u) return ult_err(NPS5_ULT_ERROR_ALIGNMENT);
    UltObj *m = calloc(1, sizeof *m);
    if (!m) return ult_err(NPS5_ULT_ERROR_STATE);
    m->key = obj;
    m->pool = pool;
    m->recursive = (attribute & NPS5_ULT_MUTEX_ATTR_RECURSIVE) != 0;
    m->alive = true;
    ult_copy_name(m->name, name);
    pthread_mutex_init(&m->mu, NULL);
    pthread_cond_init(&m->cv, NULL);
    pthread_mutex_lock(&g_mu);
    if (!ult_find(ULT_POOL, pool)) {
        pthread_mutex_unlock(&g_mu);
        ult_free_mutex(m);
        return ult_err(NPS5_ULT_ERROR_INVALID);
    }
    UltObj *old = ult_find(ULT_MUTEX, obj);
    bool replaced = false;
    if (old) {
        // Created again at the same address without a Destroy (the guest reused the memory): an idle
        // record is replaced, a held or waited-on one refuses (assumed: the module would corrupt it).
        pthread_mutex_lock(&old->mu);
        bool busy = old->owned || old->waiters;
        if (!busy) old->alive = false;
        pthread_mutex_unlock(&old->mu);
        if (busy) {
            pthread_mutex_unlock(&g_mu);
            ult_free_mutex(m);
            return ult_err(NPS5_ULT_ERROR_STATE);
        }
        ult_unlink(ULT_MUTEX, old);
        if (old->refs == 0) ult_free_mutex(old);
        replaced = true;
    }
    ult_insert(ULT_MUTEX, m);
    pthread_mutex_unlock(&g_mu);
    fprintf(stderr, "[nps5-ult] mutex create '%s' obj=0x%llx pool=0x%llx%s%s\n", m->name, (unsigned long long)obj,
            (unsigned long long)pool, m->recursive ? " recursive" : "", replaced ? " (replaces a stale record)" : "");
    return NPS5_ULT_OK;
}

int32_t nps5_ult_mutex_destroy(uint64_t obj) {
    if (!obj) return ult_err(NPS5_ULT_ERROR_NULL);
    pthread_mutex_lock(&g_mu);
    UltObj *m = ult_find(ULT_MUTEX, obj);
    if (!m) {
        pthread_mutex_unlock(&g_mu);
        return ult_err(NPS5_ULT_ERROR_STATE);
    }
    pthread_mutex_lock(&m->mu);
    bool busy = m->owned || m->waiters;
    if (!busy) m->alive = false;
    pthread_mutex_unlock(&m->mu);
    if (busy) { // assumed (AnyPS5 answers the same): a held or waited-on mutex is not destroyed
        pthread_mutex_unlock(&g_mu);
        return ult_err(NPS5_ULT_ERROR_STATE);
    }
    ult_unlink(ULT_MUTEX, m);
    char name[32];
    memcpy(name, m->name, sizeof name);
    if (m->refs == 0) ult_free_mutex(m); // else the last thread inside frees it
    pthread_mutex_unlock(&g_mu);
    fprintf(stderr, "[nps5-ult] mutex destroy '%s' obj=0x%llx\n", name, (unsigned long long)obj);
    return NPS5_ULT_OK;
}

// Takes a reference on the live mutex at obj (NULL + *rc when there is none).
static UltObj *ult_mutex_get(uint64_t obj, int32_t *rc) {
    if (!obj) {
        *rc = NPS5_ULT_ERROR_NULL;
        return NULL;
    }
    pthread_mutex_lock(&g_mu);
    UltObj *m = ult_find(ULT_MUTEX, obj);
    if (m) m->refs++;
    pthread_mutex_unlock(&g_mu);
    if (!m) *rc = NPS5_ULT_ERROR_STATE;
    return m;
}

static void ult_mutex_put(UltObj *m) {
    pthread_mutex_lock(&g_mu);
    bool last = --m->refs == 0 && !m->alive;
    pthread_mutex_unlock(&g_mu);
    if (last) ult_free_mutex(m);
}

static void ult_log_lock(const UltObj *m, const char *what, int32_t rc, uint64_t n, bool waited) {
    if (n <= 16 || (n & (n - 1)) == 0)
        fprintf(stderr, "[nps5-ult] %s '%s' obj=0x%llx -> 0x%x (#%llu%s; locks %llu, contended %llu, unlocks %llu)\n",
                what, m->name, (unsigned long long)m->key, (unsigned)rc, (unsigned long long)n,
                waited ? ", waited" : "", (unsigned long long)atomic_load(&g_locks),
                (unsigned long long)atomic_load(&g_contended), (unsigned long long)atomic_load(&g_unlocks));
}

static int32_t ult_mutex_acquire(uint64_t obj, bool block) {
    int32_t rc = NPS5_ULT_OK;
    UltObj *m = ult_mutex_get(obj, &rc);
    if (!m) return ult_err(rc);
    pthread_t self = pthread_self();
    bool waited = false;
    pthread_mutex_lock(&m->mu);
    if (!m->alive) {
        rc = NPS5_ULT_ERROR_STATE;
    } else if (m->owned && pthread_equal(m->owner, self)) {
        if (!m->recursive)
            rc = NPS5_ULT_ERROR_STATE; // assumed: an error instead of a self-deadlock
        else if (m->count == UINT32_MAX)
            rc = NPS5_ULT_ERROR_RANGE;
        else
            m->count++;
    } else if (m->owned && !block) {
        rc = NPS5_ULT_ERROR_BUSY;
    } else {
        if (m->owned) {
            waited = true;
            m->waiters++;
            while (m->owned && m->alive)
                pthread_cond_wait(&m->cv, &m->mu);
            m->waiters--;
        }
        if (!m->alive) {
            rc = NPS5_ULT_ERROR_STATE;
        } else {
            m->owned = true;
            m->owner = self;
            m->count = 1;
        }
    }
    pthread_mutex_unlock(&m->mu);
    uint64_t n;
    if (rc == NPS5_ULT_OK) {
        if (waited) atomic_fetch_add(&g_contended, 1);
        n = atomic_fetch_add(&g_locks, 1) + 1;
    } else {
        n = atomic_fetch_add(&g_errors, 1) + 1; // a TryLock loop on a held mutex logs at powers of two only
    }
    ult_log_lock(m, block ? "lock" : "trylock", rc, n, waited);
    ult_mutex_put(m);
    return rc;
}

int32_t nps5_ult_mutex_lock(uint64_t obj) { return ult_mutex_acquire(obj, true); }
int32_t nps5_ult_mutex_trylock(uint64_t obj) { return ult_mutex_acquire(obj, false); }

int32_t nps5_ult_mutex_unlock(uint64_t obj) {
    int32_t rc = NPS5_ULT_OK;
    UltObj *m = ult_mutex_get(obj, &rc);
    if (!m) return ult_err(rc);
    pthread_mutex_lock(&m->mu);
    if (!m->alive) {
        rc = NPS5_ULT_ERROR_STATE;
    } else if (!m->owned || !pthread_equal(m->owner, pthread_self())) {
        rc = NPS5_ULT_ERROR_PERMISSION;
    } else if (--m->count == 0) {
        m->owned = false;
        pthread_cond_signal(&m->cv);
    }
    pthread_mutex_unlock(&m->mu);
    uint64_t n = rc == NPS5_ULT_OK ? atomic_fetch_add(&g_unlocks, 1) + 1 : atomic_fetch_add(&g_errors, 1) + 1;
    ult_log_lock(m, "unlock", rc, n, false);
    ult_mutex_put(m);
    return rc;
}

// ---- switch, stats, test hooks

int nps5_ult_enabled(void) {
    int v = g_enabled;
    if (v < 0) {
        const char *e = getenv("NPS5_ULT");
        if (e && e[0] == '1')
            v = 1;
        else if (e && e[0] == '0')
            v = 0;
        else {
            const char *r0 = getenv("NPS5_UNRESOLVED_RET0");
            v = (r0 && r0[0] == '1') ? 0 : 1;
        }
        g_enabled = v;
    }
    return v;
}

void nps5_ult_stats(Nps5UltStats *out) {
    out->runtimes = atomic_load(&g_live[ULT_RUNTIME]);
    out->pools = atomic_load(&g_live[ULT_POOL]);
    out->mutexes = atomic_load(&g_live[ULT_MUTEX]);
    out->locks = atomic_load(&g_locks);
    out->contended = atomic_load(&g_contended);
    out->unlocks = atomic_load(&g_unlocks);
    out->errors = atomic_load(&g_errors);
}

void nps5_ult_reset_for_test(void) {
    pthread_mutex_lock(&g_mu);
    for (int k = 0; k < ULT_KINDS; k++) {
        for (unsigned b = 0; b < ULT_BUCKETS; b++) {
            UltObj *o = g_tab[k][b];
            while (o) {
                UltObj *next = o->next;
                if (k == ULT_MUTEX)
                    ult_free_mutex(o);
                else
                    free(o);
                o = next;
            }
            g_tab[k][b] = NULL;
        }
        atomic_store(&g_live[k], 0);
    }
    pthread_mutex_unlock(&g_mu);
    atomic_store(&g_locks, 0);
    atomic_store(&g_contended, 0);
    atomic_store(&g_unlocks, 0);
    atomic_store(&g_errors, 0);
    g_enabled = -1;
}
