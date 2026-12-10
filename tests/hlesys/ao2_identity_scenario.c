// Switch-off identity scenario for the AudioOut2 HLE (tools/audio_wwise_unit.sh). Prints a transcript of a fixed call
// sequence: return codes, queue levels at points where they do not depend on thread timing, and an FNV-1a hash of the
// PCM the context submitted (NPS5_AUDIO_CAPTURE of its output port). It only uses entry points that existed before
// NPS5_AO2_PUSH_ROOM / NPS5_AUDIO_STATS, so it builds against the code before them too: the golden
// (tests/hlesys/golden/ao2_switch_off.txt) was recorded that way (recomp 0ca7fbd) and the current code with the switches
// unset must reproduce it byte for byte. Lines whose first word is "qlevel" or "push4" depend on the push/queue-level
// rule that NPS5_AO2_PUSH_ROOM=1 changes; everything else must stay the same with it on.
// Environment (set by the script): NPS5_AUDIO_NULL=1, NPS5_AUDIO_CAPTURE=<dir>.
#include "recomp_runtime.h"
#include "nps5_diag.h"
#include "ps4_audioout_internal.h"
#include <assert.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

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

#define SHIM(n) void shim_##n(GuestContext *)
SHIM(sceAudioOut2Initialize);
SHIM(sceAudioOut2UserCreate);
SHIM(sceAudioOut2UserDestroy);
SHIM(sceAudioOut2Terminate);
SHIM(sceAudioOut2ContextResetParam);
SHIM(sceAudioOut2ContextQueryMemory);
SHIM(sceAudioOut2ContextCreate);
SHIM(sceAudioOut2ContextDestroy);
SHIM(sceAudioOut2ContextPush);
SHIM(sceAudioOut2ContextAdvance);
SHIM(sceAudioOut2ContextGetQueueLevel);
SHIM(sceAudioOut2PortCreate);
SHIM(sceAudioOut2PortDestroy);
SHIM(sceAudioOut2PortGetState);
SHIM(sceAudioOut2PortSetAttributes);

#define ARENA (16ULL << 20)
static GuestContext *C;
static uint64_t bump = 0x100000;
static uint64_t galloc(size_t n) {
    uint64_t r = bump;
    bump += (n + 63) & ~63ULL;
    return r;
}
#define H(a) ((void *)(C->mem_base + (a)))
static int32_t call(void (*fn)(GuestContext *), uint64_t a, uint64_t b, uint64_t d, uint64_t e) {
    uint64_t rsp0 = C->rsp;
    C->rdi = a;
    C->rsi = b;
    C->rdx = d;
    C->rcx = e;
    C->r8 = C->r9 = 0;
    fn(C);
    assert(C->rsp == rsp0 + 8);
    C->rsp = rsp0;
    return (int32_t)C->rax;
}
static uint64_t lv, av, attrs, cell;
static void qlevel(const char *what, uint64_t ctxh) {
    int32_t r = call(shim_sceAudioOut2ContextGetQueueLevel, ctxh, lv, av, 0);
    printf("qlevel %s rc=0x%x level=%u free=%u\n", what, (unsigned)r, *(uint32_t *)H(lv), *(uint32_t *)H(av));
}
static int32_t set_pcm(uint64_t port, uint64_t buf) {
    *(uint64_t *)H(cell) = buf;
    memset(H(attrs), 0, 24);
    *(uint64_t *)((uint8_t *)H(attrs) + 8) = cell;
    *(uint64_t *)((uint8_t *)H(attrs) + 16) = 8;
    return call(shim_sceAudioOut2PortSetAttributes, port, attrs, 1, 0);
}
static int32_t set_attr(uint64_t port, uint32_t id, const void *val, uint64_t size) {
    uint64_t v = galloc(size);
    memcpy(H(v), val, size);
    memset(H(attrs), 0, 24);
    *(uint32_t *)H(attrs) = id;
    *(uint64_t *)((uint8_t *)H(attrs) + 8) = v;
    *(uint64_t *)((uint8_t *)H(attrs) + 16) = size;
    return call(shim_sceAudioOut2PortSetAttributes, port, attrs, 1, 0);
}
static uint64_t port_create(uint64_t ctxh, uint16_t type, uint32_t fmt, const char *what) {
    uint64_t pp = galloc(64), hp = galloc(8);
    memset(H(pp), 0, 64);
    *(uint16_t *)H(pp) = type;
    *(uint32_t *)((uint8_t *)H(pp) + 4) = fmt;
    *(uint32_t *)((uint8_t *)H(pp) + 8) = 48000;
    int32_t r = call(shim_sceAudioOut2PortCreate, ctxh, pp, hp, 0);
    printf("port %s fmt=0x%x rc=0x%x\n", what, fmt, (unsigned)r);
    return r == 0 ? *(uint64_t *)H(hp) : 0;
}

