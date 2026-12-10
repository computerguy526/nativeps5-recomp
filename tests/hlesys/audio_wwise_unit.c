// Regression suite for AudioOut2 pacing with Wwise-style sound engines (NPS5_AO2_PUSH_ROOM) and the NPS5_AUDIO_STATS
// counters. Built by tools/audio_wwise_unit.sh against ps4_audioout.c + nps5_audioout2.c; synthetic data only, the
// headless clock device (NPS5_AUDIO_NULL, optionally NPS5_AUDIO_NULL_SPEED) or no device (PS4_AUDIO_MUTE); nothing is
// played, no guest code runs. Every case runs in its own child process (the switches are read once per process), up to
// AWU_JOBS children at a time (default 6); each child has a 60 s watchdog (a deadlock fails the case).
//
// The Wwise model follows the PS5 sink read from a title's lifted code and the public Wwise SDK reference:
//   AK::AudioOutThread: wait semaphore -> sceAudioOut2ContextPush(blocking) -> set the event flag ("SignalAudioThread")
//   AK::EventManager:   wait flag (no timeout) -> GetQueueLevel ("IsDataNeeded") -> per free slot: render a grain
//                       (PortSetAttributes with the PCM pointer), ContextAdvance, signal the semaphore
//   game frame (optional): sets the flag every 1/fps s ("RenderAudio").
// The engine does not render for slots its push thread still has to fill (grains signalled, not pushed yet).
//
// Families (smoke): Wwise sink (two threads, flag-driven); a single-thread render + blocking push loop (Sony's own engine
// as seen in a sample: one thread mixes then parks in ContextPush); a timer-polled non-blocking pusher; a polled blocking
// pusher. Only the Wwise pattern is read from a title's code; the others are generic patterns.
#include "recomp_runtime.h"
#include "nps5_avstats.h"
#include "nps5_diag.h"
#include "ps4_audioout_internal.h"
#include <assert.h>
#include <errno.h>
#include <math.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

// ---- runtime stubs the modules link against
uint8_t g_nps5_level[NPS5_S_COUNT];
void nps5_log(int s, int l, const char *fmt, ...) {
    (void)s;
    (void)l;
    (void)fmt;
}
void nps5_log_compat(int s, int l, const char *tag, const char *fmt, ...) {
    (void)s;
    (void)l;
    (void)tag;
    (void)fmt;
}
uint64_t nps5_kyty_queue_pad_audio(uint32_t freq, const float *lr, uint32_t frames) {
    (void)freq;
    (void)lr;
    (void)frames;
    return 0;
}

// The A/V line's video source (replaces the weak fallback in ps4_audioout.c).
static Nps5VideoSnap g_video;
static pthread_mutex_t g_video_mu = PTHREAD_MUTEX_INITIALIZER;
int nps5_vp9host_av_snapshot(Nps5VideoSnap *out) {
    pthread_mutex_lock(&g_video_mu);
    *out = g_video;
    pthread_mutex_unlock(&g_video_mu);
    return out->decoders != 0;
}

#define SHIM(n) void shim_##n(GuestContext *)
SHIM(sceAudioOut2Initialize);
SHIM(sceAudioOut2UserCreate);
SHIM(sceAudioOut2ContextResetParam);
SHIM(sceAudioOut2ContextCreate);
SHIM(sceAudioOut2ContextDestroy);
SHIM(sceAudioOut2ContextPush);
SHIM(sceAudioOut2ContextAdvance);
SHIM(sceAudioOut2ContextGetQueueLevel);
SHIM(sceAudioOut2PortCreate);
SHIM(sceAudioOut2PortDestroy);
SHIM(sceAudioOut2PortSetAttributes);

#define AO2_QUEUE_FULL ((int32_t)0x80260507)
#define AO2_INVALID_HANDLE ((int32_t)0x80260503)

// ------------------------------------------------------------------------------ guest arena and calls
#define ARENA (64ULL << 20)
static uint8_t *g_mem;
static uint64_t g_bump = 0x100000;
static pthread_mutex_t g_alloc_mu = PTHREAD_MUTEX_INITIALIZER;
static uint64_t galloc(size_t n) {
    pthread_mutex_lock(&g_alloc_mu);
    uint64_t r = g_bump;
    g_bump += (n + 63) & ~63ULL;
    pthread_mutex_unlock(&g_alloc_mu);
    assert(g_bump < ARENA);
    return r;
}
#define H(a) ((void *)(g_mem + (a)))
static uint64_t g_stack = 0x10000;
static GuestContext *new_ctx(void) {
    GuestContext *c = calloc(1, sizeof *c);
    c->mem_base = g_mem;
    c->mem_size = ARENA;
    pthread_mutex_lock(&g_alloc_mu);
    c->rsp = g_stack;
    g_stack += 0x1000;
    pthread_mutex_unlock(&g_alloc_mu);
    return c;
}
static int32_t call(GuestContext *c, void (*fn)(GuestContext *), uint64_t a, uint64_t b, uint64_t d, uint64_t e) {
    uint64_t rsp0 = c->rsp;
    c->rdi = a;
    c->rsi = b;
    c->rdx = d;
    c->rcx = e;
    c->r8 = c->r9 = 0;
    fn(c);
    assert(c->rsp == rsp0 + 8);
    c->rsp = rsp0;
    return (int32_t)c->rax;
}
static double now_s(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (double)t.tv_sec + (double)t.tv_nsec / 1e9;
}
static void sleep_s(double s) {
    if (s > 0) usleep((useconds_t)(s * 1e6));
}
static uint64_t rng_next(uint64_t *s) { // xorshift64*
    uint64_t x = *s;
    x ^= x >> 12;
    x ^= x << 25;
    x ^= x >> 27;
    *s = x;
    return x * 2685821657736338717ULL;
}

