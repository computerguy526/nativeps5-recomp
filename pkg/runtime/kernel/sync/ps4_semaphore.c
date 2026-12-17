#include "ps4_semaphore.h"
#include "ps4_ksem_wake.h"
#include "nps5_syncstat.h"
#include "nps5_usem.h"
#include <sched.h>
#include <stdatomic.h>
#include <stdio.h>
#include <errno.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define MAX_SEMS 1024
#define SEM_MAGIC 0x53454d31 // 'SEM1'

typedef struct {
  uint32_t magic;
  int in_use;
  int value; // mutex + cond mode (the default)
  int nwait; // mutex + cond mode: threads inside the cond wait (a destroy waits for them to leave)
  pthread_mutex_t mutex;
  pthread_cond_t cond;
  nps5_usem u; // NPS5_SYNC_USEM=1: the units live here, the mutex and cond are not used
} RecompInternalSem;

static RecompInternalSem g_sem_table[MAX_SEMS];
static pthread_mutex_t g_sem_table_lock = PTHREAD_MUTEX_INITIALIZER;

// ---- how a POSIX-style guest semaphore (sem_*, scePthreadSem*) waits and wakes ----
// NPS5_SYNC_USEM=1 (default off): wait-on-address semaphore (core/nps5_usem.h) instead of mutex + condition variable.
// NPS5_SEM_SPIN_US=<n> (default 0): a wait that finds no unit polls for up to n us before it sleeps (both modes).
// Both are read once, before the first semaphore is created.
static int g_isem_usem = -1;
static uint64_t g_isem_spin_ns;
static nps5_usem_stats g_isem_ust;
static pthread_once_t g_isem_once = PTHREAD_ONCE_INIT;
static void isem_cfg_init(void) {
    const char *e = getenv("NPS5_SEM_SPIN_US");
    g_isem_spin_ns = e && atoi(e) > 0 ? (uint64_t)atoi(e) * 1000ull : 0;
    e = getenv("NPS5_SYNC_USEM");
    g_isem_usem = e && atoi(e) > 0;
    if (g_isem_usem || g_isem_spin_ns)
        fprintf(stderr, "[sema] guest semaphores: %s, spin before sleep %llu us (NPS5_SYNC_USEM, NPS5_SEM_SPIN_US)\n",
                g_isem_usem ? "wait-on-address" : "mutex + cond", (unsigned long long)(g_isem_spin_ns / 1000));
}
static inline void isem_cfg(void) {
    if (__builtin_expect(g_isem_usem < 0, 0)) pthread_once(&g_isem_once, isem_cfg_init);
}
// For tests: re-read the environment. Only while no semaphore is in use.
void ps4_isem_reload_config(void) { isem_cfg_init(); }
void ps4_isem_usem_stats(uint64_t out[3]) {
    out[0] = atomic_load(&g_isem_ust.sleeps);
    out[1] = atomic_load(&g_isem_ust.wakes_sent);
    out[2] = atomic_load(&g_isem_ust.spins_won);
}

enum { ISEM_OK = 0, ISEM_TIMEOUT = 1, ISEM_DEAD = 2 };

// NPS5_THREAD_PRIO: a priority another thread gave this one is applied by the thread itself, here (the hook is set by
// ps4_threading.c only when the switch is on).
static inline void sem_prio_poll(void) {
    if (__builtin_expect(g_nps5_wait_poll != NULL, 0)) g_nps5_wait_poll();
}

static void isem_setup(RecompInternalSem *s, unsigned value) {
    isem_cfg();
    s->magic = SEM_MAGIC;
    s->value = (int)value;
    s->nwait = 0;
    nps5_usem_init(&s->u, value);
    pthread_mutex_init(&s->mutex, NULL);
    pthread_cond_init(&s->cond, NULL);
}

// Wakes every waiter with ISEM_DEAD; the slot can be reused once they are gone.
static void isem_kill(RecompInternalSem *s) {
    // A destroy with threads still waiting: they are woken and return an error, and the host objects (and the slot) are
    // released only after the last of them has left the wait. Destroying a mutex or cond under a sleeper is undefined.
    if (g_isem_usem) {
        s->magic = 0;
        nps5_usem_destroy(&s->u);
        while (atomic_load(&s->u.waiters) != 0)
            sched_yield();
    } else {
        pthread_mutex_lock(&s->mutex);
        s->magic = 0;
        pthread_cond_broadcast(&s->cond);
        while (s->nwait > 0)
            pthread_cond_wait(&s->cond, &s->mutex);
        pthread_mutex_unlock(&s->mutex);
    }
    pthread_mutex_destroy(&s->mutex);
    pthread_cond_destroy(&s->cond);
}

static int isem_value(RecompInternalSem *s) {
    if (g_isem_usem) return (int)nps5_usem_value(&s->u);
    pthread_mutex_lock(&s->mutex);
    int v = s->value;
    pthread_mutex_unlock(&s->mutex);
    return v;
}

static int isem_try(RecompInternalSem *s) { // 1 = took a unit
    if (g_isem_usem) return nps5_usem_try(&s->u) > 0;
    int ok = 0;
    pthread_mutex_lock(&s->mutex);
    if (s->value > 0) {
        s->value--;
        ok = 1;
    }
    pthread_mutex_unlock(&s->mutex);
    return ok;
}