int main(void) {
    C = calloc(1, sizeof *C);
    C->mem_size = ARENA;
    C->mem_base = calloc(1, ARENA);
    C->rsp = 0x8000;
    lv = galloc(4);
    av = galloc(4);
    attrs = galloc(24);
    cell = galloc(8);
    uint64_t cpar = galloc(64), qsz = galloc(8), hctx = galloc(8), huser = galloc(8);
    int32_t r = call(shim_sceAudioOut2ContextResetParam, cpar, 0, 0, 0);
    uint32_t *cp = H(cpar);
    printf("reset rc=0x%x max_ports=%u depth=%u grains=%u\n", (unsigned)r, cp[0], cp[3], cp[4]);
    cp[0] = 8;
    cp[3] = 4;
    cp[4] = 1024;
    r = call(shim_sceAudioOut2ContextQueryMemory, cpar, qsz, 0, 0);
    printf("query rc=0x%x size=%llu\n", (unsigned)r, (unsigned long long)*(uint64_t *)H(qsz));
    printf("init rc=0x%x\n", (unsigned)call(shim_sceAudioOut2Initialize, 0, 0, 0, 0));
    printf("user rc=0x%x\n", (unsigned)call(shim_sceAudioOut2UserCreate, 0x10000000, huser, 0, 0));
    r = call(shim_sceAudioOut2ContextCreate, cpar, 0, 0, hctx);
    uint64_t ctxh = *(uint64_t *)H(hctx);
    printf("create rc=0x%x\n", (unsigned)r);
    uint64_t pa = port_create(ctxh, 0, 0x800, "A 8ch float");
    uint64_t pb = port_create(ctxh, 0, 0x201, "B 2ch s16");
    uint64_t pc = port_create(ctxh, 0, 0x100, "C 1ch float");
    port_create(ctxh, 0, 0x600, "bad 6ch float on main");
    port_create(ctxh, 0, 0x280, "bad std-flag 2ch");
    port_create(ctxh, 0, 0x880, "8ch std layout");
    port_create(ctxh, 6, 0x200, "vibration 2ch");
    uint64_t st = galloc(64);
    r = call(shim_sceAudioOut2PortGetState, pa, st, 0, 0);
    printf("state rc=0x%x out=%u ch=%u vol=%d\n", (unsigned)r, *(uint16_t *)H(st), *(uint8_t *)((uint8_t *)H(st) + 2),
           *(int16_t *)((uint8_t *)H(st) + 4));
    float vol8[8] = {1, 1, 0.5f, 0.25f, 1, 1, 0.75f, 0.75f}, vol12[12] = {0};
    printf("attr vol8 rc=0x%x\n", (unsigned)set_attr(pa, 1, vol8, 32));
    printf("attr vol12 rc=0x%x\n", (unsigned)set_attr(pa, 1, vol12, 48));
    usleep(150000);
    qlevel("quiet", ctxh);
    call(shim_sceAudioOut2ContextAdvance, ctxh, 0, 0, 0);
    call(shim_sceAudioOut2ContextAdvance, ctxh, 0, 0, 0);
    qlevel("after-2-advances", ctxh);
    for (int i = 1; i <= 3; i++)
        printf("push%d rc=0x%x\n", i, (unsigned)call(shim_sceAudioOut2ContextPush, ctxh, 1, 0, 0));
    qlevel("after-3-pushes", ctxh);
    printf("qlevel nonblocking-push-after-fill rc=0x%x\n", (unsigned)call(shim_sceAudioOut2ContextPush, ctxh, 0, 0, 0));
    printf("push4 rc=0x%x\n", (unsigned)call(shim_sceAudioOut2ContextPush, ctxh, 1, 0, 0));
    qlevel("after-push4", ctxh);
    usleep(150000);
    qlevel("quiet-again", ctxh);
    // content: 24 grains of every port kind, the volume attribute changed half way, samples over full scale
    uint64_t ba = galloc(1024 * 32), bb = galloc(1024 * 4), bc = galloc(1024 * 4);
    uint32_t lcg = 12345;
    int32_t rcor = 0;
    for (int g = 0; g < 24; g++) {
        float *fa = H(ba), *fc = H(bc);
        int16_t *sb = H(bb);
        for (int k = 0; k < 1024; k++) {
            double t = (double)(g * 1024 + k) / 48000.0;
            for (int ch = 0; ch < 8; ch++)
                fa[k * 8 + ch] = (float)(0.3 * sin(2 * M_PI * (220.0 + 55.0 * ch) * t));
            if (k % 97 == 0) fa[k * 8] = 3.0f;
            sb[k * 2] = (int16_t)((k * 64) - 32768);
            sb[k * 2 + 1] = (int16_t)(k % 2 ? 32767 : -32768);
            lcg = lcg * 1103515245u + 12345u;
            fc[k] = (float)((int32_t)(lcg >> 8) % 1000) / 2000.0f;
        }
        if (g == 12) rcor |= set_attr(pb, 1, (float[2]){0.5f, 0.25f}, 8);
        rcor |= set_pcm(pa, ba) | set_pcm(pb, bb) | set_pcm(pc, bc);
        rcor |= call(shim_sceAudioOut2ContextPush, ctxh, 1, 0, 0);
    }
    printf("content 24 grains rc-or=0x%x\n", (unsigned)rcor);
    printf("starved advance rc=0x%x push rc=0x%x\n", (unsigned)call(shim_sceAudioOut2ContextAdvance, ctxh, 0, 0, 0),
           (unsigned)call(shim_sceAudioOut2ContextPush, ctxh, 1, 0, 0));
    // a port that got its first buffer once: later pushes read that guest buffer again (changed in between)
    uint64_t pd = port_create(ctxh, 0, 0x200, "D 2ch float");
    uint64_t bd = galloc(1024 * 8);
    for (int k = 0; k < 2048; k++)
        ((float *)H(bd))[k] = 0.125f;
    printf("D first pcm rc=0x%x\n", (unsigned)set_pcm(pd, bd));
    for (int i = 0; i < 3; i++) {
        printf("D push%d rc=0x%x\n", i, (unsigned)call(shim_sceAudioOut2ContextPush, ctxh, 1, 0, 0));
        for (int k = 0; k < 2048; k++)
            ((float *)H(bd))[k] = 0.125f * (float)(i + 2);
    }
    printf("destroy C rc=0x%x push rc=0x%x\n", (unsigned)call(shim_sceAudioOut2PortDestroy, pc, 0, 0, 0),
           (unsigned)call(shim_sceAudioOut2ContextPush, ctxh, 1, 0, 0));
    printf("destroy C again rc=0x%x\n", (unsigned)call(shim_sceAudioOut2PortDestroy, pc, 0, 0, 0));
    printf("ctx destroy rc=0x%x\n", (unsigned)call(shim_sceAudioOut2ContextDestroy, ctxh, 0, 0, 0));
    printf("push after destroy rc=0x%x\n", (unsigned)call(shim_sceAudioOut2ContextPush, ctxh, 1, 0, 0));
    printf("advance after destroy rc=0x%x\n", (unsigned)call(shim_sceAudioOut2ContextAdvance, ctxh, 0, 0, 0));
    printf("qlevel-after-destroy rc=0x%x\n", (unsigned)call(shim_sceAudioOut2ContextGetQueueLevel, ctxh, lv, av, 0));
    printf("user destroy rc=0x%x\n", (unsigned)call(shim_sceAudioOut2UserDestroy, *(uint64_t *)H(huser), 0, 0, 0));
    // the PCM the context submitted, as captured on its output port (closed by the destroy: file complete)
    char path[1024];
    snprintf(path, sizeof path, "%s/port1_type0.wav",
             getenv("NPS5_AUDIO_CAPTURE") ? getenv("NPS5_AUDIO_CAPTURE") : ".");
    FILE *f = fopen(path, "rb");
    uint64_t h = 1469598103934665603ULL, n = 0;
    int ch;
    while (f && (ch = fgetc(f)) != EOF) {
        h = (h ^ (uint8_t)ch) * 1099511628211ULL;
        n++;
    }
    if (f) fclose(f);
    printf("capture port1 bytes=%llu fnv1a=%016llx\n", (unsigned long long)n, (unsigned long long)h);
    return 0;
}