static int fails;
#define CHECK(c, ...)                                                                                                  \
    do {                                                                                                               \
        if (!(c)) {                                                                                                    \
            printf("    FAIL %s:%d %s: ", __FILE__, __LINE__, #c);                                                     \
            printf(__VA_ARGS__);                                                                                       \
            printf("\n");                                                                                              \
            fails++;                                                                                                   \
        }                                                                                                              \
    } while (0)

static double speed(void) {
    const char *e = getenv("NPS5_AUDIO_NULL_SPEED");
    return e && *e ? atof(e) : 1.0;
}
static int push_room(void) {
    const char *e = getenv("NPS5_AO2_PUSH_ROOM");
    return e && *e && strcmp(e, "0") != 0;
}
static int muted(void) { return getenv("PS4_AUDIO_MUTE") != NULL; }

// ------------------------------------------------------------------------------ AudioOut2 context helpers
typedef struct {
    GuestContext *c;
    uint64_t ctxh, port[3];
    uint32_t grain, depth, nports, ch[3];
    int handle; // the legacy AudioOut port the context outputs to
} Ao2;

static int g_next_handle = 1; // contexts are created first in every child: legacy handles 1, 2, 3 in order

static void ao2_open(Ao2 *a, uint32_t grain, uint32_t depth, uint32_t nports, const uint32_t *ch, uint32_t port_freq) {
    memset(a, 0, sizeof *a);
    a->c = new_ctx();
    a->grain = grain;
    a->depth = depth;
    a->nports = nports;
    uint64_t cpar = galloc(64), hctx = galloc(8), huser = galloc(8);
    if (call(a->c, shim_sceAudioOut2ContextResetParam, cpar, 0, 0, 0)) abort();
    uint32_t *cp = H(cpar);
    cp[0] = 16;
    cp[3] = depth;
    cp[4] = grain;
    call(a->c, shim_sceAudioOut2Initialize, 0, 0, 0, 0);
    if (call(a->c, shim_sceAudioOut2UserCreate, 0x10000000, huser, 0, 0)) abort();
    if (call(a->c, shim_sceAudioOut2ContextCreate, cpar, 0, 0, hctx)) abort();
    a->ctxh = *(uint64_t *)H(hctx);
    a->handle = g_next_handle++;
    for (uint32_t p = 0; p < nports; p++) {
        uint64_t pp = galloc(64), hport = galloc(8);
        memset(H(pp), 0, 64);
        a->ch[p] = ch[p];
        *(uint32_t *)((uint8_t *)H(pp) + 4) = ch[p] << 8; // float PCM, ch channels
        *(uint32_t *)((uint8_t *)H(pp) + 8) = port_freq;
        if (call(a->c, shim_sceAudioOut2PortCreate, a->ctxh, pp, hport, 0)) abort();
        a->port[p] = *(uint64_t *)H(hport);
    }
}

static void ao2_qlevel(Ao2 *a, GuestContext *c, uint32_t *level, uint32_t *avail) {
    static __thread uint64_t lv, av;
    if (!lv) {
        lv = galloc(4);
        av = galloc(4);
    }
    if (call(c, shim_sceAudioOut2ContextGetQueueLevel, a->ctxh, lv, av, 0)) abort();
    *level = *(uint32_t *)H(lv);
    *avail = *(uint32_t *)H(av);
}

// Writes grain PCM for every port into `bufs` (one buffer per port, owned by the caller) and points the ports at them.
// tag 0: a 440 Hz sine on port 0; tag 1/2: port 0 carries the exact value seq * 2^-13 on the left / right channel (after
// the master gain 0.5: seq * 2^-14 in the device output, decodable frame by frame); other ports and channels are silent.
static void ao2_render(Ao2 *a, GuestContext *c, uint64_t *bufs, int tag, uint64_t seq, double *phase) {
    static __thread uint64_t attrs, cell;
    if (!attrs) {
        attrs = galloc(24);
        cell = galloc(8);
    }
    for (uint32_t p = 0; p < a->nports; p++) {
        float *f = H(bufs[p]);
        uint32_t ch = a->ch[p];
        memset(f, 0, (size_t)a->grain * ch * 4);
        if (p == 0) {
            for (uint32_t k = 0; k < a->grain; k++) {
                if (tag == 0) {
                    float v = 0.2f * sinf((float)*phase);
                    *phase += 2.0 * M_PI * 440.0 / 48000.0;
                    for (uint32_t j = 0; j < ch; j++)
                        f[k * ch + j] = v;
                } else {
                    float v = (float)seq * (1.0f / 8192.0f);
                    if (ch == 1)
                        f[k] = v;
                    else
                        f[k * ch + (tag == 1 ? 0 : 1)] = v;
                }
            }
        }
        *(uint64_t *)H(cell) = bufs[p];
        uint8_t *at = H(attrs);
        memset(at, 0, 24);
        *(uint64_t *)(at + 8) = cell;
        *(uint64_t *)(at + 16) = 8;
        if (call(c, shim_sceAudioOut2PortSetAttributes, a->port[p], attrs, 1, 0)) abort();
    }
}

static void port_stats(int handle, Ps4AudioPortStats *st) {
    memset(st, 0, sizeof *st);
    ps4_audioout_port_stats(handle, st);
}

// ------------------------------------------------------------------------------ the Wwise-style engine
typedef struct {
    uint32_t grain, depth, nports, ch[3], port_freq;
    int fps; // game-frame wakes per second (0: none)
    double frame_stop_s; // the frame wakes stop at this time (0: never)
    int stall_where; // 1: the render thread sleeps once, 2: the push thread sleeps once
    int stall_ms;
    double stall_at_s;
    int tag; // see ao2_render
    uint32_t jitter_us; // fuzz: random sleep up to this before each render pass and each push
    int render_random; // fuzz: render k in [1, free] grains per pass
    uint64_t seed;
    uint64_t max_grains; // stop after this many pushes (0: run for the given time)
} EngCfg;

typedef struct {
    EngCfg cfg;
    Ao2 a;
    GuestContext *aot;
    uint64_t bufs[16][3];
    int buf_next;
    double phase;
    uint64_t seq;
    pthread_mutex_t mu;
    pthread_cond_t cv;
    int flag, sema, stop;
    uint64_t pushes, renders, polls_avail0, bad_levels;
    double *push_t;
    uint64_t push_cap;
    double t0;
    uint64_t rng_em, rng_aot;
    pthread_t em, aot_th, fr;
} Eng;

static void eng_set_flag(Eng *e) {
    pthread_mutex_lock(&e->mu);
    e->flag = 1;
    pthread_cond_broadcast(&e->cv);
    pthread_mutex_unlock(&e->mu);
}

static void eng_render(Eng *e) {
    GuestContext *c = e->a.c;
    uint32_t level, avail;
    ao2_qlevel(&e->a, c, &level, &avail);
    if (level + avail != e->a.depth || avail > e->a.depth) e->bad_levels++;
    if (!avail) e->polls_avail0++;
    pthread_mutex_lock(&e->mu);
    uint32_t pending = (uint32_t)e->sema;
    pthread_mutex_unlock(&e->mu);
    uint32_t n = avail > pending ? avail - pending : 0;
    if (n && e->cfg.render_random) n = 1 + (uint32_t)(rng_next(&e->rng_em) % n);
    for (uint32_t i = 0; i < n; i++) {
        if (e->cfg.max_grains && e->seq >= e->cfg.max_grains) return;
        e->seq++;
        ao2_render(&e->a, c, e->bufs[e->buf_next++ % 16], e->cfg.tag, e->seq, &e->phase);
        if (call(c, shim_sceAudioOut2ContextAdvance, e->a.ctxh, 0, 0, 0)) abort();
        e->renders++;
        pthread_mutex_lock(&e->mu);
        e->sema++;
        pthread_cond_broadcast(&e->cv);
        pthread_mutex_unlock(&e->mu);
    }
}

static void *eng_em_main(void *arg) {
    Eng *e = arg;
    int stalled = 0;
    for (;;) {
        pthread_mutex_lock(&e->mu);
        while (!e->flag && !e->stop)
            pthread_cond_wait(&e->cv, &e->mu); // no timeout, as the engine
        int stop = e->stop;
        e->flag = 0;
        pthread_mutex_unlock(&e->mu);
        if (stop) return NULL;
        if (e->cfg.stall_where == 1 && !stalled && now_s() - e->t0 >= e->cfg.stall_at_s) {
            stalled = 1;
            sleep_s(e->cfg.stall_ms / 1000.0);
        }
        if (e->cfg.jitter_us) usleep((useconds_t)(rng_next(&e->rng_em) % (e->cfg.jitter_us + 1)));
        eng_render(e);
    }
}

static void *eng_aot_main(void *arg) {
    Eng *e = arg;
    int stalled = 0;
    for (;;) {
        pthread_mutex_lock(&e->mu);
        while (!e->sema && !e->stop)
            pthread_cond_wait(&e->cv, &e->mu);
        int stop = e->stop;
        if (!stop) e->sema--;
        pthread_mutex_unlock(&e->mu);
        if (stop) return NULL;
        if (e->cfg.stall_where == 2 && !stalled && now_s() - e->t0 >= e->cfg.stall_at_s) {
            stalled = 1;
            sleep_s(e->cfg.stall_ms / 1000.0);
        }
        if (e->cfg.jitter_us) usleep((useconds_t)(rng_next(&e->rng_aot) % (e->cfg.jitter_us + 1)));
        if (call(e->aot, shim_sceAudioOut2ContextPush, e->a.ctxh, 1, 0, 0)) abort();
        if (e->pushes < e->push_cap) e->push_t[e->pushes] = now_s() - e->t0;
        e->pushes++;
        eng_set_flag(e);
    }
}

static void *eng_frame_main(void *arg) {
    Eng *e = arg;
    const double period = 1.0 / e->cfg.fps;
    double next = period;
    for (;;) {
        double t = now_s() - e->t0;
        if (next > t) sleep_s(next - t);
        next += period;
        pthread_mutex_lock(&e->mu);
        int stop = e->stop;
        pthread_mutex_unlock(&e->mu);
        if (stop || (e->cfg.frame_stop_s > 0 && now_s() - e->t0 >= e->cfg.frame_stop_s)) return NULL;
        eng_set_flag(e);
    }
}

static void eng_open(Eng *e, const EngCfg *cfg) {
    memset(e, 0, sizeof *e);
    e->cfg = *cfg;
    if (!e->cfg.port_freq) e->cfg.port_freq = 48000;
    if (!e->cfg.nports) {
        e->cfg.nports = 1;
        e->cfg.ch[0] = 2;
    }
    pthread_mutex_init(&e->mu, NULL);
    pthread_cond_init(&e->cv, NULL);
    ao2_open(&e->a, e->cfg.grain, e->cfg.depth, e->cfg.nports, e->cfg.ch, e->cfg.port_freq);
    e->aot = new_ctx();
    for (int b = 0; b < 16; b++)
        for (uint32_t p = 0; p < e->cfg.nports; p++)
            e->bufs[b][p] = galloc((size_t)e->cfg.grain * e->cfg.ch[p] * 4);
    e->push_cap = 1 << 17;
    e->push_t = calloc(e->push_cap, sizeof(double));
    e->rng_em = e->cfg.seed * 2 + 1;
    e->rng_aot = e->cfg.seed * 2 + 3;
}

static void eng_start(Eng *e, double t0) {
    e->t0 = t0;
    eng_render(e); // the sink's init primes the free slots
    pthread_create(&e->em, NULL, eng_em_main, e);
    pthread_create(&e->aot_th, NULL, eng_aot_main, e);
    if (e->cfg.fps) pthread_create(&e->fr, NULL, eng_frame_main, e);
}

static void eng_stop(Eng *e) {
    pthread_mutex_lock(&e->mu);
    e->stop = 1;
    pthread_cond_broadcast(&e->cv);
    pthread_mutex_unlock(&e->mu);
    pthread_join(e->em, NULL);
    pthread_join(e->aot_th, NULL);
    if (e->cfg.fps) pthread_join(e->fr, NULL);
}

static double eng_rate(const Eng *e, double a, double b) {
    uint64_t n = e->pushes < e->push_cap ? e->pushes : e->push_cap, in = 0;
    for (uint64_t i = 0; i < n; i++)
        if (e->push_t[i] >= a && e->push_t[i] < b) in++;
    return (double)in / (b - a);
}

static double dev_rate(uint32_t grain) { return 48000.0 * speed() / grain; }

// Sleeps until `at` seconds after t0.
static void wait_until(double t0, double at) { sleep_s(t0 + at - now_s()); }

// ------------------------------------------------------------------------------ case: one engine, rate and underruns
// Runs `n` engines (contexts) side by side for cfg.secs; checks every engine's steady push rate over [warm, secs] against
// the device rate (switch on; switch off with a 5/10 fps frame: below it, with holes), underruns in that window, and
// the queue-level invariant on every poll.
typedef struct {
    const char *name;
    int n;
    EngCfg cfg[3];
    double secs, warm;
    int expect; // 1: device rate, no holes; 2: stalls (rate ~0); 3: frame-paced (below the rate, with holes); 4: keeps running (>= 70 %)
} RateCase;

static int run_rate_case(const RateCase *rc) {
    Eng e[3];
    for (int i = 0; i < rc->n; i++)
        eng_open(&e[i], &rc->cfg[i]);
    double t0 = now_s();
    for (int i = 0; i < rc->n; i++)
        eng_start(&e[i], t0);
    wait_until(t0, rc->warm);
    Ps4AudioPortStats s0[3], s1[3];
    for (int i = 0; i < rc->n; i++)
        port_stats(e[i].a.handle, &s0[i]);
    wait_until(t0, rc->secs);
    for (int i = 0; i < rc->n; i++)
        port_stats(e[i].a.handle, &s1[i]);
    for (int i = 0; i < rc->n; i++)
        eng_stop(&e[i]);
    for (int i = 0; i < rc->n; i++) {
        double rate = eng_rate(&e[i], rc->warm, rc->secs), want = dev_rate(rc->cfg[i].grain);
        double sil_ms = (double)(s1[i].underrun_frames - s0[i].underrun_frames) / 48.0;
        double win_ms = (rc->secs - rc->warm) * 1000.0;
        printf("    ctx %d grain %u depth %u: %.1f/s of %.1f, silence %.0f ms of %.0f, polls without room %llu\n",
               i + 1, rc->cfg[i].grain, rc->cfg[i].depth, rate, want, sil_ms, win_ms,
               (unsigned long long)e[i].polls_avail0);
        CHECK(e[i].bad_levels == 0, "%llu queue-level answers with level + free != depth",
              (unsigned long long)e[i].bad_levels);
        if (rc->expect == 1) {
            CHECK(fabs(rate - want) < 0.07 * want, "rate %.1f, want %.1f", rate, want);
            // no device: the legacy wall-clock pacing never plays silence; with a device allow two periods of scheduling noise
            CHECK(sil_ms <= 2 * 512 / 48.0 / speed() + 0.5, "silence %.1f ms", sil_ms);
        } else if (rc->expect == 2) {
            CHECK(rate < 0.05 * want, "rate %.1f, want a stall", rate);
        } else if (rc->expect == 3) {
            CHECK(rate < 0.93 * want, "rate %.1f, want below %.1f", rate, want);
            CHECK(sil_ms > 0.05 * win_ms, "silence %.0f ms of %.0f", sil_ms, win_ms);
        } else if (rc->expect == 4) {
            CHECK(rate > 0.70 * want && rate < 1.05 * want, "rate %.1f, want %.1f", rate, want);
        }
    }
    return fails;
}

// ------------------------------------------------------------------------------ case: stall, recovery, no drift
// One engine; one thread stalls once for stall_ms at 0.6 s. Checks: the silence the stall inserted <= stall + 2 periods;
// from 0.45 s after the stall to the end: device rate, no silence (A/V offset flat), and the A/V line's "silence inserted
// since the movie" equals the port's total (the stats see the same hole).
static int run_stall_case(EngCfg cfg) {
    Eng e;
    eng_open(&e, &cfg);
    pthread_mutex_lock(&g_video_mu);
    g_video =
        (Nps5VideoSnap){.decoders = 1, .movie_id = 0x5eed, .movie_packets = 1, .movie_shown = 1, .w = 1920, .h = 1080};
    pthread_mutex_unlock(&g_video_mu);
    char text[16384];
    ps4_audio_stats_format(text, sizeof text); // anchors the A/V line at the start
    double t0 = now_s();
    eng_start(&e, t0);
    const double at = cfg.stall_at_s, st = cfg.stall_ms / 1000.0, rec = at + st + 0.45, end = rec + 1.0;
    wait_until(t0, at - 0.15);
    Ps4AudioPortStats a, b, c;
    port_stats(e.a.handle, &a);
    wait_until(t0, rec);
    port_stats(e.a.handle, &b);
    wait_until(t0, end);
    port_stats(e.a.handle, &c);
    ps4_audio_stats_format(text, sizeof text);
    eng_stop(&e);
    double hole = (double)(b.underrun_frames - a.underrun_frames) / 48.0;
    double after = (double)(c.underrun_frames - b.underrun_frames) / 48.0;
    double total = (double)c.underrun_frames / 48.0;
    double rate = eng_rate(&e, rec, end), want = dev_rate(cfg.grain);
    double av = -1;
    const char *l = strstr(text, "av: movie 0x5eed");
    if (l) {
        const char *f = strstr(l, "guest audio, ");
        if (f) sscanf(f + 13, "%lf", &av);
    }
    printf("    %s stall %d ms: hole %.1f ms, after recovery %.1f ms silence, %.1f/s of %.1f, A/V line %.0f ms (port "
           "total %.0f)\n",
           cfg.stall_where == 1 ? "render" : "push", cfg.stall_ms, hole, after, rate, want, av, total);
    CHECK(hole <= cfg.stall_ms + 2 * 512 / 48.0 + 1.0, "hole %.1f ms for a %d ms stall", hole, cfg.stall_ms);
    CHECK(after <= 512 / 48.0 + 0.5, "silence after recovery %.1f ms (audio keeps drifting)", after);
    CHECK(fabs(rate - want) < 0.07 * want, "rate after recovery %.1f, want %.1f", rate, want);
    CHECK(av >= 0 && fabs(av - total) < 1.0, "A/V line %.1f ms vs port %.1f ms", av, total);
    CHECK(e.bad_levels == 0, "bad queue levels");
    return fails;
}

// ------------------------------------------------------------------------------ case: frame wakes stop
static int run_frame_stop_case(int expect_running) {
    EngCfg cfg = {.grain = 1024, .depth = 4, .fps = 10, .frame_stop_s = 0.6};
    Eng e;
    eng_open(&e, &cfg);
    double t0 = now_s();
    eng_start(&e, t0);
    wait_until(t0, 1.8);
    eng_stop(&e);
    double before = eng_rate(&e, 0.2, 0.6), after = eng_rate(&e, 0.9, 1.8), want = dev_rate(1024);
    printf("    frames until 0.6 s: %.1f/s with frames, %.1f/s after they stop (device %.1f)\n", before, after, want);
    if (expect_running) {
        CHECK(fabs(after - want) < 0.07 * want, "after the frames stop: %.1f/s", after);
    } else {
        CHECK(after < 0.05 * want, "switch off: the engine should stall once the frames stop (%.1f/s)", after);
    }
    return fails;
}

// ------------------------------------------------------------------------------ integrity (device output) checks
// Reads the PS4_AUDIO_DUMP WAV of this process (written by its writer thread) and checks, per channel used as a tag, that
// the non-zero frames are exact seq codes, never decreasing, every grain 1..n present exactly `grain` times, none beyond n.
static int verify_dump(const char *path, int chan, uint32_t grain, uint64_t n, const char *what) {
    FILE *f = fopen(path, "rb");
    CHECK(f != NULL, "%s: no dump %s", what, path);
    if (!f) return fails;
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    fseek(f, 44, SEEK_SET);
    size_t frames = sz > 44 ? (size_t)(sz - 44) / 8 : 0;
    float *s = malloc(frames * 8 + 8);
    frames = fread(s, 8, frames, f);
    fclose(f);
    uint32_t *cnt = calloc(n + 2, sizeof(uint32_t));
    uint64_t last = 0, inexact = 0, backwards = 0, beyond = 0, nonzero = 0;
    for (size_t i = 0; i < frames; i++) {
        float v = s[i * 2 + chan];
        if (v == 0.0f) continue;
        nonzero++;
        double k = (double)v * 16384.0;
        uint64_t ki = (uint64_t)llround(k);
        if (fabs(k - (double)ki) > 1e-6 || ki == 0) {
            inexact++;
            continue;
        }
        if (ki < last) backwards++;
        last = ki;
        if (ki > n) {
            beyond++;
            continue;
        }
        cnt[ki]++;
    }
    uint64_t lost = 0, dup = 0, first_bad = 0;
    for (uint64_t k = 1; k <= n; k++) {
        if (cnt[k] < grain) {
            lost++;
            if (!first_bad) first_bad = k;
        }
        if (cnt[k] > grain) {
            dup++;
            if (!first_bad) first_bad = k;
        }
    }
    printf(
        "    %s: %zu frames in the dump, %llu tagged, grains 1..%llu: lost %llu, duplicated %llu, out of order %llu, "
        "inexact %llu, beyond %llu\n",
        what, frames, (unsigned long long)nonzero, (unsigned long long)n, (unsigned long long)lost,
        (unsigned long long)dup, (unsigned long long)backwards, (unsigned long long)inexact,
        (unsigned long long)beyond);
    CHECK(lost == 0 && dup == 0, "%s: grain %llu is %s (%u frames)", what, (unsigned long long)first_bad,
          cnt[first_bad] < grain ? "short" : "long", first_bad ? cnt[first_bad] : 0);
    CHECK(backwards == 0, "%s: positions not monotonic", what);
    CHECK(inexact == 0 && beyond == 0, "%s: foreign samples", what);
    free(cnt);
    free(s);
    return fails;
}

static void drain_and_flush(void) {
    sleep_s(0.25 / speed() + 0.1); // the device plays the rest of the ring; the dump writer flushes every 20 ms
}

// ------------------------------------------------------------------------------ fuzz: seeded timing, 10k grains
static int run_fuzz_case(uint64_t seed, uint64_t grains, int fps) {
    EngCfg cfg = {.grain = 256,
                  .depth = 4,
                  .tag = 1,
                  .jitter_us = 400,
                  .render_random = 1,
                  .seed = seed,
                  .max_grains = grains,
                  .fps = fps};
    Eng e;
    eng_open(&e, &cfg);
    double t0 = now_s();
    eng_start(&e, t0);
    // a third thread polls the queue level at random times: level + free == depth, never above it
    uint64_t polls = 0, bad = 0, r = seed + 7;
    GuestContext *pc = new_ctx();
    double limit = 45.0;
    while (now_s() - t0 < limit) {
        pthread_mutex_lock(&e.mu);
        uint64_t pushed = e.pushes;
        pthread_mutex_unlock(&e.mu);
        if (pushed >= grains) break;
        uint32_t level, avail;
        ao2_qlevel(&e.a, pc, &level, &avail);
        polls++;
        if (level + avail != cfg.depth || level > cfg.depth || avail > cfg.depth) bad++;
        usleep((useconds_t)(rng_next(&r) % 2000));
    }
    double el = now_s() - t0;
    eng_stop(&e);
    drain_and_flush();
    printf("    seed %llu: %llu grains pushed in %.1f s, %llu random polls, %llu engine polls without room\n",
           (unsigned long long)seed, (unsigned long long)e.pushes, el, (unsigned long long)polls,
           (unsigned long long)e.polls_avail0);
    CHECK(e.pushes == grains, "pushed %llu of %llu (stalled?)", (unsigned long long)e.pushes,
          (unsigned long long)grains);
    CHECK(bad == 0 && e.bad_levels == 0, "%llu + %llu bad queue levels", (unsigned long long)bad,
          (unsigned long long)e.bad_levels);
    Nps5Ao2CtxSnap snap[NPS5_AO2_SNAP_MAX];
    nps5_ao2_stats_snapshot(snap);
    // switch on: GetQueueLevel counts the advanced grains, so the engine can never overrun the 4 pending slots. The old rule
    // does not count them and can (printed, not failed: it is the old behaviour; the content still arrives intact because
    // the ports keep their queued PCM for the next advance).
    if (push_room())
        CHECK(snap[0].adv_dropped == 0, "%llu advanced grains dropped", (unsigned long long)snap[0].adv_dropped);
    else
        printf("    old rule: %llu advances found the 4 pending slots full\n", (unsigned long long)snap[0].adv_dropped);
    CHECK(snap[0].pushes == grains && snap[0].advances == grains, "ctx counters %llu/%llu",
          (unsigned long long)snap[0].pushes, (unsigned long long)snap[0].advances);
    verify_dump(getenv("PS4_AUDIO_DUMP"), 0, cfg.grain, grains, "device output");
    return fails;
}

// Two contexts tagged on separate channels, 1x speed: both streams intact in the mixed device output.
static int run_integrity2_case(void) {
    EngCfg c1 = {.grain = 1024, .depth = 4, .tag = 1}, c2 = {.grain = 512, .depth = 3, .tag = 2};
    Eng a, b;
    eng_open(&a, &c1);
    eng_open(&b, &c2);
    double t0 = now_s();
    eng_start(&a, t0);
    eng_start(&b, t0);
    wait_until(t0, 1.5);
    eng_stop(&a);
    eng_stop(&b);
    drain_and_flush();
    verify_dump(getenv("PS4_AUDIO_DUMP"), 0, 1024, a.pushes, "ctx 1 (left)");
    verify_dump(getenv("PS4_AUDIO_DUMP"), 1, 512, b.pushes, "ctx 2 (right)");
    return fails;
}

// ------------------------------------------------------------------------------ spec tests (PS5 semantics)
// a. a blocking push returns with room for the next grain (switch on), for grains 256/512/1024/2048/4096 (4096: two
//    legacy outputs per push) and queue depths 1/2/4; level + free == depth on every answer.
static int spec_push_return(void) {
    const uint32_t grains[] = {256, 512, 1024, 2048, 4096}, depths[] = {1, 2, 4};
    for (int gi = 0; gi < 5; gi++)
        for (int di = 0; di < 3; di++) {
            Ao2 a;
            uint32_t ch[1] = {2};
            ao2_open(&a, grains[gi], depths[di], 1, ch, 48000);
            uint64_t buf = galloc((size_t)grains[gi] * 8);
            double phase = 0;
            int bad = 0;
            for (int i = 0; i < 12; i++) {
                ao2_render(&a, a.c, &buf, 0, 0, &phase);
                if (call(a.c, shim_sceAudioOut2ContextPush, a.ctxh, 1, 0, 0)) abort();
                uint32_t level, avail;
                ao2_qlevel(&a, a.c, &level, &avail);
                if (avail < 1 || level + avail != depths[di]) bad++;
            }
            CHECK(bad == 0, "grain %u depth %u: %d pushes returned without a free slot", grains[gi], depths[di], bad);
            call(a.c, shim_sceAudioOut2ContextDestroy, a.ctxh, 0, 0, 0); // at most 8 contexts live
        }
    return fails;
}

// b. GetQueueLevel counts advanced-but-unpushed grains (switch on): free goes min(room, depth), -1 per advance, 0 floor;
//    a fifth advance is dropped (4 pending at most) and counted; pushes give the slots back.
static int spec_qlevel_counts_advanced(void) {
    Ao2 a;
    uint32_t ch[1] = {2};
    ao2_open(&a, 1024, 4, 1, ch, 48000);
    sleep_s(0.1);
    uint32_t level, avail, prev;
    ao2_qlevel(&a, a.c, &level, &prev);
    CHECK(prev == 3 && level == 1, "empty ring of 3 grains, depth 4: level %u free %u (want 1, 3)", level, prev);
    for (int i = 1; i <= 5; i++) {
        call(a.c, shim_sceAudioOut2ContextAdvance, a.ctxh, 0, 0, 0);
        ao2_qlevel(&a, a.c, &level, &avail);
        uint32_t want = i >= 3 ? 0 : 3 - (uint32_t)i;
        CHECK(avail == want && level + avail == 4, "after %d advances: level %u free %u (want free %u)", i, level,
              avail, want);
    }
    Nps5Ao2CtxSnap snap[NPS5_AO2_SNAP_MAX];
    nps5_ao2_stats_snapshot(snap);
    CHECK(snap[0].nadv == 4 && snap[0].adv_dropped == 1, "pending %u (want 4), dropped %llu (want 1)", snap[0].nadv,
          (unsigned long long)snap[0].adv_dropped);
    return fails;
}

// c. non-blocking push: never waits (switch on or off); QUEUE_FULL when no slot; d. full/empty edges.
static int spec_nonblocking_edges(void) {
    Ao2 a;
    uint32_t ch[1] = {2};
    ao2_open(&a, 1024, 4, 1, ch, 48000);
    sleep_s(0.1);
    int ok = 0, full = 0;
    double worst = 0;
    for (int i = 0; i < 8; i++) {
        double t = now_s();
        int32_t r = call(a.c, shim_sceAudioOut2ContextPush, a.ctxh, 0, 0, 0);
        double d = now_s() - t;
        if (d > worst) worst = d;
        if (r == 0)
            ok++;
        else if (r == AO2_QUEUE_FULL) {
            full++;
            break;
        } else
            CHECK(0, "non-blocking push returned 0x%x", (unsigned)r);
    }
    uint32_t level, avail;
    ao2_qlevel(&a, a.c, &level, &avail);
    CHECK(ok == 3 && full == 1, "accepted %d (want 3 = the ring), refused %d", ok, full);
    CHECK(worst < 0.004, "a non-blocking push took %.1f ms", worst * 1000);
    CHECK(avail == 0 && level == 4, "full: level %u free %u", level, avail);
    sleep_s(0.2);
    ao2_qlevel(&a, a.c, &level, &avail);
    CHECK(avail == 3 && level == 1, "drained: level %u free %u (want 1, 3)", level, avail);
    // a depth below the ring room caps the free slots
    Ao2 b;
    ao2_open(&b, 1024, 2, 1, ch, 48000);
    sleep_s(0.05);
    ao2_qlevel(&b, b.c, &level, &avail);
    CHECK(avail == 2 && level == 0, "depth 2, empty: level %u free %u", level, avail);
    return fails;
}

// e. a context destroyed while another thread is blocked in its push: the push returns, later calls say INVALID_HANDLE.
typedef struct {
    Ao2 *a;
    GuestContext *c;
    volatile int done;
    double took;
} Blocked;
static void *blocked_pusher(void *arg) {
    Blocked *b = arg;
    double t = now_s();
    for (int i = 0; i < 6; i++)
        call(b->c, shim_sceAudioOut2ContextPush, b->a->ctxh, 1, 0, 0); // the 4th onwards blocks
    b->took = now_s() - t;
    b->done = 1;
    return NULL;
}
static int spec_destroy_while_blocked(void) {
    Ao2 a;
    uint32_t ch[1] = {2};
    ao2_open(&a, 2048, 4, 1, ch, 48000); // 42.7 ms grains: six pushes need > 120 ms
    Blocked b = {.a = &a, .c = new_ctx()};
    pthread_t t;
    pthread_create(&t, NULL, blocked_pusher, &b);
    sleep_s(0.03);
    double t0 = now_s();
    CHECK(call(a.c, shim_sceAudioOut2ContextDestroy, a.ctxh, 0, 0, 0) == 0, "destroy");
    for (int i = 0; i < 100 && !b.done; i++)
        sleep_s(0.005);
    double waited = now_s() - t0;
    CHECK(b.done, "the blocked push did not return after the destroy");
    if (b.done) pthread_join(t, NULL);
    CHECK(waited < 0.15, "the blocked thread returned %.0f ms after the destroy", waited * 1000);
    CHECK(call(a.c, shim_sceAudioOut2ContextPush, a.ctxh, 1, 0, 0) == AO2_INVALID_HANDLE, "push after destroy");
    uint64_t lv = galloc(4), av = galloc(4);
    CHECK(call(a.c, shim_sceAudioOut2ContextGetQueueLevel, a.ctxh, lv, av, 0) == AO2_INVALID_HANDLE,
          "queue level after destroy");
    return fails;
}

// f. two threads push blocking on one context: all grains arrive, in total at the device rate, the ring never overflows
//    (the device output carries every grain once: integrity check with per-thread tags is not possible on one port, so
//    the count and the absence of dropped audio are checked through the stats).
typedef struct {
    Ao2 *a;
    int n;
    double done_at;
} Pusher;
static void *pusher_main(void *arg) {
    Pusher *p = arg;
    GuestContext *c = new_ctx();
    for (int i = 0; i < p->n; i++)
        call(c, shim_sceAudioOut2ContextPush, p->a->ctxh, 1, 0, 0);
    p->done_at = now_s();
    return NULL;
}
static int spec_two_pushers(void) {
    Ao2 a;
    uint32_t ch[1] = {2};
    ao2_open(&a, 512, 4, 1, ch, 48000);
    Pusher p1 = {.a = &a, .n = 60}, p2 = {.a = &a, .n = 60};
    pthread_t t1, t2;
    double t0 = now_s();
    pthread_create(&t1, NULL, pusher_main, &p1);
    pthread_create(&t2, NULL, pusher_main, &p2);
    pthread_join(t1, NULL);
    pthread_join(t2, NULL);
    double el = (p1.done_at > p2.done_at ? p1.done_at : p2.done_at) - t0;
    Ps4AudioPortStats st;
    port_stats(a.handle, &st);
    double want = 120 * 512 / 48000.0; // 1.28 s, minus what the queue holds
    printf("    120 grains from two threads in %.2f s (%.2f s of audio), outputs %llu\n", el, want,
           (unsigned long long)st.outputs);
    CHECK(st.outputs == 120, "outputs %llu", (unsigned long long)st.outputs);
    CHECK(el > want - 0.12 && el < want + 0.15, "took %.2f s for %.2f s of audio", el, want);
    return fails;
}

// ------------------------------------------------------------------------------ stats exactness
static int stats_exact(void) {
    char text[16384];
    Ao2 a;
    uint32_t ch[2] = {2, 8};
    ao2_open(&a, 1024, 4, 2, ch, 48000);
    ps4_audio_stats_format(text, sizeof text);
    // 3 advances with no PCM set: 2 ports starved each
    for (int i = 0; i < 3; i++)
        call(a.c, shim_sceAudioOut2ContextAdvance, a.ctxh, 0, 0, 0);
    // one grain of 2.5 on the stereo port: 2 x 1024 samples over full scale after the 0.5 master gain
    uint64_t bufs[1] = {galloc(1024 * 8)};
    for (int k = 0; k < 2048; k++)
        ((float *)H(bufs[0]))[k] = 2.5f;
    uint64_t cell = galloc(8), attrs = galloc(24);
    *(uint64_t *)H(cell) = bufs[0];
    memset(H(attrs), 0, 24);
    *(uint64_t *)((uint8_t *)H(attrs) + 8) = cell;
    *(uint64_t *)((uint8_t *)H(attrs) + 16) = 8;
    call(a.c, shim_sceAudioOut2PortSetAttributes, a.port[0], attrs, 1, 0);
    call(a.c, shim_sceAudioOut2ContextAdvance, a.ctxh, 0, 0, 0); // port 0 has data, port 1 starved
    // 4 blocking pushes (the 4th waits for room), then 5 polls while the ring is full
    for (int i = 0; i < 4; i++)
        call(a.c, shim_sceAudioOut2ContextPush, a.ctxh, 1, 0, 0);
    uint32_t level, avail;
    int full_polls = 0;
    for (int i = 0; i < 5; i++) {
        ao2_qlevel(&a, a.c, &level, &avail);
        if (!avail) full_polls++;
    }
    ps4_audio_stats_format(text, sizeof text);
    unsigned long long pushes = 0, blocking = 0, adv = 0, polls = 0, noroom = 0, starved = 0, clips = 0;
    const char *l = strstr(text, "ao2 ctx 1 ");
    CHECK(l != NULL, "%s", text);
    if (l) {
        sscanf(strstr(l, "pushes ") + 7, "%llu", &pushes);
        sscanf(strstr(l, "blocking ") + 9, "%llu", &blocking);
        sscanf(strstr(l, "advances ") + 9, "%llu", &adv);
        sscanf(strstr(l, "queue-level polls ") + 18, "%llu", &polls);
        sscanf(strstr(l, "(no room ") + 9, "%llu", &noroom);
        sscanf(strstr(l, "starved port grains ") + 20, "%llu", &starved);
        sscanf(strstr(l, "mix clips ") + 10, "%llu", &clips);
    }
    printf("    pushes %llu blocking %llu advances %llu polls %llu no-room %llu starved %llu clips %llu\n", pushes,
           blocking, adv, polls, noroom, starved, clips);
    CHECK(pushes == 4 && blocking == 4 && adv == 4, "pushes/blocking/advances");
    CHECK(polls == 5 && noroom == (unsigned long long)full_polls, "polls %llu no-room %llu (seen %d)", polls, noroom,
          full_polls);
    CHECK(starved == 3 * 2 + 1, "starved %llu, want 7", starved);
    CHECK(clips == 2048, "clips %llu, want 2048", clips);
    unsigned long long grains = 0;
    const char *pl = strstr(text, "port 1 type 0 len 1024: grains ");
    CHECK(pl && sscanf(pl + 31, "%llu", &grains) == 1 && grains == 4, "legacy grains %llu\n%s", grains, text);
    return fails;
}

// ------------------------------------------------------------------------------ title-family smoke patterns
// Sony-engine style: one thread renders (sets the PCM) and pushes blocking, no event flag; must run at the device rate
// with the switch off and on.
static int family_single_thread(void) {
    Ao2 a;
    uint32_t ch[1] = {2};
    ao2_open(&a, 512, 4, 1, ch, 48000);
    uint64_t buf = galloc(512 * 8);
    double phase = 0, t0 = now_s(), warm = 0.3, end = 1.3;
    uint64_t in = 0;
    while (now_s() - t0 < end) {
        ao2_render(&a, a.c, &buf, 0, 0, &phase);
        call(a.c, shim_sceAudioOut2ContextPush, a.ctxh, 1, 0, 0);
        if (now_s() - t0 >= warm) in++;
    }
    double rate = in / (end - warm), want = dev_rate(512);
    printf("    single-thread blocking pusher: %.1f/s of %.1f\n", rate, want);
    CHECK(fabs(rate - want) < 0.07 * want, "rate %.1f", rate);
    return fails;
}
// Timer-polled non-blocking pusher (every 4 ms: GetQueueLevel, then that many SetAttributes + non-blocking pushes).
static int family_polled_nonblocking(void) {
    Ao2 a;
    uint32_t ch[1] = {2};
    ao2_open(&a, 1024, 4, 1, ch, 48000);
    uint64_t buf = galloc(1024 * 8);
    double phase = 0, t0 = now_s(), warm = 0.3, end = 1.5;
    uint64_t in = 0, full = 0;
    while (now_s() - t0 < end) {
        uint32_t level, avail;
        ao2_qlevel(&a, a.c, &level, &avail);
        for (uint32_t i = 0; i < avail; i++) {
            ao2_render(&a, a.c, &buf, 0, 0, &phase);
            int32_t r = call(a.c, shim_sceAudioOut2ContextPush, a.ctxh, 0, 0, 0);
            if (r == AO2_QUEUE_FULL) {
                full++;
                break;
            }
            if (now_s() - t0 >= warm) in++;
        }
        usleep(4000);
    }
    double rate = in / (end - warm), want = dev_rate(1024);
    printf("    polled non-blocking pusher: %.1f/s of %.1f (%llu queue-full answers)\n", rate, want,
           (unsigned long long)full);
    CHECK(fabs(rate - want) < 0.07 * want, "rate %.1f", rate);
    return fails;
}
// Polled blocking pusher (render when GetQueueLevel says free, else sleep 2 ms).
static int family_polled_blocking(void) {
    Ao2 a;
    uint32_t ch[1] = {8};
    ao2_open(&a, 1024, 4, 1, ch, 48000);
    uint64_t buf = galloc(1024 * 32);
    double phase = 0, t0 = now_s(), warm = 0.3, end = 1.5;
    uint64_t in = 0;
    while (now_s() - t0 < end) {
        uint32_t level, avail;
        ao2_qlevel(&a, a.c, &level, &avail);
        if (!avail) {
            usleep(2000);
            continue;
        }
        ao2_render(&a, a.c, &buf, 0, 0, &phase);
        call(a.c, shim_sceAudioOut2ContextPush, a.ctxh, 1, 0, 0);
        if (now_s() - t0 >= warm) in++;
    }
    double rate = in / (end - warm), want = dev_rate(1024);
    printf("    polled blocking pusher: %.1f/s of %.1f\n", rate, want);
    CHECK(fabs(rate - want) < 0.07 * want, "rate %.1f", rate);
    return fails;
}

// ------------------------------------------------------------------------------ driver
typedef struct {
    char name[160];
    int kind; // 0 rate, 1 stall, 2 frame stop, 3 fuzz, 4 integrity2, 5 fn
    RateCase rc;
    EngCfg cfg;
    int arg;
    uint64_t seed, grains;
    int (*fn)(void);
    const char *env[12];
    char dump[64]; // "dump": PS4_AUDIO_DUMP in the case's temp dir
} Case;

static Case g_cases[256];
static int g_ncases;
static const char *g_tmp;

static Case *add(const char *name, int kind) {
    Case *c = &g_cases[g_ncases++];
    memset(c, 0, sizeof *c);
    snprintf(c->name, sizeof c->name, "%s", name);
    c->kind = kind;
    return c;
}
static void set_env(Case *c, const char *const *kv) {
    int i = 0;
    for (; kv[i]; i++)
        c->env[i] = kv[i];
    c->env[i] = NULL;
}

static const char *const E_ON[] = {
    "NPS5_AUDIO_NULL", "1", "NPS5_AO2_PUSH_ROOM", "1", "NPS5_AUDIO_STATS", "1", "NPS5_AUDIO_STATS_MS", "600000", NULL};
static const char *const E_OFF[] = {"NPS5_AUDIO_NULL", "1", "NPS5_AUDIO_STATS", "1", "NPS5_AUDIO_STATS_MS",
                                    "600000",          NULL};
static const char *const E_MUTE_ON[] = {"PS4_AUDIO_MUTE", "1", "NPS5_AO2_PUSH_ROOM", "1", NULL};
static const char *const E_MUTE_OFF[] = {"PS4_AUDIO_MUTE", "1", NULL};
static const char *const E_FUZZ_ON[] = {"NPS5_AUDIO_NULL",
                                        "1",
                                        "NPS5_AUDIO_NULL_SPEED",
                                        "8",
                                        "NPS5_AO2_PUSH_ROOM",
                                        "1",
                                        "NPS5_AUDIO_STATS",
                                        "1",
                                        "NPS5_AUDIO_STATS_MS",
                                        "600000",
                                        NULL};
static const char *const E_FUZZ_OFF[] = {
    "NPS5_AUDIO_NULL", "1", "NPS5_AUDIO_NULL_SPEED", "8", "NPS5_AUDIO_STATS", "1", "NPS5_AUDIO_STATS_MS",
    "600000",          NULL};

static void build_cases(void) {
    char nm[160];
    // (1) the Wwise model across grain sizes, channel layouts, queue depths and port rates; switch on: device rate
    const uint32_t grains[] = {256, 512, 1024, 2048}, depths[] = {1, 2, 4}, layouts[] = {1, 2, 8};
    for (int g = 0; g < 4; g++)
        for (int d = 0; d < 3; d++)
            for (int l = 0; l < 3; l++) {
                snprintf(nm, sizeof nm, "wwise on: grain %u depth %u %uch%s", grains[g], depths[d], layouts[l],
                         (g + d + l) % 3 == 0 ? " port 44100 Hz" : "");
                Case *c = add(nm, 0);
                c->rc = (RateCase){.n = 1, .secs = 1.2, .warm = 0.3, .expect = 1};
                c->rc.cfg[0] = (EngCfg){.grain = grains[g],
                                        .depth = depths[d],
                                        .nports = 1,
                                        .ch = {layouts[l]},
                                        .port_freq = (g + d + l) % 3 == 0 ? 44100 : 48000};
                set_env(c, E_ON);
            }
    // grain 4096: two legacy outputs per push
    {
        Case *c = add("wwise on: grain 4096 (two outputs per push) depth 4 2ch", 0);
        c->rc = (RateCase){.n = 1, .secs = 1.6, .warm = 0.4, .expect = 1};
        c->rc.cfg[0] = (EngCfg){.grain = 4096, .depth = 4};
        set_env(c, E_ON);
    }
    // several ports per context, several contexts at once
    {
        Case *c = add("wwise on: 1 context, 3 ports (8ch + 2ch + 1ch)", 0);
        c->rc = (RateCase){.n = 1, .secs = 1.2, .warm = 0.3, .expect = 1};
        c->rc.cfg[0] = (EngCfg){.grain = 1024, .depth = 4, .nports = 3, .ch = {8, 2, 1}};
        set_env(c, E_ON);
        c = add("wwise on: 2 contexts (1024/4 + 512/3)", 0);
        c->rc = (RateCase){.n = 2, .secs = 1.2, .warm = 0.3, .expect = 1};
        c->rc.cfg[0] = (EngCfg){.grain = 1024, .depth = 4, .nports = 2, .ch = {8, 2}};
        c->rc.cfg[1] = (EngCfg){.grain = 512, .depth = 3, .nports = 1, .ch = {2}};
        set_env(c, E_ON);
        c = add("wwise on: 3 contexts (1024/4 + 512/3 + 256/2), 1-3 ports each", 0);
        c->rc = (RateCase){.n = 3, .secs = 1.2, .warm = 0.3, .expect = 1};
        c->rc.cfg[0] = (EngCfg){.grain = 1024, .depth = 4, .nports = 3, .ch = {8, 2, 1}};
        c->rc.cfg[1] = (EngCfg){.grain = 512, .depth = 3, .nports = 2, .ch = {2, 2}};
        c->rc.cfg[2] = (EngCfg){.grain = 256, .depth = 2, .nports = 1, .ch = {1}};
        set_env(c, E_ON);
    }
    // (1b) game frame rates 5..60 fps, switch off and on
    const int fpss[] = {5, 10, 20, 30, 60};
    for (int f = 0; f < 5; f++) {
        snprintf(nm, sizeof nm, "wwise on: %d fps frame wakes", fpss[f]);
        Case *c = add(nm, 0);
        c->rc = (RateCase){.n = 1, .secs = 1.4, .warm = 0.4, .expect = 1};
        c->rc.cfg[0] = (EngCfg){.grain = 1024, .depth = 4, .fps = fpss[f]};
        set_env(c, E_ON);
        snprintf(nm, sizeof nm, "wwise off (old rule): %d fps frame wakes%s", fpss[f],
                 fpss[f] <= 10 ? " -> holes" : "");
        c = add(nm, 0);
        c->rc = (RateCase){.n = 1, .secs = 1.4, .warm = 0.4, .expect = fpss[f] <= 10 ? 3 : 0};
        c->rc.cfg[0] = (EngCfg){.grain = 1024, .depth = 4, .fps = fpss[f]};
        set_env(c, E_OFF);
    }
    {
        Case *c = add("wwise off (old rule): no frame wakes -> stall", 0);
        c->rc = (RateCase){.n = 1, .secs = 1.0, .warm = 0.3, .expect = 2};
        c->rc.cfg[0] = (EngCfg){.grain = 1024, .depth = 4};
        set_env(c, E_OFF);
    }
    // (1c) injected stalls in either thread, switch on
    const int stalls[] = {40, 85, 200};
    for (int s = 0; s < 3; s++)
        for (int w = 1; w <= 2; w++) {
            snprintf(nm, sizeof nm, "wwise on: %s thread stalls %d ms -> bounded hole, no drift",
                     w == 1 ? "render" : "push", stalls[s]);
            Case *c = add(nm, 1);
            c->cfg = (EngCfg){
                .grain = 1024, .depth = 4, .stall_where = w, .stall_ms = stalls[s], .stall_at_s = 0.6, .fps = 30};
            set_env(c, E_ON);
        }
    // (1d) frame wakes stop
    {
        Case *c = add("wwise on: frame wakes stop -> keeps running", 2);
        c->arg = 1;
        set_env(c, E_ON);
        c = add("wwise off (old rule): frame wakes stop -> stalls", 2);
        c->arg = 0;
        set_env(c, E_OFF);
    }
    // (1e) no device
    {
        Case *c = add("wwise on, no device: keeps running", 0);
        c->rc = (RateCase){.n = 1, .secs = 1.4, .warm = 0.4, .expect = 4};
        c->rc.cfg[0] = (EngCfg){.grain = 1024, .depth = 4};
        set_env(c, E_MUTE_ON);
        c = add("wwise off (old rule), no device: stalls", 0);
        c->rc = (RateCase){.n = 1, .secs = 1.0, .warm = 0.3, .expect = 2};
        c->rc.cfg[0] = (EngCfg){.grain = 1024, .depth = 4};
        set_env(c, E_MUTE_OFF);
    }
    // (2) spec tests
    struct {
        const char *n;
        int (*f)(void);
    } spec[] = {
        {"spec: blocking push returns with a free slot (grains 256..4096, depths 1/2/4)", spec_push_return},
        {"spec: GetQueueLevel counts advanced-not-pushed grains, 4 pending max", spec_qlevel_counts_advanced},
        {"spec: non-blocking push never waits, QUEUE_FULL at full; full/empty edges", spec_nonblocking_edges},
        {"spec: context destroyed while a push blocks", spec_destroy_while_blocked},
        {"spec: two threads pushing blocking on one context", spec_two_pushers},
        {"stats: exact AudioOut2 counters", stats_exact},
    };
    for (size_t i = 0; i < sizeof spec / sizeof spec[0]; i++) {
        Case *c = add(spec[i].n, 5);
        c->fn = spec[i].f;
        set_env(c, E_ON);
    }
    {
        Case *c = add("spec (old rule): non-blocking push and full/empty edges unchanged", 5);
        c->fn = spec_nonblocking_edges;
        set_env(c, E_OFF);
    }
    // (4) fuzz: seeded timing, 10k grains through the real pacing paths (headless clock x8), device output verified
    const uint64_t seeds[] = {1, 2, 3, 4};
    for (int i = 0; i < 4; i++) {
        snprintf(nm, sizeof nm, "fuzz on: seed %llu, 2500 grains, random timing, output intact",
                 (unsigned long long)seeds[i]);
        Case *c = add(nm, 3);
        c->seed = seeds[i];
        c->grains = 2500;
        c->arg = 0;
        snprintf(c->dump, sizeof c->dump, "dump");
        set_env(c, E_FUZZ_ON);
    }
    {
        Case *c = add("fuzz off (old rule) + random frame wakes: seed 9, 1500 grains, output intact", 3);
        c->seed = 9;
        c->grains = 1500;
        c->arg = 240; // frame wakes per second (x8 clock)
        snprintf(c->dump, sizeof c->dump, "dump");
        set_env(c, E_FUZZ_OFF);
        c = add("integrity: two contexts on separate channels, both streams intact", 4);
        snprintf(c->dump, sizeof c->dump, "dump");
        set_env(c, E_ON);
    }
    // (5) title-family smoke patterns, switch off and on
    struct {
        const char *n;
        int (*f)(void);
    } fam[] = {
        {"family single-thread render + blocking push (Sony engine style)", family_single_thread},
        {"family timer-polled non-blocking pusher", family_polled_nonblocking},
        {"family polled blocking pusher", family_polled_blocking},
    };
    for (size_t i = 0; i < sizeof fam / sizeof fam[0]; i++)
        for (int on = 0; on <= 1; on++) {
            snprintf(nm, sizeof nm, "%s, switch %s", fam[i].n, on ? "on" : "off");
            Case *c = add(nm, 5);
            c->fn = fam[i].f;
            set_env(c, on ? E_ON : E_OFF);
        }
}

static int run_case(Case *c, int idx) {
    for (int i = 0; c->env[i]; i += 2)
        setenv(c->env[i], c->env[i + 1], 1);
    char dir[700], path[800];
    snprintf(dir, sizeof dir, "%s/case%03d", g_tmp, idx);
    mkdir(dir, 0755);
    if (c->dump[0]) {
        snprintf(path, sizeof path, "%s/%s.wav", dir, c->dump);
        setenv("PS4_AUDIO_DUMP", path, 1);
    }
    g_mem = calloc(1, ARENA);
    switch (c->kind) {
        case 0: return run_rate_case(&c->rc);
        case 1: return run_stall_case(c->cfg);
        case 2: return run_frame_stop_case(c->arg);
        case 3: return run_fuzz_case(c->seed, c->grains, c->arg);
        case 4: return run_integrity2_case();
        default: return c->fn();
    }
}

int main(int argc, char **argv) {
    char tmp[] = "/tmp/audio_wwise_unit.XXXXXX";
    const char *td = getenv("TMPDIR");
    static char tmpl[700];
    snprintf(tmpl, sizeof tmpl, "%s/audio_wwise_unit.XXXXXX", td && *td ? td : "/tmp");
    g_tmp = mkdtemp(tmpl);
    if (!g_tmp) g_tmp = mkdtemp(tmp);
    build_cases();
    const char *only = argc > 1 ? argv[1] : NULL; // optional substring filter
    int jobs = getenv("AWU_JOBS") ? atoi(getenv("AWU_JOBS")) : 6;
    if (jobs < 1) jobs = 1;
    // fuzz cases run alone (they load the CPU at x8 speed); the rest up to `jobs` at a time
    pid_t pid[256] = {0};
    int status[256], done = 0, running = 0, failed = 0, selected = 0;
    double t0 = now_s();
    int order[256], no = 0;
    for (int i = 0; i < g_ncases; i++)
        if (!only || strstr(g_cases[i].name, only)) order[no++] = i;
    selected = no;
    int next = 0, heavy_running = 0;
    while (done < no) {
        while (next < no && running < jobs && !heavy_running) {
            int i = order[next];
            int heavy = g_cases[i].kind == 3;
            if (heavy && running > 0) break;
            fflush(NULL);
            char outp[800];
            snprintf(outp, sizeof outp, "%s/case%03d.out", g_tmp, i);
            pid_t p = fork();
            if (p == 0) {
                freopen(outp, "w", stdout);
                freopen(outp, "a", stderr);
                alarm(60);
                int rc = run_case(&g_cases[i], i);
                fflush(NULL);
                _exit(rc ? 1 : 0);
            }
            pid[i] = p;
            running++;
            next++;
            if (heavy) {
                heavy_running = 1;
                break;
            }
        }
        int st = 0;
        pid_t w = wait(&st);
        if (w <= 0) break;
        for (int k = 0; k < no; k++) {
            int i = order[k];
            if (pid[i] != w) continue;
            status[i] = st;
            if (g_cases[i].kind == 3) heavy_running = 0;
            running--;
            done++;
            int ok = WIFEXITED(st) && WEXITSTATUS(st) == 0;
            if (!ok) failed++;
            printf("%s %s%s\n", ok ? "ok  " : "FAIL", g_cases[i].name,
                   WIFSIGNALED(st) ? (WTERMSIG(st) == SIGALRM ? " (watchdog: hung)" : " (crashed)") : "");
            char outp[800], line[1024];
            snprintf(outp, sizeof outp, "%s/case%03d.out", g_tmp, i);
            FILE *f = fopen(outp, "r");
            while (f && fgets(line, sizeof line, f))
                if (!strncmp(line, "    ", 4) && (!ok || getenv("AWU_VERBOSE") || strstr(line, "FAIL")))
                    fputs(line, stdout);
                else if (!ok && strncmp(line, "[AudioOut]", 10) && strncmp(line, "[audiostats]", 12) &&
                         strncmp(line, "[ao2]", 5))
                    fputs(line, stdout);
            if (f) fclose(f);
            fflush(stdout);
        }
    }
    (void)status;
    printf("audio_wwise_unit: %d case(s), %d failed, %.1f s\n", selected, failed, now_s() - t0);
    if (!failed && !getenv("AWU_KEEP")) {
        char cmd[800];
        snprintf(cmd, sizeof cmd, "rm -rf '%s'", g_tmp);
        if (system(cmd)) {
        }
    } else {
        printf("case outputs kept in %s\n", g_tmp);
    }
    return failed ? 1 : 0;
}