static void isem_post(RecompInternalSem *s) {
    if (g_isem_usem) {
        nps5_usem_post(&s->u, &g_isem_ust);
        return;
    }
    pthread_mutex_lock(&s->mutex);
    __atomic_store_n(&s->value, s->value + 1, __ATOMIC_RELAXED);
    pthread_cond_signal(&s->cond);
    pthread_mutex_unlock(&s->mutex);
}

// timeout_ns: UINT64_MAX = no limit. A unit that is there is taken before the timeout is looked at; a post that races
// the timeout wins. *slept: the thread had to sleep.
static int isem_wait(RecompInternalSem *s, uint64_t timeout_ns, int *slept) {
    sem_prio_poll();
    if (g_isem_usem) {
        int r = nps5_usem_wait(&s->u, timeout_ns, g_isem_spin_ns, &g_isem_ust, slept);
        return r == NPS5_USEM_OK ? ISEM_OK : r == NPS5_USEM_TIMEOUT ? ISEM_TIMEOUT : ISEM_DEAD;
    }
    if (g_isem_spin_ns && __atomic_load_n(&s->value, __ATOMIC_RELAXED) <= 0 && timeout_ns) {
        const uint64_t t0 = nps5_usem_now(), lim = g_isem_spin_ns < timeout_ns ? g_isem_spin_ns : timeout_ns;
        for (unsigned i = 0;; i++) {
            nps5_usem_relax();
            if (__atomic_load_n(&s->value, __ATOMIC_RELAXED) > 0 || s->magic != SEM_MAGIC) break;
            if ((i & 15u) == 15u && nps5_usem_now() - t0 >= lim) break;
        }
    }
    pthread_mutex_lock(&s->mutex);
    struct timespec deadline = {0, 0};
    if (timeout_ns != UINT64_MAX && s->value <= 0) {
        clock_gettime(CLOCK_REALTIME, &deadline);
        deadline.tv_sec += (time_t)(timeout_ns / 1000000000ull);
        deadline.tv_nsec += (long)(timeout_ns % 1000000000ull);
        if (deadline.tv_nsec >= 1000000000L) {
            deadline.tv_sec += 1;
            deadline.tv_nsec -= 1000000000L;
        }
    }
    s->nwait++;
    while (s->value <= 0 && s->magic == SEM_MAGIC) {
        *slept = 1;
        if (timeout_ns == UINT64_MAX) {
            pthread_cond_wait(&s->cond, &s->mutex);
        } else if (timeout_ns == 0 || pthread_cond_timedwait(&s->cond, &s->mutex, &deadline) != 0) {
            break; // ETIMEDOUT, or an error that would otherwise spin (EINVAL): report a timeout
        }
    }
    s->nwait--;
    int r;
    if (s->magic != SEM_MAGIC) {
        if (s->nwait == 0) pthread_cond_broadcast(&s->cond); // the destroyer waits for the last waiter
        r = ISEM_DEAD;
    } else if (s->value > 0) {
        __atomic_store_n(&s->value, s->value - 1, __ATOMIC_RELAXED);
        r = ISEM_OK;
    } else {
        r = ISEM_TIMEOUT;
    }
    pthread_mutex_unlock(&s->mutex);
    return r;
}

static int alloc_sem_slot(void) {
  pthread_mutex_lock(&g_sem_table_lock);
  for (int i = 1; i < MAX_SEMS; i++) {
    if (!g_sem_table[i].in_use) {
      g_sem_table[i].in_use = 1;
      pthread_mutex_unlock(&g_sem_table_lock);
      return i;
    }
  }
  pthread_mutex_unlock(&g_sem_table_lock);
  return -1;
}

static RecompInternalSem *get_sem(uint32_t id) {
  if (id == 0 || id >= MAX_SEMS) {
    return NULL;
  }
  RecompInternalSem *s = &g_sem_table[id];
  if (!s->in_use || s->magic != SEM_MAGIC) {
    return NULL;
  }
  return s;
}

static void free_sem_slot(RecompInternalSem *s) {
    pthread_mutex_lock(&g_sem_table_lock);
    s->in_use = 0;
    pthread_mutex_unlock(&g_sem_table_lock);
}

// Host-side entry points (tests; the shims below are thin wrappers). Slot ids as stored in the guest sem_t.
int ps4_isem_create(unsigned value) {
    int slot = alloc_sem_slot();
    if (slot > 0) isem_setup(&g_sem_table[slot], value);
    return slot;
}
int ps4_isem_destroy(int id) {
    RecompInternalSem *s = get_sem((uint32_t)id);
    if (!s) return -1;
    isem_kill(s);
    free_sem_slot(s);
    return 0;
}
int ps4_isem_wait(int id, uint64_t timeout_ns) {
    RecompInternalSem *s = get_sem((uint32_t)id);
    int slept = 0;
    return s ? isem_wait(s, timeout_ns, &slept) : -1;
}
int ps4_isem_post(int id) {
    RecompInternalSem *s = get_sem((uint32_t)id);
    if (!s) return -1;
    isem_post(s);
    return 0;
}
int ps4_isem_getvalue(int id) {
    RecompInternalSem *s = get_sem((uint32_t)id);
    return s ? isem_value(s) : -1;
}

