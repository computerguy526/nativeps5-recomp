// NPS5_SYNC_STATS=1: what the guest's waits, wakes, yields and short sleeps cost, per thread name and call class:
// calls, calls that had to sleep, thread CPU time spent inside the call (user + kernel, CLOCK_THREAD_CPUTIME_ID, so the
// kernel's wait/wake work is in it) and wall time. "[syncstat]" lines every 10 s and at exit, cumulative since start.
// Off (the default): one predicted branch per call site, nothing else. The measurement itself costs two thread-clock
// reads per call; the "[syncstat] calib" line gives that cost so a reader can subtract it (calls x pair_ns).
#ifndef NPS5_SYNCSTAT_H
#define NPS5_SYNCSTAT_H
#include <stdint.h>

enum {
    NPS5_SS_SEM_WAIT, // sem_wait / sem_timedwait / scePthreadSemWait / ...Timedwait
    NPS5_SS_SEM_POST, // sem_post / scePthreadSemPost
    NPS5_SS_KSEM_WAIT, // sceKernelWaitSema
    NPS5_SS_KSEM_SIGNAL, // sceKernelSignalSema
    NPS5_SS_COND_WAIT, // pthread_cond_(timed)wait / scePthreadCond(Timed)wait
    NPS5_SS_COND_SIGNAL, // cond signal / broadcast
    NPS5_SS_YIELD, // sched_yield / scePthreadYield
    NPS5_SS_USLEEP, // sceKernelUsleep / usleep / nanosleep
    NPS5_SS_N
};

typedef struct {
    uint64_t cpu, wall;
} nps5_ss_t;

extern int g_nps5_syncstat; // 1 when NPS5_SYNC_STATS=1 (set before main by a constructor)
void nps5_ss_begin_slow(nps5_ss_t *t);
void nps5_ss_end_slow(const nps5_ss_t *t, int cls, int slept);

#define NPS5_SS_BEGIN(t)                                                                                               \
    nps5_ss_t t;                                                                                                       \
    if (__builtin_expect(g_nps5_syncstat, 0)) nps5_ss_begin_slow(&t)
#define NPS5_SS_END(t, cls, slept)                                                                                     \
    if (__builtin_expect(g_nps5_syncstat, 0)) nps5_ss_end_slow(&t, (cls), (slept))

// Called at the start of guest waits when set (NPS5_THREAD_PRIO: kernel/threading/ps4_threading.c). NULL = nothing.
extern void (*g_nps5_wait_poll)(void);

// Tests: turn the counters on/off without the environment, and read one cell (summed over all threads).
void nps5_ss_set(int on);
void nps5_ss_total(int cls, uint64_t out[4]); // calls, slept, cpu_ns, wall_ns
#endif
