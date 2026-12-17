// A counting semaphore on one word and the OS wait-on-address call (the macOS futex), for guest semaphores
// (NPS5_SYNC_USEM=1, kernel/sync/ps4_semaphore.c).
//
// The mutex + condition-variable semaphore costs every post and every wait a lock round trip, and a waiter that is
// woken by a post made under the lock first runs into that lock. Here a post with nobody asleep and a wait that finds a
// unit are one atomic operation without a system call; only a wait that must sleep and the post that ends it enter the
// kernel, once each.
//
//   value   units available; bit 31 = destroyed (every waiter returns NPS5_USEM_DEAD, nothing can be taken)
//   waiters threads that are about to sleep or asleep
//
// No lost wake-up: a waiter raises `waiters`, then sleeps only if the kernel still sees value == 0 (compare and sleep
// are one step in the kernel); a poster raises `value`, then looks at `waiters`. One of the two sees the other (both orders are
// sequentially consistent). A waiter whose timed wait ran out, or that was woken, always tries to take a unit before it
// reports, so a wake that reached a waiter which is leaving is not lost for the unit it announced.
// Spurious wakes (signals, a unit another thread took first) send the waiter around the loop; it sleeps again.
#ifndef NPS5_USEM_H
#define NPS5_USEM_H
#include <errno.h>
#include <stdatomic.h>
#include <stdint.h>
#include <time.h>
#if defined(__APPLE__)
#include <os/os_sync_wait_on_address.h>
#endif

#define NPS5_USEM_DEAD_BIT 0x80000000u
enum { NPS5_USEM_OK = 0, NPS5_USEM_TIMEOUT = 1, NPS5_USEM_DEAD = 2 };

typedef struct {
    _Atomic uint32_t value;
    _Atomic uint32_t waiters;
} nps5_usem;

// Counters for tests and NPS5_SYNC_STATS (relaxed; 0 cost when the pointer is NULL).
typedef struct {
    _Atomic uint64_t sleeps, wakes_sent, spins_won;
} nps5_usem_stats;

#ifndef NPS5_USEM_OS_WAIT // tests replace the two OS calls
static inline int nps5_usem_os_wait(_Atomic uint32_t *addr, uint32_t expect, uint64_t timeout_ns) {
#if defined(__APPLE__)
    if (timeout_ns == UINT64_MAX) return os_sync_wait_on_address((void *)addr, expect, 4, OS_SYNC_WAIT_ON_ADDRESS_NONE);
    return os_sync_wait_on_address_with_timeout((void *)addr, expect, 4, OS_SYNC_WAIT_ON_ADDRESS_NONE,
                                                OS_CLOCK_MACH_ABSOLUTE_TIME, timeout_ns);
#else
    (void)addr;
    (void)expect;
    (void)timeout_ns;
    return 0; // other hosts: poll (the caller loops)
#endif
}
static inline void nps5_usem_os_wake(_Atomic uint32_t *addr, int all) {
#if defined(__APPLE__)
    if (all)
        os_sync_wake_by_address_all((void *)addr, 4, OS_SYNC_WAKE_BY_ADDRESS_NONE);
    else
        os_sync_wake_by_address_any((void *)addr, 4, OS_SYNC_WAKE_BY_ADDRESS_NONE);
#else
    (void)addr;
    (void)all;
#endif
}
#define NPS5_USEM_OS_WAIT nps5_usem_os_wait
#define NPS5_USEM_OS_WAKE nps5_usem_os_wake
#endif

static inline void nps5_usem_init(nps5_usem *s, uint32_t value) {
    atomic_store(&s->value, value & ~NPS5_USEM_DEAD_BIT);
    atomic_store(&s->waiters, 0);
}

static inline uint32_t nps5_usem_value(nps5_usem *s) { return atomic_load(&s->value) & ~NPS5_USEM_DEAD_BIT; }

// 1 = took a unit, 0 = none there, -1 = destroyed.
static inline int nps5_usem_try(nps5_usem *s) {
    uint32_t v = atomic_load_explicit(&s->value, memory_order_relaxed);
    for (;;) {
        if (v & NPS5_USEM_DEAD_BIT) return -1;
        if (v == 0) return 0;
        if (atomic_compare_exchange_weak(&s->value, &v, v - 1)) return 1;
    }
}