// sem_init(sem_t *sem, int pshared, unsigned int value)
void shim_sem_init(GuestContext *ctx) {
  uint64_t sem_addr = ctx->rdi;
  int pshared = (int)ctx->rsi;
  unsigned int value = (unsigned int)ctx->rdx;
  (void)pshared;

  if (!sem_addr) {
    set_guest_errno(ctx, EFAULT);
    ctx->rax = (uint64_t)-1;
    SHIM_RETURN();
  }

  int slot = alloc_sem_slot();
  if (slot < 0) {
    set_guest_errno(ctx, ENOSPC);
    ctx->rax = (uint64_t)-1;
    SHIM_RETURN();
  }
  isem_setup(&g_sem_table[slot], value);

  // Store slot id in guest sem_t (both 32-bit and 64-bit safe)
  *(uint64_t *)(ctx->mem_base + sem_addr) = (uint64_t)slot;

  ctx->rax = 0;
  SHIM_RETURN();
}

// sem_destroy(sem_t *sem)
void shim_sem_destroy(GuestContext *ctx) {
  uint64_t sem_addr = ctx->rdi;
  if (!sem_addr) {
    set_guest_errno(ctx, EFAULT);
    ctx->rax = (uint64_t)-1;
    SHIM_RETURN();
  }

  uint32_t id = *(uint32_t *)(ctx->mem_base + sem_addr);
  RecompInternalSem *s = get_sem(id);
  if (!s) {
    set_guest_errno(ctx, EINVAL);
    ctx->rax = (uint64_t)-1;
    SHIM_RETURN();
  }

  isem_kill(s);
  free_sem_slot(s);

  ctx->rax = 0;
  SHIM_RETURN();
}

// sem_wait(sem_t *sem)
void shim_sem_wait(GuestContext *ctx) {
  uint64_t sem_addr = ctx->rdi;
  if (!sem_addr) {
    set_guest_errno(ctx, EFAULT);
    ctx->rax = (uint64_t)-1;
    SHIM_RETURN();
  }

  uint32_t id = *(uint32_t *)(ctx->mem_base + sem_addr);
  RecompInternalSem *s = get_sem(id);
  if (!s) {
    set_guest_errno(ctx, EINVAL);
    ctx->rax = (uint64_t)-1;
    SHIM_RETURN();
  }

  int slept = 0;
  NPS5_SS_BEGIN(ss);
  int r = isem_wait(s, UINT64_MAX, &slept);
  NPS5_SS_END(ss, NPS5_SS_SEM_WAIT, slept);
  if (r != ISEM_OK) { // destroyed while waiting
      set_guest_errno(ctx, EINVAL);
      ctx->rax = (uint64_t)-1;
      SHIM_RETURN();
  }

  ctx->rax = 0;
  SHIM_RETURN();
}

// int sem_timedwait(sem_t *sem, const struct timespec *abs_timeout)
//
// Order of checks as in libkernel (see shadPS4 libraries/kernel/threads/semaphore.cpp,
// posix_sem_timedwait / PthreadSemWait): a NULL or unknown semaphore fails with EINVAL; a
// token that is available is taken before the timeout is looked at, so a bad timespec does not
// fail a wait that would succeed; then tv_nsec outside [0, 1e9) fails with EINVAL; otherwise
// the thread sleeps until the absolute CLOCK_REALTIME deadline and a miss returns -1 with
// errno ETIMEDOUT (FreeBSD value 60, same as the host). A NULL abs_timeout waits without
// limit, like sem_wait. A deadline more than 30 years away is treated the same way, which
// keeps far-future values from overflowing the host's timed wait.
void shim_sem_timedwait(GuestContext *ctx) {
  uint64_t sem_addr = ctx->rdi;
  uint64_t ts_addr = ctx->rsi;
  RecompInternalSem *s = NULL;
  if (sem_addr) {
    s = get_sem(*(uint32_t *)(ctx->mem_base + sem_addr));
  }
  if (!s) {
    set_guest_errno(ctx, EINVAL);
    ctx->rax = (uint64_t)-1;
    SHIM_RETURN();
  }

  if (isem_try(s)) {
      ctx->rax = 0;
      SHIM_RETURN();
  }

  uint64_t timeout_ns = UINT64_MAX;
  if (ts_addr) {
    const int64_t *ts = (const int64_t *)(ctx->mem_base + ts_addr);
    int64_t sec = ts[0], nsec = ts[1];
    if (nsec < 0 || nsec >= 1000000000LL) {
        set_guest_errno(ctx, EINVAL);
        ctx->rax = (uint64_t)-1;
        SHIM_RETURN();
    }
    struct timespec now;
    clock_gettime(CLOCK_REALTIME, &now);
    if (sec < (int64_t)now.tv_sec + 30LL * 365 * 86400) {
        const int64_t d = (sec - (int64_t)now.tv_sec) * 1000000000LL + (nsec - (int64_t)now.tv_nsec);
        timeout_ns = d > 0 ? (uint64_t)d : 0;
    }
  }

  int slept = 0;
  NPS5_SS_BEGIN(ss);
  int r = isem_wait(s, timeout_ns, &slept);
  NPS5_SS_END(ss, NPS5_SS_SEM_WAIT, slept);
  if (r == ISEM_OK) {
      ctx->rax = 0;
      SHIM_RETURN();
  }
  set_guest_errno(ctx, r == ISEM_DEAD ? EINVAL : ETIMEDOUT);
  ctx->rax = (uint64_t)-1;
  SHIM_RETURN();
}

