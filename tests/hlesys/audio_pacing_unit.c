// Host unit test of AudioOut2 pacing (NPS5_AO2_PUSH_ROOM) and of the NPS5_AUDIO_STATS counters (ps4_audioout.c,
// nps5_audioout2.c). Built by tools/audio_pacing_unit.sh: a fake GuestContext per thread over one malloc'ed arena, the
// shims called directly, the headless clock device (NPS5_AUDIO_NULL) or no device (PS4_AUDIO_MUTE). No guest code runs,
// nothing is played. Every case runs in its own child process (the switches are read once).
//
// The pacing cases model the sound engine of the title that showed the fault (Wwise's PS5 sink, read from the lifted
// code): AK::AudioOutThread waits on a semaphore, pushes one grain (blocking) and sets the event flag of AK::EventManager;
// EventManager waits on that flag with no timeout, asks sceAudioOut2ContextGetQueueLevel for the free slots, and for each
// one renders a grain (PortSetAttributes with the PCM pointer), advances the context and signals the semaphore. The model
// does not render for slots its push thread still has to fill (grains signalled but not pushed yet): the title's push
// thread was never seen blocked in a push (macOS `sample` of the runs), so the engine never had more in flight than the
// queue had room for. Optional: a "game frame" that also sets the flag every 100 ms (RenderAudio at 10 fps).
#include "recomp_runtime.h"
#include "nps5_avstats.h"
#include "nps5_diag.h"
#include "ps4_audioout_internal.h"
#include <assert.h>
#include <math.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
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

// The A/V line's video source: a fake movie (the weak fallback in ps4_audioout.c is replaced by this definition).
static Nps5VideoSnap g_fake_video;
static pthread_mutex_t g_fake_mu = PTHREAD_MUTEX_INITIALIZER;
int nps5_vp9host_av_snapshot(Nps5VideoSnap *out) {
    pthread_mutex_lock(&g_fake_mu);
    *out = g_fake_video;
    pthread_mutex_unlock(&g_fake_mu);
    return out->decoders != 0;
}

#define SHIM(n) void shim_##n(GuestContext *)
SHIM(sceAudioOut2Initialize);
SHIM(sceAudioOut2UserCreate);
SHIM(sceAudioOut2ContextResetParam);
SHIM(sceAudioOut2ContextCreate);
SHIM(sceAudioOut2ContextPush);
SHIM(sceAudioOut2ContextAdvance);
SHIM(sceAudioOut2ContextGetQueueLevel);
SHIM(sceAudioOut2PortCreate);
SHIM(sceAudioOut2PortSetAttributes);

#define ARENA (16ULL << 20)
static uint8_t *g_mem;
static uint64_t g_bump = 0x100000;
static pthread_mutex_t g_alloc_mu = PTHREAD_MUTEX_INITIALIZER;
static uint64_t galloc(size_t n) {
    pthread_mutex_lock(&g_alloc_mu);
    uint64_t r = g_bump;
    g_bump += (n + 63) & ~63ULL;
    pthread_mutex_unlock(&g_alloc_mu);
    return r;
}
#define H(a) ((void *)(g_mem + (a)))

