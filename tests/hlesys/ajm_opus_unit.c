// Host test of the libSceAjm Opus decoder (codec 24, NPS5_AJM_OPUS=1) on synthetic tones encoded
// with libopus in the test: registration gating, decode through the PS4 BufferRa job path against
// a reference libopus decode, stream / mframe / codec-info sidebands, multistream (mapping
// families 1 and 255), gapless skip/total, partial input, not-enough-room and error paths; PS5
// builder jobs (sceAjmBatchJobDecode / DecodeSplit) decode every packet of their input; S16
// output of a stream beyond full scale equals the libopus integer decoder (soft clip).
// Built and run by tools/ajm_opus_unit.sh. No guest code runs, no game data.
#include "recomp_runtime.h"
#include "nps5_diag.h"
#include "ps4_ajm.c"
#include <opus/opus.h>
#include <opus/opus_multistream.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>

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

#define ARENA (16ULL << 20)
static GuestContext *C;
static int fails;
#define CHECK(c)                                                                                                       \
    do {                                                                                                               \
        if (!(c)) {                                                                                                    \
            printf("FAIL %s:%d %s\n", __FILE__, __LINE__, #c);                                                         \
            fails++;                                                                                                   \
        }                                                                                                              \
    } while (0)
#define H(a) ((uint8_t *)C->mem_base + (a))
#define CALL(fn)                                                                                                       \
    do {                                                                                                               \
        uint64_t rsp0 = C->rsp;                                                                                        \
        fn(C);                                                                                                         \
        C->rsp = rsp0;                                                                                                 \
    } while (0)
static uint64_t bump = 0x100000;
static uint64_t galloc(size_t n) {
    uint64_t r = bump;
    bump += (n + 63) & ~63ULL;
    return r;
}
static void regs0(void) { C->rdi = C->rsi = C->rdx = C->rcx = C->r8 = C->r9 = 0; }
static void stk(int i, uint64_t v) { *(uint64_t *)H(C->rsp + 8 + 8 * (uint64_t)i) = v; }

static uint32_t cid;
static uint64_t pinst, pbid, perr;

#define FRAME 960
#define NFR 8
static uint8_t g_pk[NFR][1500];
static int g_pklen[NFR];

static uint32_t create_instance(uint32_t flags_lo) {
    regs0();
    C->rdi = cid;
    C->rsi = AJM_CODEC_OPUS_DEC;
    C->rdx = flags_lo;
    C->rcx = pinst;
    CALL(shim_sceAjmInstanceCreate);
    CHECK((int32_t)C->rax == 0);
    return *(uint32_t *)H(pinst);
}

static void run_batch(uint64_t batch, uint64_t end) {
    regs0();
    C->rdi = cid;
    C->rsi = batch;
    C->rdx = end - batch;
    C->r8 = perr;
    C->r9 = pbid;
    CALL(shim_sceAjmBatchStartBuffer);
    CHECK((int32_t)C->rax == 0);
    regs0();
    C->rdi = cid;
    C->rsi = *(uint32_t *)H(pbid);
    C->rdx = 5000;
    C->rcx = perr;
    CALL(shim_sceAjmBatchWait);
    CHECK((int32_t)C->rax == 0);
}

// Control job: flags (control + sideband), input bytes. Returns the result word.
static int32_t control(uint32_t inst, uint64_t flags, const void *in, size_t n) {
    uint64_t batch = galloc(1024), ib = galloc(64), sb = galloc(64);
    memset(H(sb), 0xAA, 64);
    if (n) memcpy(H(ib), in, n);
    regs0();
    C->rdi = batch;
    C->rsi = inst;
    C->rdx = flags;
    C->rcx = n ? ib : 0;
    C->r8 = n;
    C->r9 = sb;
    stk(0, 64);
    stk(1, 0);
    CALL(shim_sceAjmBatchJobControlBufferRa);
    uint64_t end = C->rax;
    CHECK(end > batch);
    run_batch(batch, end);
    return *(int32_t *)H(sb);
}

typedef struct {
    int32_t result, internal, consumed, written;
    uint64_t total;
    uint32_t nframes, info;
} RunOut;

// Run job over `n` bytes at host pointer `in` into `outcap` bytes.
static RunOut run(uint32_t inst, const uint8_t *in, size_t n, uint8_t *out, size_t outcap, uint32_t extra_flags) {
    uint64_t batch = galloc(1024), ib = galloc(n ? n : 1), ob = galloc(outcap), sb = galloc(64);
    memset(H(sb), 0xAA, 64);
    if (n) memcpy(H(ib), in, n);
    const uint64_t flags = ((uint64_t)(AJM_RUN_MULTIPLE_FRAMES | AJM_RUN_GET_CODEC_INFO) << 11) |
                           ((uint64_t)AJM_SIDEBAND_STREAM << 45) | extra_flags;
    regs0();
    C->rdi = batch;
    C->rsi = inst;
    C->rdx = flags;
    C->rcx = ib;
    C->r8 = n;
    C->r9 = ob;
    stk(0, outcap);
    stk(1, sb);
    stk(2, 64);
    stk(3, 0);
    CALL(shim_sceAjmBatchJobRunBufferRa);
    uint64_t end = C->rax;
    CHECK(end > batch);
    run_batch(batch, end);
    RunOut r;
    const uint8_t *s = H(sb);
    memcpy(&r.result, s, 4);
    memcpy(&r.internal, s + 4, 4);
    memcpy(&r.consumed, s + 8, 4);
    memcpy(&r.written, s + 12, 4);
    memcpy(&r.total, s + 16, 8);
    memcpy(&r.nframes, s + 24, 4);
    memcpy(&r.info, s + 32, 4);
    if (out) memcpy(out, H(ob), outcap);
    return r;
}

static size_t frame_input(uint8_t *dst, int count) {
    size_t at = 0;
    for (int i = 0; i < count; i++) {
        dst[at++] = (uint8_t)(g_pklen[i] & 0xFF);
        dst[at++] = (uint8_t)(g_pklen[i] >> 8);
        memcpy(dst + at, g_pk[i], (size_t)g_pklen[i]);
        at += (size_t)g_pklen[i];
    }
    return at;
}

static void tone(float *pcm, int ch, int n, int start) {
    for (int i = 0; i < n; i++)
        for (int c = 0; c < ch; c++)
            pcm[i * ch + c] = 0.4f * sinf(6.2831853f * (440.0f + 110.0f * (float)c) * (float)(start + i) / 48000.0f);
}

static void params(uint32_t *p, uint32_t ch, uint32_t rate, uint32_t fam) {
    p[0] = ch;
    p[1] = rate;
    p[2] = fam;
}

// Max abs difference of S16 buffers.
static int maxdiff(const int16_t *a, const int16_t *b, size_t n) {
    int m = 0;
    for (size_t i = 0; i < n; i++) {
        int d = abs(a[i] - b[i]);
        if (d > m) m = d;
    }
    return m;
}

static void test_stereo(void) {
    int err;
    OpusEncoder *enc = opus_encoder_create(48000, 2, OPUS_APPLICATION_AUDIO, &err);
    opus_encoder_ctl(enc, OPUS_SET_BITRATE(96000));
    static float pcm[FRAME * 2];
    for (int i = 0; i < NFR; i++) {
        tone(pcm, 2, FRAME, i * FRAME);
        g_pklen[i] = opus_encode_float(enc, pcm, FRAME, g_pk[i], sizeof(g_pk[i]));
        CHECK(g_pklen[i] > 0);
    }
    opus_encoder_destroy(enc);
    static uint8_t in[NFR * 1502];
    size_t n = frame_input(in, NFR);

    // reference decode
    OpusDecoder *dec = opus_decoder_create(48000, 2, &err);
    static int16_t ref[NFR * FRAME * 2];
    for (int i = 0; i < NFR; i++)
        CHECK(opus_decode(dec, g_pk[i], g_pklen[i], ref + i * FRAME * 2, FRAME, 0) == FRAME);
    opus_decoder_destroy(dec);

    uint32_t inst = create_instance(2u << 3 /* stereo, S16 */);
    uint32_t ip[3];
    params(ip, 2, 48000, 0);
    // run before initialize
    static int16_t outb[NFR * FRAME * 2];
    RunOut r = run(inst, in, n, (uint8_t *)outb, sizeof(outb), 0);
    CHECK(r.result & ORBIS_AJM_RESULT_NOT_INITIALIZED);
    CHECK(control(inst, (uint64_t)AJM_CONTROL_INITIALIZE << 13, ip, 12) == 0);

    r = run(inst, in, n, (uint8_t *)outb, sizeof(outb), 0);
    CHECK(r.result == 0);
    CHECK(r.consumed == (int32_t)n);
    CHECK(r.written == NFR * FRAME * 4);
    CHECK(r.total == (uint64_t)NFR * FRAME);
    CHECK(r.nframes == NFR);
    CHECK(r.info == 1);
    CHECK(maxdiff(outb, ref, (size_t)NFR * FRAME * 2) <= 1);
    // the decoded tone is not silence
    long energy = 0;
    for (int i = 0; i < NFR * FRAME * 2; i++)
        energy += abs(outb[i]);
    CHECK(energy > 100000);
    PS4AjmInstanceStats st;
    CHECK(ps4_ajm_instance_stats(cid, inst, &st) == 0);
    CHECK(st.samples_out == (uint64_t)NFR * FRAME && st.frames_decoded == NFR &&
          st.errors == 1 /* the run before Initialize */);

    // partial last packet: the first NFR-1 are decoded and consumed, the rest is PARTIAL_INPUT
    r = run(inst, in, n - 1, (uint8_t *)outb, sizeof(outb), 0);
    CHECK(r.result == ORBIS_AJM_RESULT_PARTIAL_INPUT);
    CHECK(r.consumed == (int32_t)(n - (size_t)g_pklen[NFR - 1] - 2));
    CHECK(r.nframes == NFR - 1);

    // output room for one packet less than the input needs: decodes what fits, no room flag with mframe
    r = run(inst, in, n, (uint8_t *)outb, (size_t)3 * FRAME * 4 + 100, 0);
    CHECK(r.nframes == 3);
    CHECK(r.consumed == (int32_t)(3 * 2 + g_pklen[0] + g_pklen[1] + g_pklen[2]));
    // output smaller than one packet: nothing decoded, NOT_ENOUGH_ROOM
    r = run(inst, in, n, (uint8_t *)outb, 100, 0);
    CHECK(r.result & ORBIS_AJM_RESULT_NOT_ENOUGH_ROOM);
    CHECK(r.consumed == 0 && r.nframes == 0);

    // zero-size packet and a size that exceeds the input
    uint8_t bad[8] = {0, 0, 1, 2, 3, 4, 5, 6};
    r = run(inst, bad, 8, (uint8_t *)outb, sizeof(outb), 0);
    CHECK(r.result == (int32_t)(ORBIS_AJM_RESULT_CODEC_ERROR | ORBIS_AJM_RESULT_INVALID_DATA));
    CHECK(r.internal == 0x1043);
    uint8_t big[4] = {0x00, 0x10, 0xFC, 0xFF};
    r = run(inst, big, 4, (uint8_t *)outb, sizeof(outb), 0);
    CHECK(r.result == ORBIS_AJM_RESULT_PARTIAL_INPUT);

    regs0();
    C->rdi = cid;
    C->rsi = inst;
    CALL(shim_sceAjmInstanceDestroy);
    CHECK((int32_t)C->rax == 0);

    // gapless: total 1500, skip 100 (control RESET|INITIALIZE with the gapless sideband first)
    inst = create_instance(2u << 3);
    uint8_t gi[20];
    uint32_t tot = 1500;
    uint16_t skip = 100, sk0 = 0;
    memcpy(gi, &tot, 4);
    memcpy(gi + 4, &skip, 2);
    memcpy(gi + 6, &sk0, 2);
    memcpy(gi + 8, ip, 12);
    CHECK(
        control(inst,
                ((uint64_t)(AJM_CONTROL_RESET | AJM_CONTROL_INITIALIZE) << 13) | ((uint64_t)AJM_SIDEBAND_GAPLESS << 45),
                gi, 20) == 0);
    r = run(inst, in, n, (uint8_t *)outb, sizeof(outb), 0);
    CHECK(r.written == 1500 * 4);
    CHECK(r.total == 1500);
    CHECK(maxdiff(outb, ref + 100 * 2, 1500 * 2) <= 1);
    regs0();
    C->rdi = cid;
    C->rsi = inst;
    CALL(shim_sceAjmInstanceDestroy);

    // S32 and float outputs agree with the S16 reference (to the S16 step)
    inst = create_instance((2u << 3) | (AJM_FORMAT_FLOAT << 7));
    CHECK(control(inst, (uint64_t)AJM_CONTROL_INITIALIZE << 13, ip, 12) == 0);
    static float outf[NFR * FRAME * 2];
    r = run(inst, in, n, (uint8_t *)outf, sizeof(outf), 0);
    CHECK(r.written == NFR * FRAME * 8);
    double md = 0;
    for (int i = 0; i < NFR * FRAME * 2; i++) {
        double d = fabs(outf[i] * 32768.0 - ref[i]);
        if (d > md) md = d;
    }
    CHECK(md < 2.5);
    regs0();
    C->rdi = cid;
    C->rsi = inst;
    CALL(shim_sceAjmInstanceDestroy);
}

// ---- PS5 SceAjmBatchInfo builders (sceAjmBatchJobDecode / DecodeSplit) on Opus instances ----
static uint64_t binfo, bbuf;
static void b5_init(void) {
    regs0();
    C->rdi = bbuf;
    C->rsi = 8192;
    C->rdx = binfo;
    CALL(shim_sceAjmBatchInitialize);
    CHECK((int32_t)C->rax == 0);
}
static void b5_run(void) {
    regs0();
    C->rdi = cid;
    C->rsi = binfo;
    C->rcx = perr;
    C->r8 = pbid;
    CALL(shim_sceAjmBatchStart);
    CHECK((int32_t)C->rax == 0);
    regs0();
    C->rdi = cid;
    C->rsi = *(uint32_t *)H(pbid);
    C->rdx = 5000;
    C->rcx = perr;
    CALL(shim_sceAjmBatchWait);
    CHECK((int32_t)C->rax == 0);
}
// Stereo S16 instance, initialized through sceAjmBatchJobInitialize.
static uint32_t b5_opus_instance(void) {
    uint32_t inst = create_instance(2u << 3);
    uint64_t prm = galloc(16), res = galloc(16);
    params((uint32_t *)H(prm), 2, 48000, 0);
    b5_init();
    regs0();
    C->rdi = binfo;
    C->rsi = inst;
    C->rdx = prm;
    C->rcx = 12;
    C->r8 = res;
    CALL(shim_sceAjmBatchJobInitialize);
    CHECK((int32_t)C->rax == 0);
    b5_run();
    CHECK(*(int32_t *)H(res) == 0);
    return inst;
}
// Result + Stream sideband of a PS5 decode job (24 bytes; 16 without NPS5_AJM5_STRICT).
static RunOut b5_sideband(uint64_t sb) {
    RunOut r;
    memset(&r, 0, sizeof(r));
    const uint8_t *s = H(sb);
    memcpy(&r.result, s, 4);
    memcpy(&r.internal, s + 4, 4);
    memcpy(&r.consumed, s + 8, 4);
    memcpy(&r.written, s + 12, 4);
    memcpy(&r.total, s + 16, 8);
    return r;
}
// One sceAjmBatchJobDecode of n bytes into outcap bytes (output filled with 0xAA first).
static RunOut b5_decode(uint32_t inst, const uint8_t *in, size_t n, uint64_t ob, size_t outcap) {
    uint64_t ib = galloc(n), sb = galloc(64);
    memcpy(H(ib), in, n);
    memset(H(ob), 0xAA, outcap + 64);
    memset(H(sb), 0xCC, 64);
    b5_init();
    regs0();
    C->rdi = binfo;
    C->rsi = inst;
    C->rdx = ib;
    C->rcx = n;
    C->r8 = ob;
    C->r9 = outcap;
    stk(0, sb);
    CALL(shim_sceAjmBatchJobDecode);
    CHECK((int32_t)C->rax == 0);
    b5_run();
    return b5_sideband(sb);
}
static void destroy(uint32_t inst) {
    regs0();
    C->rdi = cid;
    C->rsi = inst;
    CALL(shim_sceAjmInstanceDestroy);
}

// Encodes NFR stereo packets of tone(amp) into g_pk; reference int16 decode (libopus) into ref.
static size_t encode_stereo(float amp, int app, uint8_t *in, int16_t *ref, float *ref_f) {
    int err;
    OpusEncoder *enc = opus_encoder_create(48000, 2, app, &err);
    opus_encoder_ctl(enc, OPUS_SET_BITRATE(128000));
    static float pcm[FRAME * 2];
    for (int i = 0; i < NFR; i++) {
        tone(pcm, 2, FRAME, i * FRAME);
        for (int k = 0; k < FRAME * 2; k++)
            pcm[k] *= amp / 0.4f;
        g_pklen[i] = opus_encode_float(enc, pcm, FRAME, g_pk[i], sizeof(g_pk[i]));
        CHECK(g_pklen[i] > 0);
    }
    opus_encoder_destroy(enc);
    OpusDecoder *dec = opus_decoder_create(48000, 2, &err);
    for (int i = 0; i < NFR; i++)
        CHECK(opus_decode(dec, g_pk[i], g_pklen[i], ref + i * FRAME * 2, FRAME, 0) == FRAME);
    opus_decoder_destroy(dec);
    if (ref_f) {
        dec = opus_decoder_create(48000, 2, &err);
        for (int i = 0; i < NFR; i++)
            CHECK(opus_decode_float(dec, g_pk[i], g_pklen[i], ref_f + i * FRAME * 2, FRAME, 0) == FRAME);
        opus_decoder_destroy(dec);
    }
    return frame_input(in, NFR);
}

// AnyPS5 #28046: a PS5 run job decodes all of its packets (not one) while the output has room;
// a resampling instance and a PS4 batch job without MULTIPLE_FRAMES still stop after one.
static void test_ps5_whole_input(void) {
    static uint8_t in[NFR * 1502];
    static int16_t ref[NFR * FRAME * 2];
    encode_stereo(0.4f, OPUS_APPLICATION_AUDIO, in, ref, NULL);
    const size_t n4 = 4 * 2 + (size_t)(g_pklen[0] + g_pklen[1] + g_pklen[2] + g_pklen[3]);
    const size_t pk_bytes = FRAME * 4; // one 20 ms stereo S16 packet
    binfo = galloc(24);
    bbuf = galloc(8192);
    uint64_t ob = galloc(NFR * pk_bytes + 64);
    setenv("NPS5_AJM5_STRICT", "1", 1);

    // four packets, room for eight: all four decoded, the Stream sideband counts all of them
    uint32_t inst = b5_opus_instance();
    RunOut r = b5_decode(inst, in, n4, ob, NFR * pk_bytes);
    CHECK(r.result == 0);
    CHECK(r.consumed == (int32_t)n4);
    CHECK(r.written == (int32_t)(4 * pk_bytes));
    CHECK(r.total == 4 * FRAME);
    CHECK(maxdiff((const int16_t *)H(ob), ref, 4 * FRAME * 2) <= 1);
    CHECK(H(ob)[4 * pk_bytes] == 0xAA);
    PS4AjmInstanceStats st;
    CHECK(ps4_ajm_instance_stats(cid, inst, &st) == 0 && st.frames_decoded == 4);
    // the next job continues the stream: packets 4..7 after a fresh instance's 0..3
    r = b5_decode(inst, in + n4, frame_input(in, NFR) - n4, ob, NFR * pk_bytes);
    CHECK(r.result == 0 && r.written == (int32_t)(4 * pk_bytes) && r.total == 8 * FRAME);
    CHECK(maxdiff((const int16_t *)H(ob), ref + 4 * FRAME * 2, 4 * FRAME * 2) <= 1);
    destroy(inst);

    // room for 2.5 packets: two decoded and consumed, no NOT_ENOUGH_ROOM (something was decoded)
    inst = b5_opus_instance();
    r = b5_decode(inst, in, n4, ob, 2 * pk_bytes + pk_bytes / 2);
    CHECK(r.result == 0);
    CHECK(r.consumed == (int32_t)(4 + g_pklen[0] + g_pklen[1]));
    CHECK(r.written == (int32_t)(2 * pk_bytes) && r.total == 2 * FRAME);
    // room for less than one packet: nothing decoded, NOT_ENOUGH_ROOM
    r = b5_decode(inst, in, n4, ob, pk_bytes - 4);
    CHECK(r.result == ORBIS_AJM_RESULT_NOT_ENOUGH_ROOM);
    CHECK(r.consumed == 0 && r.written == 0);
    destroy(inst);

    // DecodeSplit: the four packets in two pieces cut inside packet 1, PCM over two outputs
    inst = b5_opus_instance();
    uint64_t ib = galloc(n4), o1 = galloc(1000 + 64), o2 = galloc(NFR * pk_bytes), sb = galloc(64);
    uint64_t il = galloc(64), ol = galloc(64);
    memcpy(H(ib), in, n4);
    const uint64_t cut = 2 + (uint64_t)g_pklen[0] + 7;
    uint64_t *ilp = (uint64_t *)H(il), *olp = (uint64_t *)H(ol);
    ilp[0] = ib;
    ilp[1] = cut;
    ilp[2] = ib + cut;
    ilp[3] = n4 - cut;
    olp[0] = o1;
    olp[1] = 1000;
    olp[2] = o2;
    olp[3] = NFR * pk_bytes;
    memset(H(sb), 0xCC, 64);
    b5_init();
    regs0();
    C->rdi = binfo;
    C->rsi = inst;
    C->rdx = il;
    C->rcx = 2;
    C->r8 = ol;
    C->r9 = 2;
    stk(0, sb);
    CALL(shim_sceAjmBatchJobDecodeSplit);
    CHECK((int32_t)C->rax == 0);
    b5_run();
    r = b5_sideband(sb);
    CHECK(r.result == 0 && r.consumed == (int32_t)n4 && r.written == (int32_t)(4 * pk_bytes));
    static int16_t joined[4 * FRAME * 2];
    memcpy(joined, H(o1), 1000);
    memcpy((uint8_t *)joined + 1000, H(o2), 4 * pk_bytes - 1000);
    CHECK(maxdiff(joined, ref, 4 * FRAME * 2) <= 1);
    destroy(inst);

    // a resampling instance keeps one packet per job
    inst = b5_opus_instance();
    b5_init();
    uint64_t rres = galloc(16);
    regs0();
    C->rdi = binfo;
    C->rsi = inst;
    C->xmm[0].f32[0] = 2.0f;
    C->xmm[1].f32[0] = 0.0f;
    C->rcx = rres;
    CALL(shim_sceAjmBatchJobSetResampleParametersEx);
    CHECK((int32_t)C->rax == 0);
    b5_run();
    r = b5_decode(inst, in, n4, ob, NFR * pk_bytes);
    CHECK(r.result == 0);
    CHECK(r.consumed == (int32_t)(2 + g_pklen[0]));
    destroy(inst);

    // without NPS5_AJM5_STRICT sceAjmBatchJobDecode keeps its validated behaviour: one packet
    unsetenv("NPS5_AJM5_STRICT");
    inst = create_instance(2u << 3);
    uint32_t ip[3];
    params(ip, 2, 48000, 0);
    CHECK(control(inst, (uint64_t)AJM_CONTROL_INITIALIZE << 13, ip, 12) == 0);
    r = b5_decode(inst, in, n4, ob, NFR * pk_bytes);
    CHECK(r.result == 0);
    CHECK(ps4_ajm_instance_stats(cid, inst, &st) == 0 && st.frames_decoded == 1);
    CHECK(H(ob)[pk_bytes] == 0xAA);
    // a PS4 batch job without MULTIPLE_FRAMES: one packet
    uint64_t batch = galloc(1024), ib4 = galloc(n4), sb4 = galloc(64);
    memcpy(H(ib4), in, n4);
    memset(H(sb4), 0xAA, 64);
    regs0();
    C->rdi = batch;
    C->rsi = inst;
    C->rdx = (uint64_t)AJM_SIDEBAND_STREAM << 45;
    C->rcx = ib4;
    C->r8 = n4;
    C->r9 = ob;
    stk(0, NFR * pk_bytes);
    stk(1, sb4);
    stk(2, 64);
    stk(3, 0);
    CALL(shim_sceAjmBatchJobRunBufferRa);
    uint64_t end = C->rax;
    CHECK(end > batch);
    run_batch(batch, end);
    r = b5_sideband(sb4);
    CHECK(r.result == 0 && r.consumed == (int32_t)(2 + g_pklen[0]) && r.written == (int32_t)pk_bytes);
    destroy(inst);
}

// AnyPS5 #28208: S16 output of a loud stream (decoded float beyond full scale) is the libopus float
// decode, soft clipped per packet with memory carried across packets and jobs, stored as
// lrint(x * 32768) saturated (AnyPS5's oracle, exact). Against the libopus integer decoder it
// differs only on exact .5 ties, by 1 (libopus rounds ties per platform; lrint = nearest even, as
// x86 libopus). RESET and Initialize clear the memory; float output is not soft clipped.
static void test_soft_clip(void) {
    static uint8_t in[NFR * 1502];
    static int16_t ref[NFR * FRAME * 2], refsc[NFR * FRAME * 2], outb[NFR * FRAME * 2];
    static float ref_f[NFR * FRAME * 2], sc[NFR * FRAME * 2], outf[NFR * FRAME * 2];
    const size_t n = encode_stereo(1.4f, OPUS_APPLICATION_RESTRICTED_LOWDELAY, in, ref, ref_f);
    memcpy(sc, ref_f, sizeof(sc));
    float mem[2] = {0, 0};
    for (int p = 0; p < NFR; p++)
        opus_pcm_soft_clip(sc + p * FRAME * 2, FRAME, 2, mem);
    int over = 0, hard_differs = 0, nontie = 0, lib_d = 0;
    for (int i = 0; i < NFR * FRAME * 2; i++) {
        if (fabsf(ref_f[i]) > 1.0f) over++;
        float v = ref_f[i] > 1.0f ? 1.0f : (ref_f[i] < -1.0f ? -1.0f : ref_f[i]);
        float x = v * 32768.0f;
        if ((int16_t)lrintf(x > 32767.0f ? 32767.0f : x) != ref[i]) hard_differs++;
        double y = (double)sc[i] * 32768.0;
        long q = lrint(y);
        refsc[i] = (int16_t)(q > 32767 ? 32767 : (q < -32768 ? -32768 : q));
        if (refsc[i] != ref[i]) {
            lib_d++;
            if (abs(refsc[i] - ref[i]) != 1 || fabs(y - floor(y)) != 0.5) nontie++;
        }
    }
    CHECK(over > 100); // the decoded signal really exceeds full scale
    CHECK(hard_differs > 100); // and a hard clip would not give the libopus integer output
    CHECK(nontie == 0); // the oracle is the libopus integer decoder up to tie rounding
    CHECK(lib_d < 64);

    uint32_t ip[3];
    params(ip, 2, 48000, 0);
    uint32_t inst = create_instance(2u << 3);
    CHECK(control(inst, (uint64_t)AJM_CONTROL_INITIALIZE << 13, ip, 12) == 0);
    RunOut r = run(inst, in, n, (uint8_t *)outb, sizeof(outb), 0);
    CHECK(r.result == 0 && r.nframes == NFR);
    CHECK(maxdiff(outb, refsc, (size_t)NFR * FRAME * 2) == 0);
    // the soft clip memory after the job is libopus' (nonzero: the stream ends inside a clipped
    // half wave) ...
    float m8[2] = {0, 0};
    {
        float t[FRAME * 2];
        for (int p = 0; p < NFR; p++) {
            memcpy(t, ref_f + p * FRAME * 2, sizeof(t));
            opus_pcm_soft_clip(t, FRAME, 2, m8);
        }
    }
    pthread_mutex_lock(&g_ajm_lock);
    AjmInstance *ai = get_instance_locked(inst);
    CHECK(ai && m8[0] != 0.0f && ai->opus_softclip_mem[0] == m8[0] && ai->opus_softclip_mem[1] == m8[1]);
    pthread_mutex_unlock(&g_ajm_lock);
    // ... and RESET clears it with the decoder (a fresh decoder starts at 0.0, which ends any
    // carried-over curve at once, so only the state shows it); decoding again matches
    CHECK(control(inst, (uint64_t)AJM_CONTROL_RESET << 13, NULL, 0) == 0);
    pthread_mutex_lock(&g_ajm_lock);
    CHECK(ai->opus_softclip_mem[0] == 0.0f && ai->opus_softclip_mem[1] == 0.0f);
    pthread_mutex_unlock(&g_ajm_lock);
    r = run(inst, in, n, (uint8_t *)outb, sizeof(outb), 0);
    CHECK(maxdiff(outb, refsc, (size_t)NFR * FRAME * 2) == 0);
    // Initialize (no RESET) clears it too
    CHECK(control(inst, (uint64_t)AJM_CONTROL_INITIALIZE << 13, ip, 12) == 0);
    pthread_mutex_lock(&g_ajm_lock);
    CHECK(ai->opus_softclip_mem[0] == 0.0f && ai->opus_softclip_mem[1] == 0.0f);
    pthread_mutex_unlock(&g_ajm_lock);
    // the same stream in two jobs cut where the memory is nonzero (after the first packet that
    // ends inside a clipped half wave): the memory carries over from one job to the next
    int cutp = -1;
    {
        float t[FRAME * 2], m[2] = {0, 0};
        for (int p = 0; p < NFR - 1 && cutp < 0; p++) {
            memcpy(t, ref_f + p * FRAME * 2, sizeof(t));
            opus_pcm_soft_clip(t, FRAME, 2, m);
            if (m[0] != 0.0f || m[1] != 0.0f) cutp = p + 1;
        }
    }
    CHECK(cutp > 0);
    size_t cut = 0;
    for (int p = 0; p < cutp; p++)
        cut += 2 + (size_t)g_pklen[p];
    r = run(inst, in, cut, (uint8_t *)outb, sizeof(outb), 0);
    CHECK(r.nframes == (uint32_t)cutp);
    r = run(inst, in + cut, n - cut, (uint8_t *)outb + (size_t)cutp * FRAME * 4,
            sizeof(outb) - (size_t)cutp * FRAME * 4, 0);
    CHECK(r.nframes == (uint32_t)(NFR - cutp));
    CHECK(maxdiff(outb, refsc, (size_t)NFR * FRAME * 2) == 0);
    destroy(inst);

    // float output: the decoded samples, clamped to [-1, 1], no soft clip
    inst = create_instance((2u << 3) | (AJM_FORMAT_FLOAT << 7));
    CHECK(control(inst, (uint64_t)AJM_CONTROL_INITIALIZE << 13, ip, 12) == 0);
    r = run(inst, in, n, (uint8_t *)outf, sizeof(outf), 0);
    CHECK(r.result == 0 && r.written == NFR * FRAME * 8);
    int fbad = 0;
    for (int i = 0; i < NFR * FRAME * 2; i++) {
        float v = ref_f[i] > 1.0f ? 1.0f : (ref_f[i] < -1.0f ? -1.0f : ref_f[i]);
        if (outf[i] != v) fbad++;
    }
    CHECK(fbad == 0);
    destroy(inst);
}

static void test_init_errors(void) {
    uint32_t ip[3];
    uint32_t inst = create_instance(2u << 3);
    const int32_t fatal_ip = ORBIS_AJM_RESULT_INVALID_PARAM | ORBIS_AJM_RESULT_FATAL;
    params(ip, 3, 48000, 0);
    CHECK(control(inst, (uint64_t)AJM_CONTROL_INITIALIZE << 13, ip, 12) == fatal_ip);
    params(ip, 2, 44100, 0);
    CHECK(control(inst, (uint64_t)AJM_CONTROL_INITIALIZE << 13, ip, 12) == fatal_ip);
    params(ip, 2, 48000, 2);
    CHECK(control(inst, (uint64_t)AJM_CONTROL_INITIALIZE << 13, ip, 12) == fatal_ip);
    params(ip, 0, 48000, 0);
    CHECK(control(inst, (uint64_t)AJM_CONTROL_INITIALIZE << 13, ip, 12) == fatal_ip);
    CHECK(control(inst, (uint64_t)AJM_CONTROL_INITIALIZE << 13, ip, 4) == fatal_ip); // too short
    params(ip, 6, 48000, 1);
    CHECK(control(inst, (uint64_t)AJM_CONTROL_INITIALIZE << 13, ip, 12) ==
          (int32_t)(ORBIS_AJM_RESULT_TOO_MANY_CHANS | ORBIS_AJM_RESULT_FATAL)); // stereo instance
    params(ip, 2, 48000, 0);
    CHECK(control(inst, (uint64_t)AJM_CONTROL_INITIALIZE << 13, ip, 8) == 0); // 8 bytes: family 0
    regs0();
    C->rdi = cid;
    C->rsi = inst;
    CALL(shim_sceAjmInstanceDestroy);
}

static void test_multistream(int family) {
    int err;
    unsigned char map[4] = {0, 1, 2, 3};
    OpusMSEncoder *enc = opus_multistream_encoder_create(48000, 4, 2, 2, map, OPUS_APPLICATION_AUDIO, &err);
    CHECK(enc && err == 0);
    static float pcm[FRAME * 4];
    for (int i = 0; i < NFR; i++) {
        tone(pcm, 4, FRAME, i * FRAME);
        g_pklen[i] = opus_multistream_encode_float(enc, pcm, FRAME, g_pk[i], sizeof(g_pk[i]));
        CHECK(g_pklen[i] > 0);
    }
    opus_multistream_encoder_destroy(enc);
    static uint8_t in[NFR * 1502];
    size_t n = frame_input(in, NFR);
    OpusMSDecoder *dec = opus_multistream_decoder_create(48000, 4, 2, 2, map, &err);
    static int16_t ref[NFR * FRAME * 4], outb[NFR * FRAME * 4];
    for (int i = 0; i < NFR; i++)
        CHECK(opus_multistream_decode(dec, g_pk[i], g_pklen[i], ref + i * FRAME * 4, FRAME, 0) == FRAME);
    opus_multistream_decoder_destroy(dec);

    uint32_t inst = create_instance(4u << 3);
    uint32_t ip[3];
    params(ip, 4, 48000, (uint32_t)family);
    CHECK(control(inst, (uint64_t)AJM_CONTROL_INITIALIZE << 13, ip, 12) == 0);
    RunOut r = run(inst, in, n, (uint8_t *)outb, sizeof(outb), 0);
    CHECK(r.result == 0);
    CHECK(r.written == NFR * FRAME * 8 && r.nframes == NFR);
    CHECK(maxdiff(outb, ref, (size_t)NFR * FRAME * 4) <= 1);
    // reset: decoding the same stream again from fresh state gives the same output
    CHECK(control(inst, (uint64_t)AJM_CONTROL_RESET << 13, NULL, 0) == 0);
    r = run(inst, in, n, (uint8_t *)outb, sizeof(outb), 0);
    CHECK(r.total == (uint64_t)NFR * FRAME);
    CHECK(maxdiff(outb, ref, (size_t)NFR * FRAME * 4) <= 1);
    regs0();
    C->rdi = cid;
    C->rsi = inst;
    CALL(shim_sceAjmInstanceDestroy);
}

int main(void) {
    C = calloc(1, sizeof(GuestContext));
    C->mem_size = ARENA;
    C->mem_base = calloc(1, ARENA);
    C->fs_base = 0x2000;
    C->rsp = 0x6000;
    pinst = galloc(8);
    pbid = galloc(8);
    perr = galloc(64);
    uint64_t pctx = galloc(8);
    regs0();
    C->rsi = pctx;
    CALL(shim_sceAjmInitialize);
    CHECK((int32_t)C->rax == 0);
    cid = *(uint32_t *)H(pctx);

    // Switch off (default): codec 24 stays refused everywhere.
    unsetenv("NPS5_AJM_OPUS");
    CHECK(!ps4_ajm_opus_enabled());
    regs0();
    C->rdi = cid;
    C->rsi = AJM_CODEC_OPUS_DEC;
    CALL(shim_sceAjmModuleRegister);
    CHECK((uint32_t)C->rax == ORBIS_AJM_ERROR_INVALID_PARAMETER);
    regs0();
    C->rdi = cid;
    C->rsi = AJM_CODEC_OPUS_DEC;
    C->rdx = 2u << 3;
    C->rcx = pinst;
    CALL(shim_sceAjmInstanceCreate);
    CHECK((uint32_t)C->rax == ORBIS_AJM_ERROR_INVALID_PARAMETER);
    regs0();
    C->rdi = cid;
    C->rsi = 25;
    CALL(shim_sceAjmModuleRegister);
    CHECK((uint32_t)C->rax == ORBIS_AJM_ERROR_INVALID_PARAMETER);
    regs0();
    C->rdi = cid;
    C->rsi = 14;
    CALL(shim_sceAjmModuleRegister); // 14 unchanged: accepted as before
    CHECK((int32_t)C->rax == 0);

    setenv("NPS5_AJM_OPUS", "0", 1);
    CHECK(!ps4_ajm_opus_enabled());
    setenv("NPS5_AJM_OPUS", "1", 1);
    CHECK(ps4_ajm_opus_enabled());
    // enabled, instance before register: not registered
    regs0();
    C->rdi = cid;
    C->rsi = AJM_CODEC_OPUS_DEC;
    C->rdx = 2u << 3;
    C->rcx = pinst;
    CALL(shim_sceAjmInstanceCreate);
    CHECK((uint32_t)C->rax == ORBIS_AJM_ERROR_CODEC_NOT_REGISTERED);
    regs0();
    C->rdi = cid;
    C->rsi = AJM_CODEC_OPUS_DEC;
    CALL(shim_sceAjmModuleRegister);
    CHECK((int32_t)C->rax == 0);
    regs0();
    C->rdi = cid;
    C->rsi = AJM_CODEC_OPUS_DEC;
    CALL(shim_sceAjmModuleRegister);
    CHECK((uint32_t)C->rax == ORBIS_AJM_ERROR_CODEC_ALREADY_REGISTERED);

    test_init_errors();
    test_stereo();
    test_ps5_whole_input();
    test_soft_clip();
    test_multistream(1);
    test_multistream(255);

    regs0();
    C->rdi = cid;
    C->rsi = AJM_CODEC_OPUS_DEC;
    CALL(shim_sceAjmModuleUnregister);
    CHECK((int32_t)C->rax == 0);
    ps4_ajm_destroy();
    printf(fails ? "AJM OPUS FAIL (%d)\n" : "AJM OPUS OK\n", fails);
    return fails != 0;
}