// sem_trywait(sem_t *sem)
void shim_sem_trywait(GuestContext *ctx) {
  uint64_t sem_addr = ctx->rdi;
  if (!sem_addr) {
    set_guest_errno(ctx, EFAULT);
    ctx->rax = (uint64_t)-1;
    SHIM_RETURN();
  }

  uint32_t id = *(uint32_t *)(ctx->mem_base + sem_addr);
  RecompInternalSem *s = get_sem(id);
  if (!s) {
    set_guest_errno(ctx, EINVAL);
    ctx->rax = (uint64_t)-1;
    SHIM_RETURN();
  }

  if (isem_try(s)) {
      ctx->rax = 0;
  } else {
      set_guest_errno(ctx, EAGAIN);
      ctx->rax = (uint64_t)-1;
  }
  SHIM_RETURN();
}

// sem_post(sem_t *sem)
void shim_sem_post(GuestContext *ctx) {
  uint64_t sem_addr = ctx->rdi;
  if (!sem_addr) {
    set_guest_errno(ctx, EFAULT);
    ctx->rax = (uint64_t)-1;
    SHIM_RETURN();
  }

  uint32_t id = *(uint32_t *)(ctx->mem_base + sem_addr);
  RecompInternalSem *s = get_sem(id);
  if (!s) {
    set_guest_errno(ctx, EINVAL);
    ctx->rax = (uint64_t)-1;
    SHIM_RETURN();
  }

  NPS5_SS_BEGIN(ss);
  isem_post(s);
  NPS5_SS_END(ss, NPS5_SS_SEM_POST, 0);

  ctx->rax = 0;
  SHIM_RETURN();
}

// sem_getvalue(sem_t *sem, int *sval)
void shim_sem_getvalue(GuestContext *ctx) {
  uint64_t sem_addr = ctx->rdi;
  uint64_t sval_addr = ctx->rsi;
  if (!sem_addr || !sval_addr) {
    set_guest_errno(ctx, EFAULT);
    ctx->rax = (uint64_t)-1;
    SHIM_RETURN();
  }

  uint32_t id = *(uint32_t *)(ctx->mem_base + sem_addr);
  RecompInternalSem *s = get_sem(id);
  if (!s) {
    set_guest_errno(ctx, EINVAL);
    ctx->rax = (uint64_t)-1;
    SHIM_RETURN();
  }

  *(int *)(ctx->mem_base + sval_addr) = isem_value(s);
  ctx->rax = 0;
  SHIM_RETURN();
}

// scePthread semaphore implementations
void shim_scePthreadSemInit(GuestContext *ctx) {
  uint64_t sem_addr = ctx->rdi;
  int flag = (int)ctx->rsi;
  unsigned int value = (unsigned int)ctx->rdx;

  if (flag != 0) {
    ctx->rax = 0x80020016; // ORBIS_KERNEL_ERROR_EINVAL
    SHIM_RETURN();
  }
  if (!sem_addr) {
    ctx->rax = 0x8002000e; // ORBIS_KERNEL_ERROR_EFAULT
    SHIM_RETURN();
  }

  int slot = alloc_sem_slot();
  if (slot < 0) {
    ctx->rax = 0x8002001c; // ORBIS_KERNEL_ERROR_ENOSPC
    SHIM_RETURN();
  }
  isem_setup(&g_sem_table[slot], value);

  *(uint64_t *)(ctx->mem_base + sem_addr) = (uint64_t)slot;
  ctx->rax = 0;
  SHIM_RETURN();
}

void shim_scePthreadSemDestroy(GuestContext *ctx) {
  uint64_t sem_addr = ctx->rdi;
  if (!sem_addr) {
    ctx->rax = 0x8002000e; // ORBIS_KERNEL_ERROR_EFAULT
    SHIM_RETURN();
  }

  uint32_t id = *(uint32_t *)(ctx->mem_base + sem_addr);
  RecompInternalSem *s = get_sem(id);
  if (!s) {
    ctx->rax = 0x80020016; // ORBIS_KERNEL_ERROR_EINVAL
    SHIM_RETURN();
  }

  isem_kill(s);
  free_sem_slot(s);

  ctx->rax = 0;
  SHIM_RETURN();
}

void shim_scePthreadSemWait(GuestContext *ctx) {
  uint64_t sem_addr = ctx->rdi;
  if (!sem_addr) {
    ctx->rax = 0x8002000e; // ORBIS_KERNEL_ERROR_EFAULT
    SHIM_RETURN();
  }

  uint32_t id = *(uint32_t *)(ctx->mem_base + sem_addr);
  RecompInternalSem *s = get_sem(id);
  if (!s) {
    ctx->rax = 0x80020016; // ORBIS_KERNEL_ERROR_EINVAL
    SHIM_RETURN();
  }

  int slept = 0;
  NPS5_SS_BEGIN(ss);
  int r = isem_wait(s, UINT64_MAX, &slept);
  NPS5_SS_END(ss, NPS5_SS_SEM_WAIT, slept);
  ctx->rax = r == ISEM_OK ? 0 : 0x80020016; // ORBIS_KERNEL_ERROR_EINVAL: destroyed while waiting
  SHIM_RETURN();
}