// One fake guest thread context each (own stack pointer), all over the same arena.
static GuestContext *new_ctx(uint64_t stack) {
    GuestContext *c = calloc(1, sizeof *c);
    c->mem_base = g_mem;
    c->mem_size = ARENA;
    c->rsp = stack;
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

// ------------------------------------------------------------------------------ the sound-engine model
#define GRAIN 1024u
typedef struct {
    GuestContext *em, *aot, *frame;
    uint64_t ctxh, port;
    uint64_t level, avail, attrs, cell, pcm[8];
    int pcm_next;
    double phase;
    pthread_mutex_t mu;
    pthread_cond_t cv;
    int flag, sema, stop;
    uint64_t pushes, renders, polls_avail0;
    double push_t[4096];
} Engine;

static void eng_set_flag(Engine *e) {
    pthread_mutex_lock(&e->mu);
    e->flag = 1;
    pthread_cond_broadcast(&e->cv);
    pthread_mutex_unlock(&e->mu);
}

// EventManager's render pass: as many grains as GetQueueLevel allows.
static void eng_render(Engine *e) {
    GuestContext *c = e->em;
    if (call(c, shim_sceAudioOut2ContextGetQueueLevel, e->ctxh, e->level, e->avail, 0)) abort();
    uint32_t avail = *(uint32_t *)H(e->avail);
    if (!avail) e->polls_avail0++;
    pthread_mutex_lock(&e->mu);
    uint32_t pending = (uint32_t)e->sema;
    pthread_mutex_unlock(&e->mu);
    avail = avail > pending ? avail - pending : 0;
    for (uint32_t i = 0; i < avail; i++) {
        uint64_t buf = e->pcm[e->pcm_next++ % 8];
        float *f = (float *)H(buf);
        for (uint32_t k = 0; k < GRAIN; k++) {
            float v = 0.5f * sinf((float)e->phase);
            e->phase += 2.0 * M_PI * 440.0 / 48000.0;
            f[k * 2] = f[k * 2 + 1] = v;
        }
        *(uint64_t *)H(e->cell) = buf;
        uint8_t *at = H(e->attrs);
        memset(at, 0, 24);
        *(uint64_t *)(at + 8) = e->cell;
        *(uint64_t *)(at + 16) = 8;
        if (call(c, shim_sceAudioOut2PortSetAttributes, e->port, e->attrs, 1, 0)) abort();
        if (call(c, shim_sceAudioOut2ContextAdvance, e->ctxh, 0, 0, 0)) abort();
        e->renders++;
        pthread_mutex_lock(&e->mu);
        e->sema++;
        pthread_cond_broadcast(&e->cv);
        pthread_mutex_unlock(&e->mu);
    }
}

static void *eng_em_main(void *arg) {
    Engine *e = arg;
    for (;;) {
        pthread_mutex_lock(&e->mu);
        while (!e->flag && !e->stop)
            pthread_cond_wait(&e->cv, &e->mu); // no timeout, as the engine
        int stop = e->stop;
        e->flag = 0;
        pthread_mutex_unlock(&e->mu);
        if (stop) return NULL;
        eng_render(e);
    }
}

static void *eng_aot_main(void *arg) {
    Engine *e = arg;
    for (;;) {
        pthread_mutex_lock(&e->mu);
        while (!e->sema && !e->stop)
            pthread_cond_wait(&e->cv, &e->mu);
        int stop = e->stop;
        if (!stop) e->sema--;
        pthread_mutex_unlock(&e->mu);
        if (stop) return NULL;
        if (call(e->aot, shim_sceAudioOut2ContextPush, e->ctxh, 1, 0, 0)) abort();
        if (e->pushes < 4096) e->push_t[e->pushes] = now_s();
        e->pushes++;
        eng_set_flag(e);
    }
}

static void *eng_frame_main(void *arg) {
    Engine *e = arg;
    for (;;) {
        usleep(100000);
        pthread_mutex_lock(&e->mu);
        int stop = e->stop;
        pthread_mutex_unlock(&e->mu);
        if (stop) return NULL;
        eng_set_flag(e);
    }
}

static void eng_open(Engine *e) {
    memset(e, 0, sizeof *e);
    pthread_mutex_init(&e->mu, NULL);
    pthread_cond_init(&e->cv, NULL);
    e->em = new_ctx(0x10000);
    e->aot = new_ctx(0x20000);
    GuestContext *c = e->em;
    uint64_t cpar = galloc(64), hctx = galloc(8), huser = galloc(8), pp = galloc(64), hport = galloc(8);
    if (call(c, shim_sceAudioOut2ContextResetParam, cpar, 0, 0, 0)) abort();
    uint32_t *cp = H(cpar);
    cp[0] = 16;
    cp[3] = 4;
    cp[4] = GRAIN; // max ports, queue depth 4, 1024-frame grains (the title's main context)
    if (call(c, shim_sceAudioOut2Initialize, 0, 0, 0, 0)) abort();
    if (call(c, shim_sceAudioOut2UserCreate, 0x10000000, huser, 0, 0)) abort();
    if (call(c, shim_sceAudioOut2ContextCreate, cpar, 0, 0, hctx)) abort();
    e->ctxh = *(uint64_t *)H(hctx);
    memset(H(pp), 0, 64);
    *(uint32_t *)((uint8_t *)H(pp) + 4) = 2u << 8; // stereo float
    *(uint32_t *)((uint8_t *)H(pp) + 8) = 48000;
    if (call(c, shim_sceAudioOut2PortCreate, e->ctxh, pp, hport, 0)) abort();
    e->port = *(uint64_t *)H(hport);
    e->level = galloc(4);
    e->avail = galloc(4);
    e->attrs = galloc(24);
    e->cell = galloc(8);
    for (int i = 0; i < 8; i++)
        e->pcm[i] = galloc(GRAIN * 8);
}

// The legacy port the context outputs to (the first port this process opened).
static void port_stats(Ps4AudioPortStats *st) {
    memset(st, 0, sizeof *st);
    if (ps4_audioout_port_stats(1, st)) abort();
}

// Runs the engine for `secs` (sink init = one render pass, as the engine's init does). Returns pushes per second over
// [warm, secs]; *at_end = the output port's counters at `secs` (before the engine stops and the ring drains).
static double eng_run(Engine *e, double secs, double warm, int frame_waker, Ps4AudioPortStats *at_end) {
    pthread_t em, aot, fr;
    eng_render(e); // the sink's init primes the free slots
    pthread_create(&em, NULL, eng_em_main, e);
    pthread_create(&aot, NULL, eng_aot_main, e);
    if (frame_waker) {
        e->frame = new_ctx(0x30000);
        pthread_create(&fr, NULL, eng_frame_main, e);
    }
    double t0 = now_s();
    usleep((useconds_t)(secs * 1e6));
    port_stats(at_end);
    pthread_mutex_lock(&e->mu);
    e->stop = 1;
    pthread_cond_broadcast(&e->cv);
    pthread_mutex_unlock(&e->mu);
    pthread_join(em, NULL);
    pthread_join(aot, NULL); // a push in progress returns within a grain
    if (frame_waker) pthread_join(fr, NULL);
    uint64_t in = 0;
    uint64_t n = e->pushes < 4096 ? e->pushes : 4096;
    for (uint64_t i = 0; i < n; i++)
        if (e->push_t[i] >= t0 + warm && e->push_t[i] < t0 + secs) in++;
    return (double)in / (secs - warm);
}

static const double RATE = 48000.0 / GRAIN; // 46.875 grains per second

static int fails;
#define CHECK(c, ...)                                                                                                  \
    do {                                                                                                               \
        if (!(c)) {                                                                                                    \
            printf("FAIL %s:%d %s: ", __FILE__, __LINE__, #c);                                                         \
            printf(__VA_ARGS__);                                                                                       \
            printf("\n");                                                                                              \
            fails++;                                                                                                   \
        }                                                                                                              \
    } while (0)

// switch off: the pushing thread returns as soon as its own grain fits, after which GetQueueLevel says "no room" with
// nothing in flight, and the engine stops. Without other wakes it stays stopped; with a 10 fps frame it renders only what
// fits per frame (3 grains = 64 ms of every 100 ms).
static int case_off(int frame_waker) {
    Engine e;
    eng_open(&e);
    Ps4AudioPortStats st;
    double rate = eng_run(&e, 1.6, 0.4, frame_waker, &st);
    char text[16384];
    ps4_audio_stats_format(text, sizeof text);
    printf("  off%s: %.1f pushes/s (rate %.2f), %llu underruns, %.0f ms silence, %llu polls without room\n",
           frame_waker ? " + 10 fps frame" : "", rate, RATE, (unsigned long long)st.underruns,
           st.underrun_frames / 48.0, (unsigned long long)e.polls_avail0);
    if (!frame_waker) {
        CHECK(rate < 2.0, "the chain should stall without the frame wake: %.1f/s", rate);
    } else {
        CHECK(rate > 0.45 * RATE && rate < 0.85 * RATE, "frame-paced rate %.1f/s, expected ~30/s", rate);
        CHECK(st.underrun_frames > 0.15 * 1.2 * 48000, "silence %.0f ms", st.underrun_frames / 48.0);
    }
    CHECK(e.polls_avail0 > 0, "no poll without room");
    CHECK(strstr(text, "[audiostats] ao2 ctx 1 (port 1, grain 1024, depth 4)") != NULL, "%s", text);
    return fails;
}

// switch on: the push returns once the next grain fits, the chain is self-sustaining at the device rate, frame or not.
static int case_on(int frame_waker) {
    Engine e;
    eng_open(&e);
    Ps4AudioPortStats st;
    double rate = eng_run(&e, 1.6, 0.4, frame_waker, &st);
    char text[16384];
    ps4_audio_stats_format(text, sizeof text);
    printf("  on%s%s: %.1f pushes/s (rate %.2f), %llu underruns, %.0f ms silence, %llu late, %llu polls without room\n",
           frame_waker ? " + 10 fps frame" : "", getenv("PS4_AUDIO_MUTE") ? " (no device)" : "", rate, RATE,
           (unsigned long long)st.underruns, st.underrun_frames / 48.0, (unsigned long long)st.late_outputs,
           (unsigned long long)e.polls_avail0);
    if (getenv("PS4_AUDIO_MUTE")) {
        // no device: the legacy wall-clock pacing (unchanged) restarts its schedule whenever a call comes late, so the
        // engine runs somewhat slow there; what matters is that it keeps running on its own
        CHECK(rate > 0.7 * RATE && rate < 1.02 * RATE, "rate %.2f/s without a device", rate);
    } else {
        CHECK(fabs(rate - RATE) < 0.06 * RATE, "rate %.2f/s, expected %.2f", rate, RATE);
    }
    // a loaded host may hold a thread for a few ms; allow one short underrun at most
    CHECK(st.underrun_frames <= 1024, "silence %.0f ms", st.underrun_frames / 48.0);
    if (getenv("NPS5_AUDIO_STATS")) CHECK(strstr(text, "[audiostats] port 1 type 0 len 1024") != NULL, "%s", text);
    return fails;
}

// switch on: GetQueueLevel counts advanced-but-unpushed grains, and a blocking push returns only once the next grain fits.
static int case_on_qlevel(void) {
    Engine e;
    eng_open(&e);
    usleep(100000);
    uint32_t a[3];
    for (int i = 0; i < 3; i++) {
        call(e.em, shim_sceAudioOut2ContextGetQueueLevel, e.ctxh, e.level, e.avail, 0);
        a[i] = *(uint32_t *)H(e.avail);
        CHECK(*(uint32_t *)H(e.level) + a[i] == 4, "level %u + free %u != depth 4", *(uint32_t *)H(e.level), a[i]);
        if (i < 2) call(e.em, shim_sceAudioOut2ContextAdvance, e.ctxh, 0, 0, 0);
    }
    CHECK(a[0] == 3 && a[1] == 2 && a[2] == 1, "free slots %u, %u, %u after 0, 1, 2 advances (want 3, 2, 1)", a[0],
          a[1], a[2]);
    double t0 = now_s();
    call(e.aot, shim_sceAudioOut2ContextPush, e.ctxh, 1, 0, 0);
    call(e.aot, shim_sceAudioOut2ContextPush, e.ctxh, 1, 0, 0);
    double t1 = now_s();
    call(e.aot, shim_sceAudioOut2ContextPush, e.ctxh, 1, 0, 0); // fills the ring: returns once a grain has played out
    double t2 = now_s();
    call(e.em, shim_sceAudioOut2ContextGetQueueLevel, e.ctxh, e.level, e.avail, 0);
    CHECK(t1 - t0 < 0.005, "two pushes into an empty ring took %.1f ms", (t1 - t0) * 1000);
    CHECK(t2 - t1 > 0.008 && t2 - t1 < 0.040, "the third push returned after %.1f ms (want one device period or two)",
          (t2 - t1) * 1000);
    CHECK(*(uint32_t *)H(e.avail) >= 1, "no free slot right after a blocking push returned");
    return fails;
}

// switch off, the GetQueueLevel answer is the device room only (unchanged): advances do not take slots.
static int case_off_qlevel(void) {
    Engine e;
    eng_open(&e);
    usleep(100000);
    call(e.em, shim_sceAudioOut2ContextGetQueueLevel, e.ctxh, e.level, e.avail, 0);
    uint32_t a0 = *(uint32_t *)H(e.avail);
    call(e.em, shim_sceAudioOut2ContextAdvance, e.ctxh, 0, 0, 0);
    call(e.em, shim_sceAudioOut2ContextGetQueueLevel, e.ctxh, e.level, e.avail, 0);
    uint32_t a1 = *(uint32_t *)H(e.avail);
    CHECK(a0 == a1 && a0 == 3, "free slots %u -> %u (want 3, 3)", a0, a1);
    // and a blocking push returns at once while its own grain fits (the old rule)
    double t0 = now_s();
    call(e.aot, shim_sceAudioOut2ContextPush, e.ctxh, 1, 0, 0);
    call(e.aot, shim_sceAudioOut2ContextPush, e.ctxh, 1, 0, 0);
    call(e.aot, shim_sceAudioOut2ContextPush, e.ctxh, 1, 0, 0);
    double dt = now_s() - t0;
    CHECK(dt < 0.015, "three pushes into an empty ring took %.1f ms", dt * 1000);
    return fails;
}

// ------------------------------------------------------------------------------ stats detectors (legacy port API)
static double sine_phase;
static void out_grain(int32_t h, int kind, float level) {
    static float buf[GRAIN * 2];
    for (uint32_t k = 0; k < GRAIN; k++) {
        float v = 0.0f;
        if (kind == 1) v = level * sinf((float)sine_phase);
        if (kind == 2) v = level;
        sine_phase += 2.0 * M_PI * 440.0 / 48000.0;
        buf[k * 2] = buf[k * 2 + 1] = v;
    }
    ps4_audioout_port_output(h, buf);
}

static int get_u(const char *text, const char *line_key, const char *field, unsigned long long *v) {
    const char *l = strstr(text, line_key);
    if (!l) return 0;
    const char *eol = strchr(l, '\n');
    const char *f = strstr(l, field);
    if (!f || (eol && f > eol)) return 0;
    return sscanf(f + strlen(field), "%llu", v) == 1;
}
static int get_d(const char *text, const char *line_key, const char *field, double *v) {
    const char *l = strstr(text, line_key);
    if (!l) return 0;
    const char *eol = strchr(l, '\n');
    const char *f = strstr(l, field);
    if (!f || (eol && f > eol)) return 0;
    return sscanf(f + strlen(field), "%lf", v) == 1;
}

static int case_stats(void) {
    char text[16384];
    int32_t h = ps4_audioout_port_open(0xFF, 0, 0, GRAIN, 48000, 4 /* float stereo */);
    CHECK(h == 1, "handle %d", h);
    ps4_audio_stats_format(text, sizeof text); // start a window
    // 1. a steady sine at the device rate: no late grain, no underrun, no click, no boundary step
    for (int i = 0; i < 40; i++)
        out_grain(h, 1, 0.5f);
    ps4_audio_stats_format(text, sizeof text);
    unsigned long long late = 9, und = 9, clicks = 9, steps = 9, grains = 0;
    CHECK(get_u(text, "port 1 type", "grains ", &grains) && grains == 40, "%s", text);
    CHECK(get_u(text, "port 1 type", "late ", &late) && late == 0, "%s", text);
    CHECK(get_u(text, "port 1 type", "underruns ", &und) && und == 0, "%s", text);
    CHECK(get_u(text, "port 1 type", "clicks ", &clicks) && clicks == 0, "%s", text);
    CHECK(get_u(text, "port 1 type", "boundary steps ", &steps) && steps == 0, "%s", text);
    // 2. the guest stops for 250 ms mid-sine, then goes on: late grain, the silence the device filled in, a click at
    // each edge of the hole; with a movie playing the A/V line counts the same silence
    pthread_mutex_lock(&g_fake_mu);
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    g_fake_video = (Nps5VideoSnap){.decoders = 2,
                                   .movie_id = 0xabc0,
                                   .movie_first_mono_us = (uint64_t)ts.tv_sec * 1000000 + ts.tv_nsec / 1000,
                                   .movie_packets = 10,
                                   .movie_shown = 5,
                                   .w = 3840,
                                   .h = 2160};
    pthread_mutex_unlock(&g_fake_mu);
    ps4_audio_stats_format(text, sizeof text); // the movie is anchored here
    for (int i = 0; i < 10; i++)
        out_grain(h, 1, 0.5f);
    usleep(250000);
    for (int i = 0; i < 10; i++)
        out_grain(h, 1, 0.5f);
    pthread_mutex_lock(&g_fake_mu);
    g_fake_video.movie_packets = 20;
    g_fake_video.movie_shown = 10;
    pthread_mutex_unlock(&g_fake_mu);
    ps4_audio_stats_format(text, sizeof text);
    double sil = 0, avsil = 0, fillmax = 0;
    CHECK(get_u(text, "port 1 type", "late ", &late) && late >= 1, "%s", text);
    CHECK(get_d(text, "port 1 type", "= ", &sil) && sil > 120 && sil < 260, "silence %.1f ms\n%s", sil, text);
    CHECK(get_u(text, "port 1 type", "clicks ", &clicks) && clicks >= 1, "%s", text);
    CHECK(get_d(text, "port 1 type", "fill ", &fillmax), "%s", text);
    CHECK(get_d(text, "av: movie 0xabc0", "guest audio, ", &avsil) && fabs(avsil - sil) < 30,
          "A/V silence %.1f vs %.1f\n%s", avsil, sil, text);
    printf("  stats: hole -> %.0f ms silence, %llu clicks, A/V line %.0f ms\n", sil, clicks, avsil);
    // 3. a boundary step (constant +0.5 then -0.5: no slope inside either grain) and clipped samples (1.5)
    for (int i = 0; i < 4; i++)
        out_grain(h, 2, 0.5f);
    out_grain(h, 2, -0.5f);
    out_grain(h, 2, 1.5f);
    for (int i = 0; i < 4; i++)
        out_grain(h, 1, 0.5f);
    usleep(30000); // let the device mix the clipped grain
    ps4_audio_stats_format(text, sizeof text);
    unsigned long long clipped = 0;
    CHECK(get_u(text, "port 1 type", "boundary steps ", &steps) && steps >= 2, "%s", text);
    CHECK(get_u(text, "[audiostats] t=", "clipped samples ", &clipped) && clipped >= GRAIN * 2, "%s", text);
    // 4. all-zero grains between sine grains: zero grains and one dropout of their length
    for (int i = 0; i < 3; i++)
        out_grain(h, 1, 0.5f);
    for (int i = 0; i < 3; i++)
        out_grain(h, 0, 0.0f);
    for (int i = 0; i < 3; i++)
        out_grain(h, 1, 0.5f);
    ps4_audio_stats_format(text, sizeof text);
    unsigned long long zero = 0, drops = 0;
    double longest = 0;
    CHECK(get_u(text, "port 1 type", "zero grains ", &zero) && zero == 3, "%s", text);
    CHECK(get_u(text, "port 1 type", "dropouts ", &drops) && drops == 1, "%s", text);
    CHECK(get_d(text, "port 1 type", "(longest ", &longest) && fabs(longest - 64.0) < 0.1, "%s", text);
    return fails;
}

static int case_stats_off(void) {
    char text[256];
    int32_t h = ps4_audioout_port_open(0xFF, 0, 0, GRAIN, 48000, 4);
    for (int i = 0; i < 4; i++)
        out_grain(h, 1, 0.5f);
    size_t n = ps4_audio_stats_format(text, sizeof text);
    CHECK(n == 0 && text[0] == 0, "stats off printed %zu bytes", n);
    return fails;
}

// ------------------------------------------------------------------------------ driver
typedef int (*CaseFn)(void);
static int c_off(void) { return case_off(0); }
static int c_off_frame(void) { return case_off(1); }
static int c_on(void) { return case_on(0); }
static int c_on_frame(void) { return case_on(1); }

static int run_child(const char *name, CaseFn fn, const char *const *env) {
    fflush(NULL);
    pid_t pid = fork();
    if (pid == 0) {
        for (int i = 0; env[i]; i += 2)
            setenv(env[i], env[i + 1], 1);
        g_mem = calloc(1, ARENA);
        int rc = fn();
        fflush(NULL);
        _exit(rc ? 1 : 0);
    }
    int status = 0;
    waitpid(pid, &status, 0);
    int ok = WIFEXITED(status) && WEXITSTATUS(status) == 0;
    printf("%s %s\n", ok ? "ok  " : "FAIL", name);
    return ok ? 0 : 1;
}

int main(void) {
    int bad = 0;
    static const char *const null_stats[] = {"NPS5_AUDIO_NULL", "1", "NPS5_AUDIO_STATS", "1", "NPS5_AUDIO_STATS_MS",
                                             "600000",          NULL};
    static const char *const null_stats_room[] = {"NPS5_AUDIO_NULL",
                                                  "1",
                                                  "NPS5_AUDIO_STATS",
                                                  "1",
                                                  "NPS5_AUDIO_STATS_MS",
                                                  "600000",
                                                  "NPS5_AO2_PUSH_ROOM",
                                                  "1",
                                                  NULL};
    static const char *const mute_room[] = {"PS4_AUDIO_MUTE", "1", "NPS5_AO2_PUSH_ROOM", "1", NULL};
    static const char *const null_plain[] = {"NPS5_AUDIO_NULL", "1", NULL};
    bad += run_child("push-room off: engine stalls without a frame wake", c_off, null_stats);
    bad += run_child("push-room off: engine follows a 10 fps frame (holes)", c_off_frame, null_stats);
    bad += run_child("push-room off: queue level and push rule unchanged", case_off_qlevel, null_plain);
    bad += run_child("push-room on: queue level counts advanced grains, push returns with room", case_on_qlevel,
                     null_stats_room);
    bad += run_child("push-room on: engine runs at the device rate", c_on, null_stats_room);
    bad += run_child("push-room on: engine runs at the device rate with a 10 fps frame", c_on_frame, null_stats_room);
    bad += run_child("push-room on, no device: engine keeps running (wall-clock pacing)", c_on, mute_room);
    bad += run_child("stats: late grains, silence, clicks, steps, clips, dropouts, A/V", case_stats, null_stats);
    bad += run_child("stats off: no output", case_stats_off, null_plain);
    printf(bad ? "audio_pacing_unit: %d case(s) failed\n" : "audio_pacing_unit: all passed\n", bad);
    return bad ? 1 : 0;
}