static inline void nps5_usem_post(nps5_usem *s, nps5_usem_stats *st) {
    atomic_fetch_add(&s->value, 1);
    if (atomic_load(&s->waiters) != 0) {
        if (st) atomic_fetch_add_explicit(&st->wakes_sent, 1, memory_order_relaxed);
        NPS5_USEM_OS_WAKE(&s->value, 0);
    }
}

// Every waiter returns NPS5_USEM_DEAD; later waits and tries fail the same way.
static inline void nps5_usem_destroy(nps5_usem *s) {
    atomic_fetch_or(&s->value, NPS5_USEM_DEAD_BIT);
    NPS5_USEM_OS_WAKE(&s->value, 1);
}

static inline uint64_t nps5_usem_now(void) { return clock_gettime_nsec_np(CLOCK_UPTIME_RAW); }
static inline void nps5_usem_relax(void) {
#if defined(__aarch64__)
    __asm__ volatile("isb"); // ~16 ns on Apple cores; `yield` is a no-op there
#elif defined(__x86_64__)
    __builtin_ia32_pause();
#endif
}

// Waits for a unit. timeout_ns: UINT64_MAX = no limit, 0 = try only. spin_ns: how long to poll before sleeping (0 = sleep
// at once). *slept is set when the thread entered the kernel wait at least once.
static inline int nps5_usem_wait(nps5_usem *s, uint64_t timeout_ns, uint64_t spin_ns, nps5_usem_stats *st, int *slept) {
    int r = nps5_usem_try(s);
    if (r) return r > 0 ? NPS5_USEM_OK : NPS5_USEM_DEAD;
    if (timeout_ns == 0) return NPS5_USEM_TIMEOUT;
    const uint64_t t0 = (timeout_ns != UINT64_MAX || spin_ns) ? nps5_usem_now() : 0;
    if (spin_ns) {
        uint64_t lim = spin_ns < timeout_ns ? spin_ns : timeout_ns;
        for (unsigned i = 0;; i++) {
            nps5_usem_relax();
            if (atomic_load_explicit(&s->value, memory_order_relaxed) != 0) {
                r = nps5_usem_try(s);
                if (r) {
                    if (st && r > 0) atomic_fetch_add_explicit(&st->spins_won, 1, memory_order_relaxed);
                    return r > 0 ? NPS5_USEM_OK : NPS5_USEM_DEAD;
                }
            }
            if ((i & 15u) == 15u && nps5_usem_now() - t0 >= lim) break;
        }
    }
    for (;;) {
        uint64_t left = UINT64_MAX;
        if (timeout_ns != UINT64_MAX) {
            const uint64_t el = nps5_usem_now() - t0;
            if (el >= timeout_ns) {
                r = nps5_usem_try(s); // a post that raced the timeout still wins
                return r > 0 ? NPS5_USEM_OK : r < 0 ? NPS5_USEM_DEAD : NPS5_USEM_TIMEOUT;
            }
            left = timeout_ns - el;
        }
        atomic_fetch_add(&s->waiters, 1);
        if (slept) *slept = 1;
        if (st) atomic_fetch_add_explicit(&st->sleeps, 1, memory_order_relaxed);
#ifndef NPS5_USEM_TEST_LOST_WAKE
        // The kernel sleeps only while value == 0: a post that came after the try above (it saw waiters != 0 and sent its
        // wake, perhaps before this thread sleeps) makes this return at once.
        (void)NPS5_USEM_OS_WAIT(&s->value, 0, left);
#else
        // Negative control of the lost-wake-up test: sleep whatever the value is now (a check that is not atomic with the
        // sleep). A post that lands in the window is missed.
        for (int i = 0; i < 2000; i++)
            nps5_usem_relax();
        (void)NPS5_USEM_OS_WAIT(&s->value, atomic_load(&s->value), left);
#endif
        atomic_fetch_sub(&s->waiters, 1);
        r = nps5_usem_try(s);
        if (r) return r > 0 ? NPS5_USEM_OK : NPS5_USEM_DEAD;
    }
}
#endif