void shim_scePthreadSemTrywait(GuestContext *ctx) {
  uint64_t sem_addr = ctx->rdi;
  if (!sem_addr) {
    ctx->rax = 0x8002000e; // ORBIS_KERNEL_ERROR_EFAULT
    SHIM_RETURN();
  }

  uint32_t id = *(uint32_t *)(ctx->mem_base + sem_addr);
  RecompInternalSem *s = get_sem(id);
  if (!s) {
    ctx->rax = 0x80020016; // ORBIS_KERNEL_ERROR_EINVAL
    SHIM_RETURN();
  }

  ctx->rax = isem_try(s) ? 0 : 0x80020023; // ORBIS_KERNEL_ERROR_EAGAIN
  SHIM_RETURN();
}

void shim_scePthreadSemTimedwait(GuestContext *ctx) {
  uint64_t sem_addr = ctx->rdi;
  uint32_t usec = (uint32_t)ctx->rsi;
  if (!sem_addr) {
    ctx->rax = 0x8002000e; // ORBIS_KERNEL_ERROR_EFAULT
    SHIM_RETURN();
  }

  uint32_t id = *(uint32_t *)(ctx->mem_base + sem_addr);
  RecompInternalSem *s = get_sem(id);
  if (!s) {
    ctx->rax = 0x80020016; // ORBIS_KERNEL_ERROR_EINVAL
    SHIM_RETURN();
  }

  int slept = 0;
  NPS5_SS_BEGIN(ss);
  int r = isem_wait(s, (uint64_t)usec * 1000ull, &slept);
  NPS5_SS_END(ss, NPS5_SS_SEM_WAIT, slept);
  ctx->rax = r == ISEM_OK ? 0 : r == ISEM_TIMEOUT ? 0x8002003c /* ETIMEDOUT */ : 0x80020016 /* EINVAL */;
  SHIM_RETURN();
}

void shim_scePthreadSemPost(GuestContext *ctx) {
  uint64_t sem_addr = ctx->rdi;
  if (!sem_addr) {
    ctx->rax = 0x8002000e; // ORBIS_KERNEL_ERROR_EFAULT
    SHIM_RETURN();
  }

  uint32_t id = *(uint32_t *)(ctx->mem_base + sem_addr);
  RecompInternalSem *s = get_sem(id);
  if (!s) {
    ctx->rax = 0x80020016; // ORBIS_KERNEL_ERROR_EINVAL
    SHIM_RETURN();
  }

  NPS5_SS_BEGIN(ss);
  isem_post(s);
  NPS5_SS_END(ss, NPS5_SS_SEM_POST, 0);

  ctx->rax = 0;
  SHIM_RETURN();
}

void shim_scePthreadSemGetvalue(GuestContext *ctx) {
  uint64_t sem_addr = ctx->rdi;
  uint64_t sval_addr = ctx->rsi;
  if (!sem_addr || !sval_addr) {
    ctx->rax = 0x8002000e; // ORBIS_KERNEL_ERROR_EFAULT
    SHIM_RETURN();
  }

  uint32_t id = *(uint32_t *)(ctx->mem_base + sem_addr);
  RecompInternalSem *s = get_sem(id);
  if (!s) {
    ctx->rax = 0x80020016; // ORBIS_KERNEL_ERROR_EINVAL
    SHIM_RETURN();
  }

  *(int *)(ctx->mem_base + sval_addr) = isem_value(s);
  ctx->rax = 0;
  SHIM_RETURN();
}

// Orbis Kernel Semaphore implementations
#define MAX_KSEMS 1024
#define KSEM_MAGIC 0x4b53454d // 'KSEM'

typedef struct {
  uint32_t magic;
  int in_use;
  char name[32];
  int32_t current_count;
  int32_t init_count;
  int32_t max_count;
  uint32_t attr;
  int num_waiters;
  int big_waiters; // waiters with needCount > 1 (NPS5_SEMA_WAKE: such a waiter makes a signal wake every waiter)
  uint32_t cancel_gen;
  pthread_mutex_t mutex;
  pthread_cond_t cond;
  // NPS5_SEMA_STATS=1 (updated under `mutex`, read racily by the report): signals, waits that had to sleep, returns
  // from the host cond wait, returns that found too few units and slept again (futile), most waiters at once.
  uint64_t st_signals, st_sleeps, st_wakes, st_futile;
  int st_max_waiters;
} RecompKernelSema;

// ---- NPS5_SEMA_WAKE / NPS5_SEMA_STATS (ps4_ksem_wake.h) ----
// NPS5_SEMA_STATS=1: every 10 s and at exit one "[sema]" line per kernel semaphore with sleeping waits (the 8 with the
// most host wake-ups): signals, sleeps, wakes, futile wakes, most waiters at once. Off: nothing is counted.
static int g_ksem_targeted = -1, g_ksem_stats = -1;
static pthread_once_t g_ksem_once = PTHREAD_ONCE_INIT;
static _Atomic uint64_t g_ksem_next_report;
static void ksem_report(void);
static void ksem_cfg_init(void) {
    const char *e = getenv("NPS5_SEMA_WAKE");
    g_ksem_targeted = e && atoi(e) > 0;
    e = getenv("NPS5_SEMA_STATS");
    g_ksem_stats = e && atoi(e) > 0;
    if (g_ksem_stats) {
        fprintf(stderr, "[sema] stats on; kernel semaphore wake = %s (NPS5_SEMA_WAKE)\n",
                g_ksem_targeted ? "targeted" : "broadcast");
        atexit(ksem_report);
    }
}
static inline void ksem_cfg(void) {
    if (__builtin_expect(g_ksem_stats < 0, 0)) pthread_once(&g_ksem_once, ksem_cfg_init);
}
// For tests: re-read the environment (the switches are otherwise read once).
void ps4_ksem_reload_config(void) { ksem_cfg_init(); }

