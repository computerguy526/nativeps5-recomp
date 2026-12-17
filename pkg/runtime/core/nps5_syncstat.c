#include "nps5_syncstat.h"
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

int g_nps5_syncstat;
void (*g_nps5_wait_poll)(void);

#define SS_SLOTS 256
typedef struct {
    _Atomic uint64_t calls, slept, cpu, wall;
} SsCell;
typedef struct {
    char name[32];
    SsCell c[NPS5_SS_N];
    _Atomic uint32_t used;
} SsSlot;
static SsSlot g_slot[SS_SLOTS];
static _Atomic uint32_t g_slots;
static __thread SsSlot *t_slot;
static __thread uint32_t t_calls;
static _Atomic uint64_t g_next_report;
static uint64_t g_t0, g_pair_ns;
static const char *const kCls[NPS5_SS_N] = {"sem_wait",  "sem_post",    "ksem_wait", "ksem_signal",
                                            "cond_wait", "cond_signal", "yield",     "usleep"};

static inline uint64_t ss_cpu(void) { return clock_gettime_nsec_np(CLOCK_THREAD_CPUTIME_ID); }
static inline uint64_t ss_wall(void) { return clock_gettime_nsec_np(CLOCK_UPTIME_RAW); }

static void ss_name(SsSlot *s) {
    char nm[64] = "";
    pthread_getname_np(pthread_self(), nm, sizeof nm);
    if (!nm[0]) strlcpy(nm, "(unnamed)", sizeof nm);
    if (strncmp(s->name, nm, sizeof s->name - 1) != 0) strlcpy(s->name, nm, sizeof s->name);
}

static void ss_report(void) {
    // Threads are grouped by name (a pool of workers is one line per class).
    static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
    pthread_mutex_lock(&lock);
    uint32_t n = atomic_load(&g_slots);
    if (n > SS_SLOTS) n = SS_SLOTS;
    static unsigned char done[SS_SLOTS];
    memset(done, 0, sizeof done);
    const double t = (double)(ss_wall() - g_t0) / 1e9;
    for (uint32_t i = 0; i < n; i++) {
        if (done[i]) continue;
        uint64_t a[NPS5_SS_N][4];
        memset(a, 0, sizeof a);
        int threads = 0;
        for (uint32_t j = i; j < n; j++) {
            if (done[j] || strcmp(g_slot[i].name, g_slot[j].name) != 0) continue;
            done[j] = 1;
            threads++;
            for (int c = 0; c < NPS5_SS_N; c++) {
                a[c][0] += atomic_load(&g_slot[j].c[c].calls);
                a[c][1] += atomic_load(&g_slot[j].c[c].slept);
                a[c][2] += atomic_load(&g_slot[j].c[c].cpu);
                a[c][3] += atomic_load(&g_slot[j].c[c].wall);
            }
        }
        for (int c = 0; c < NPS5_SS_N; c++)
            if (a[c][0])
                fprintf(stderr,
                        "[syncstat] t=%.1f name=%s threads=%d cls=%s calls=%llu slept=%llu cpu_ms=%.2f wall_ms=%.1f\n",
                        t, g_slot[i].name, threads, kCls[c], (unsigned long long)a[c][0], (unsigned long long)a[c][1],
                        (double)a[c][2] / 1e6, (double)a[c][3] / 1e6);
    }
    pthread_mutex_unlock(&lock);
}
static void ss_report_exit(void) {
    if (g_nps5_syncstat) ss_report();
}

void nps5_ss_begin_slow(nps5_ss_t *t) {
    t->wall = ss_wall();
    t->cpu = ss_cpu();
}

void nps5_ss_end_slow(const nps5_ss_t *t, int cls, int slept) {
    const uint64_t cpu = ss_cpu(), wall = ss_wall();
    SsSlot *s = t_slot;
    if (!s) {
        uint32_t i = atomic_fetch_add(&g_slots, 1);
        s = t_slot = &g_slot[i < SS_SLOTS ? i : SS_SLOTS - 1]; // past the table: the last slot collects the rest
        ss_name(s);
    }
    if ((++t_calls & 1023u) == 0) ss_name(s); // a thread is often named after its first wait
    if ((unsigned)cls >= NPS5_SS_N) return;
    atomic_fetch_add_explicit(&s->c[cls].calls, 1, memory_order_relaxed);
    if (slept) atomic_fetch_add_explicit(&s->c[cls].slept, 1, memory_order_relaxed);
    atomic_fetch_add_explicit(&s->c[cls].cpu, cpu - t->cpu, memory_order_relaxed);
    atomic_fetch_add_explicit(&s->c[cls].wall, wall - t->wall, memory_order_relaxed);
    uint64_t nx = atomic_load_explicit(&g_next_report, memory_order_relaxed);
    if (wall >= nx && atomic_compare_exchange_strong(&g_next_report, &nx, wall + 10000000000ull)) {
        if (nx) ss_report();
    }
}

void nps5_ss_total(int cls, uint64_t out[4]) {
    out[0] = out[1] = out[2] = out[3] = 0;
    uint32_t n = atomic_load(&g_slots);
    if (n > SS_SLOTS) n = SS_SLOTS;
    for (uint32_t j = 0; j < n; j++) {
        out[0] += atomic_load(&g_slot[j].c[cls].calls);
        out[1] += atomic_load(&g_slot[j].c[cls].slept);
        out[2] += atomic_load(&g_slot[j].c[cls].cpu);
        out[3] += atomic_load(&g_slot[j].c[cls].wall);
    }
}

static void ss_start(void) {
    g_t0 = ss_wall();
    // The cost of one begin/end pair as the counters see it (the CPU between the two thread-clock reads).
    uint64_t sum = 0;
    for (int i = 0; i < 2000; i++) {
        uint64_t a = ss_cpu();
        (void)ss_wall();
        sum += ss_cpu() - a;
    }
    g_pair_ns = sum / 2000;
}

void nps5_ss_set(int on) {
    if (on && !g_t0) ss_start();
    g_nps5_syncstat = on;
}

__attribute__((constructor)) static void ss_init(void) {
    const char *e = getenv("NPS5_SYNC_STATS");
    if (!e || atoi(e) <= 0) return;
    ss_start();
    g_nps5_syncstat = 1;
    fprintf(stderr, "[syncstat] on; calib pair_ns=%llu (thread-clock cost counted in every call's cpu)\n",
            (unsigned long long)g_pair_ns);
    atexit(ss_report_exit);
}