static __thread int t_ksem_slept; // NPS5_SYNC_STATS: the last sceKernelWaitSema of this thread had to sleep
static RecompKernelSema g_ksem_table[MAX_KSEMS];
static pthread_mutex_t g_ksem_table_lock = PTHREAD_MUTEX_INITIALIZER;

static int alloc_ksem_slot(void) {
  pthread_mutex_lock(&g_ksem_table_lock);
  for (int i = 1; i < MAX_KSEMS; i++) {
    if (!g_ksem_table[i].in_use) {
      g_ksem_table[i].in_use = 1;
      pthread_mutex_unlock(&g_ksem_table_lock);
      return i;
    }
  }
  pthread_mutex_unlock(&g_ksem_table_lock);
  return -1;
}

static RecompKernelSema *get_ksem(OrbisKernelSema id) {
  if (id <= 0 || id >= MAX_KSEMS) return NULL;
  RecompKernelSema *s = &g_ksem_table[id];
  if (!s->in_use || s->magic != KSEM_MAGIC) return NULL;
  return s;
}

static void ksem_report(void) {
    int idx[8] = {0};
    uint64_t best[8] = {0};
    for (int i = 1; i < MAX_KSEMS; i++) {
        RecompKernelSema *s = &g_ksem_table[i];
        if (!s->in_use || !s->st_wakes) continue;
        uint64_t w = s->st_wakes;
        for (int k = 0; k < 8; k++)
            if (w > best[k]) {
                for (int j = 7; j > k; j--) {
                    best[j] = best[j - 1];
                    idx[j] = idx[j - 1];
                }
                best[k] = w;
                idx[k] = i;
                break;
            }
    }
    for (int k = 0; k < 8 && best[k]; k++) {
        RecompKernelSema *s = &g_ksem_table[idx[k]];
        fprintf(stderr, "[sema] id=%d name=%s signals=%llu sleeps=%llu wakes=%llu futile=%llu max_waiters=%d\n", idx[k],
                s->name, (unsigned long long)s->st_signals, (unsigned long long)s->st_sleeps,
                (unsigned long long)s->st_wakes, (unsigned long long)s->st_futile, s->st_max_waiters);
    }
}
// NPS5_SEMA_STATS counters of one kernel semaphore (tests): signals, sleeps, wakes, futile. Returns 0, or -1 if unknown.
int ps4_ksem_stats(OrbisKernelSema sem, uint64_t out[4]) {
    RecompKernelSema *s = get_ksem(sem);
    if (!s) return -1;
    pthread_mutex_lock(&s->mutex);
    out[0] = s->st_signals;
    out[1] = s->st_sleeps;
    out[2] = s->st_wakes;
    out[3] = s->st_futile;
    pthread_mutex_unlock(&s->mutex);
    return 0;
}
static void ksem_maybe_report(void) {
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    uint64_t t = (uint64_t)now.tv_sec, nx = atomic_load_explicit(&g_ksem_next_report, memory_order_relaxed);
    if (t >= nx && atomic_compare_exchange_strong(&g_ksem_next_report, &nx, t + 10)) {
        if (nx) ksem_report();
    }
}

int sceKernelCreateSema(OrbisKernelSema *sem, const char *pName, uint32_t attr, int32_t initCount, int32_t maxCount, const void *pOptParam) {
  (void)pOptParam;
  if (!sem || !pName || attr > 2 || initCount < 0 || maxCount <= 0 || initCount > maxCount) {
    return 0x80020016; // ORBIS_KERNEL_ERROR_EINVAL
  }
  int slot = alloc_ksem_slot();
  if (slot < 0) return 0x80020018; // ORBIS_KERNEL_ERROR_ENFILE

  RecompKernelSema *s = &g_ksem_table[slot];
  s->magic = KSEM_MAGIC;
  strncpy(s->name, pName, sizeof(s->name) - 1);
  s->name[sizeof(s->name) - 1] = '\0';
  s->init_count = initCount;
  s->max_count = maxCount;
  s->current_count = initCount;
  s->attr = attr;
  s->num_waiters = 0;
  s->big_waiters = 0;
  s->cancel_gen = 0;
  s->st_signals = s->st_sleeps = s->st_wakes = s->st_futile = 0;
  s->st_max_waiters = 0;
  pthread_mutex_init(&s->mutex, NULL);
  pthread_cond_init(&s->cond, NULL);

  *sem = (OrbisKernelSema)slot;
  return 0;
}

int sceKernelDeleteSema(OrbisKernelSema sem) {
  RecompKernelSema *s = get_ksem(sem);
  if (!s) return 0x80020003; // ORBIS_KERNEL_ERROR_ESRCH

  // Waiters are woken and return ESRCH; the mutex, the cond and the slot are released only after the last of them has
  // left its wait (destroying them under a sleeping thread is undefined: the waiter could hang or fault).
  pthread_mutex_lock(&s->mutex);
  s->magic = 0;
  pthread_cond_broadcast(&s->cond);
  while (s->num_waiters > 0)
      pthread_cond_wait(&s->cond, &s->mutex);
  pthread_mutex_unlock(&s->mutex);

  pthread_mutex_lock(&g_ksem_table_lock);
  pthread_mutex_destroy(&s->mutex);
  pthread_cond_destroy(&s->cond);
  s->in_use = 0;
  pthread_mutex_unlock(&g_ksem_table_lock);
  return 0;
}

int sceKernelSignalSema(OrbisKernelSema sem, int32_t signalCount) {
  if (signalCount <= 0) return 0x80020016; // ORBIS_KERNEL_ERROR_EINVAL
  RecompKernelSema *s = get_ksem(sem);
  if (!s) return 0x80020003; // ORBIS_KERNEL_ERROR_ESRCH

  pthread_mutex_lock(&s->mutex);
  if (s->current_count + signalCount > s->max_count) {
    pthread_mutex_unlock(&s->mutex);
    return 0x80020016; // ORBIS_KERNEL_ERROR_EINVAL
  }
  s->current_count += signalCount;
  ksem_cfg();
  if (g_ksem_stats) s->st_signals++;
  const int n = ps4_ksem_wake_count(g_ksem_targeted, s->num_waiters, s->big_waiters, signalCount);
  if (n < 0) {
      pthread_cond_broadcast(&s->cond);
  } else {
      for (int i = 0; i < n; i++)
          pthread_cond_signal(&s->cond);
  }
  pthread_mutex_unlock(&s->mutex);
  if (g_ksem_stats) ksem_maybe_report();
  return 0;
}

int sceKernelWaitSema(OrbisKernelSema sem, int32_t needCount, uint32_t *pTimeout) {
  if (needCount <= 0) return 0x80020016; // ORBIS_KERNEL_ERROR_EINVAL
  RecompKernelSema *s = get_ksem(sem);
  if (!s) return 0x80020003; // ORBIS_KERNEL_ERROR_ESRCH

  pthread_mutex_lock(&s->mutex);

  if (s->current_count >= needCount) {
    s->current_count -= needCount;
    pthread_mutex_unlock(&s->mutex);
    return 0;
  }

  if (pTimeout && *pTimeout == 0) {
    pthread_mutex_unlock(&s->mutex);
    return 0x8002003c; // ORBIS_KERNEL_ERROR_ETIMEDOUT
  }

  struct timespec ts;
  int has_timeout = 0;
  uint64_t start_us = 0;
  if (pTimeout) {
    struct timespec now;
    clock_gettime(CLOCK_REALTIME, &now);
    start_us = (uint64_t)now.tv_sec * 1000000ULL + (uint64_t)now.tv_nsec / 1000ULL;
    uint64_t usec = *pTimeout;
    ts.tv_sec = now.tv_sec + (time_t)(usec / 1000000ULL);
    ts.tv_nsec = now.tv_nsec + (long)((usec % 1000000ULL) * 1000ULL);
    if (ts.tv_nsec >= 1000000000L) {
      ts.tv_sec += 1;
      ts.tv_nsec -= 1000000000L;
    }
    has_timeout = 1;
  }

  uint32_t my_cancel_gen = s->cancel_gen;
  t_ksem_slept = 1;
  sem_prio_poll();
  ksem_cfg();
  const int stats = g_ksem_stats;
  s->num_waiters++;
  if (needCount > 1) s->big_waiters++;
  if (stats) {
      s->st_sleeps++;
      if (s->num_waiters > s->st_max_waiters) s->st_max_waiters = s->num_waiters;
  }
  int timed_out = 0;
  while (s->magic == KSEM_MAGIC && s->cancel_gen == my_cancel_gen && s->current_count < needCount) {
    if (has_timeout) {
      int rc = pthread_cond_timedwait(&s->cond, &s->mutex, &ts);
      if (rc == ETIMEDOUT) {
        timed_out = 1;
        break;
      }
    } else {
      pthread_cond_wait(&s->cond, &s->mutex);
    }
    if (stats) {
        s->st_wakes++;
        if (s->magic == KSEM_MAGIC && s->cancel_gen == my_cancel_gen && s->current_count < needCount) s->st_futile++;
    }
  }

  s->num_waiters--;
  if (needCount > 1) s->big_waiters--;
  // Targeted wakes: a waiter whose timed wait ran out just as a signal picked it must still take the units that are
  // there, or that signal's wake is lost for the waiters that stay asleep (a broadcast wakes them all, so the default
  // path keeps the old order).
  if (timed_out && g_ksem_targeted && s->magic == KSEM_MAGIC && s->cancel_gen == my_cancel_gen &&
      s->current_count >= needCount)
      timed_out = 0;

  if (s->magic != KSEM_MAGIC) {
      if (s->num_waiters == 0) pthread_cond_broadcast(&s->cond); // sceKernelDeleteSema waits for the last waiter
      pthread_mutex_unlock(&s->mutex);
      return 0x80020003; // ORBIS_KERNEL_ERROR_ESRCH
  }

  if (s->cancel_gen != my_cancel_gen) {
    pthread_mutex_unlock(&s->mutex);
    return 0x80020040; // ORBIS_KERNEL_ERROR_ECANCELED
  }

  if (timed_out) {
    if (pTimeout) {
      *pTimeout = 0;
    }
    pthread_mutex_unlock(&s->mutex);
    return 0x8002003c; // ORBIS_KERNEL_ERROR_ETIMEDOUT
  }

  s->current_count -= needCount;

  if (has_timeout && pTimeout) {
    struct timespec now;
    clock_gettime(CLOCK_REALTIME, &now);
    uint64_t end_us = (uint64_t)now.tv_sec * 1000000ULL + (uint64_t)now.tv_nsec / 1000ULL;
    uint64_t elapsed = end_us > start_us ? end_us - start_us : 0;
    if (elapsed >= *pTimeout) {
      *pTimeout = 0;
    } else {
      *pTimeout -= (uint32_t)elapsed;
    }
  }

  pthread_mutex_unlock(&s->mutex);
  return 0;
}

int sceKernelPollSema(OrbisKernelSema sem, int32_t needCount) {
  if (needCount <= 0) return 0x80020016; // ORBIS_KERNEL_ERROR_EINVAL
  RecompKernelSema *s = get_ksem(sem);
  if (!s) return 0x80020003; // ORBIS_KERNEL_ERROR_ESRCH

  pthread_mutex_lock(&s->mutex);
  if (s->current_count >= needCount) {
    s->current_count -= needCount;
    pthread_mutex_unlock(&s->mutex);
    return 0;
  }
  pthread_mutex_unlock(&s->mutex);
  return 0x80020010; // ORBIS_KERNEL_ERROR_EBUSY
}

int sceKernelCancelSema(OrbisKernelSema sem, int32_t setCount, int32_t *pNumWaitThreads) {
  RecompKernelSema *s = get_ksem(sem);
  if (!s) return 0x80020003; // ORBIS_KERNEL_ERROR_ESRCH

  pthread_mutex_lock(&s->mutex);
  if (pNumWaitThreads) {
    *pNumWaitThreads = s->num_waiters;
  }
  s->current_count = (setCount < 0) ? s->init_count : setCount;
  s->cancel_gen++;
  pthread_cond_broadcast(&s->cond);
  pthread_mutex_unlock(&s->mutex);
  return 0;
}

// Guest shims for Kernel Semaphores
void shim_sceKernelCreateSema(GuestContext *ctx) {
  uint64_t semGuest = ctx->rdi;
  uint64_t pNameGuest = ctx->rsi;
  uint32_t attr = (uint32_t)ctx->rdx;
  int32_t initCount = (int32_t)ctx->rcx;
  int32_t maxCount = (int32_t)ctx->r8;
  uint64_t optGuest = ctx->r9;

  const char *pName = pNameGuest ? (const char *)(ctx->mem_base + pNameGuest) : NULL;
  const void *opt = optGuest ? (const void *)(ctx->mem_base + optGuest) : NULL;

  OrbisKernelSema sem = 0;
  int rc = sceKernelCreateSema(&sem, pName, attr, initCount, maxCount, opt);
  if (rc == 0 && semGuest != 0) {
    *(int32_t *)(ctx->mem_base + semGuest) = sem;
  }
  ctx->rax = (uint64_t)(int64_t)rc;
  SHIM_RETURN();
}

void shim_sceKernelDeleteSema(GuestContext *ctx) {
  OrbisKernelSema sem = (OrbisKernelSema)ctx->rdi;
  int rc = sceKernelDeleteSema(sem);
  ctx->rax = (uint64_t)(int64_t)rc;
  SHIM_RETURN();
}

void shim_sceKernelWaitSema(GuestContext *ctx) {
  OrbisKernelSema sem = (OrbisKernelSema)ctx->rdi;
  int32_t needCount = (int32_t)ctx->rsi;
  uint64_t timeoutGuest = ctx->rdx;

  uint32_t *pTimeout = timeoutGuest ? (uint32_t *)(ctx->mem_base + timeoutGuest) : NULL;
  NPS5_SS_BEGIN(ss);
  t_ksem_slept = 0;
  int rc = sceKernelWaitSema(sem, needCount, pTimeout);
  NPS5_SS_END(ss, NPS5_SS_KSEM_WAIT, t_ksem_slept);
  ctx->rax = (uint64_t)(int64_t)rc;
  SHIM_RETURN();
}

void shim_sceKernelSignalSema(GuestContext *ctx) {
  OrbisKernelSema sem = (OrbisKernelSema)ctx->rdi;
  int32_t signalCount = (int32_t)ctx->rsi;
  NPS5_SS_BEGIN(ss);
  int rc = sceKernelSignalSema(sem, signalCount);
  NPS5_SS_END(ss, NPS5_SS_KSEM_SIGNAL, 0);
  ctx->rax = (uint64_t)(int64_t)rc;
  SHIM_RETURN();
}

void shim_sceKernelPollSema(GuestContext *ctx) {
  OrbisKernelSema sem = (OrbisKernelSema)ctx->rdi;
  int32_t needCount = (int32_t)ctx->rsi;
  int rc = sceKernelPollSema(sem, needCount);
  ctx->rax = (uint64_t)(int64_t)rc;
  SHIM_RETURN();
}

void shim_sceKernelCancelSema(GuestContext *ctx) {
  OrbisKernelSema sem = (OrbisKernelSema)ctx->rdi;
  int32_t setCount = (int32_t)ctx->rsi;
  uint64_t numWaitGuest = ctx->rdx;

  int32_t *pNumWait = numWaitGuest ? (int32_t *)(ctx->mem_base + numWaitGuest) : NULL;
  int rc = sceKernelCancelSema(sem, setCount, pNumWait);
  ctx->rax = (uint64_t)(int64_t)rc;
  SHIM_RETURN();
}

