// Host test of the libSceAjm batch builder and worker (m2-hlesys) over the real minimp3 decoder:
// builds a batch with sceAjmBatchJobControlBufferRa + sceAjmBatchJobRunBufferRa (the PS5 buffer
// builders), starts it, waits, and checks the decoded frame through ps4_ajm_instance_stats.
// Then the PS5 SceAjmBatchInfo builders: DecodeSplit, SetGaplessDecode, SetResampleParametersEx,
// GetResampleInfo, the NPS5_AJM5_STRICT Decode, and the resampler on synthetic ramps.
// Built and run by tools/ajm_unit.sh (the unit includes ps4_ajm.c for its static helpers).
// No guest code runs.
#include "recomp_runtime.h"
#include "nps5_diag.h"
#include "ps4_ajm.c"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

uint8_t g_nps5_level[NPS5_S_COUNT];
void nps5_log(int s, int l, const char *fmt, ...) { (void)s; (void)l; (void)fmt; }
void nps5_log_compat(int s, int l, const char *tag, const char *fmt, ...) { (void)s; (void)l; (void)tag; (void)fmt; }

#define ARENA (16ULL << 20)
static GuestContext *C;
static int fails;
#define CHECK(c) do { if (!(c)) { printf("FAIL %s:%d %s\n", __FILE__, __LINE__, #c); fails++; } } while (0)
#define H(a) ((uint8_t *)C->mem_base + (a))
#define CALL(fn) do { uint64_t rsp0 = C->rsp; fn(C); C->rsp = rsp0; } while (0)
static uint64_t bump = 0x100000;
static uint64_t galloc(size_t n) { uint64_t r = bump; bump += (n + 63) & ~63ULL; return r; }
static void regs0(void) { C->rdi = C->rsi = C->rdx = C->rcx = C->r8 = C->r9 = 0; }
// Stack args of a SysV call: [rsp] = return address, [rsp+8..] = 7th argument on.
static void stk(int i, uint64_t v) { *(uint64_t *)H(C->rsp + 8 + 8 * (uint64_t)i) = v; }

// ---- resampler core on synthetic mono S16 ramps (sample i = 100 * i) ----
static AjmParsedJob rs_job;
static int16_t rs_out[256];
static size_t rs_run(AjmInstance *in, size_t frames_in, size_t room) {
    int16_t ramp[128];
    for (size_t i = 0; i < frames_in; i++)
        ramp[i] = (int16_t)(100 * i);
    memset(&rs_job, 0, sizeof(rs_job));
    memset(rs_out, 0x55, sizeof(rs_out));
    rs_job.output_bufs[0] = rs_out;
    rs_job.output_sizes[0] = room * 2;
    rs_job.num_outputs = 1;
    AjmOut o = {.job = &rs_job, .idx = 0, .off = 0};
    CHECK(ajm_rs_push(in, (const uint8_t *)ramp, frames_in, 1));
    return ajm_rs_produce(in, &o, 1);
}

static void test_resampler_core(void) {
    AjmInstance in;
    // ratio 2: every second input frame, exactly (t = 0)
    memset(&in, 0, sizeof(in));
    in.format = AJM_FORMAT_S16;
    in.rs_set = true;
    in.rs_ratio = 2.0f;
    CHECK(ajm_rs_active(&in));
    size_t n = rs_run(&in, 64, 200);
    CHECK(n == 31);
    for (size_t k = 0; k < n; k++)
        CHECK(rs_out[k] == (int16_t)(200 * k));
    CHECK(ajm_rs_held(&in) == 2); // two look-ahead frames wait for the next push
    CHECK(in.rs_nframes == 3 && in.rs_pos == 1.0);
    free(in.rs_frames);

    // ratio 0.5: midpoints; Catmull-Rom is exact on a line once past the lead-in segment
    memset(&in, 0, sizeof(in));
    in.format = AJM_FORMAT_S16;
    in.rs_set = true;
    in.rs_ratio = 0.5f;
    n = rs_run(&in, 32, 200);
    CHECK(n == 60); // positions 1.0 .. 30.5 step 0.5 (< 31 = stored frames - 2)
    CHECK(rs_out[0] == 0);
    for (size_t k = 2; k < n; k++)
        CHECK(rs_out[k] == (int16_t)(50 * k));
    free(in.rs_frames);

    // ratio 1.0 changing by +0.5 per output frame: positions 1, 2, 3.5, 5.5, 8
    memset(&in, 0, sizeof(in));
    in.format = AJM_FORMAT_S16;
    in.rs_set = true;
    in.rs_ratio = 1.0f;
    in.rs_change = 0.5f;
    n = rs_run(&in, 12, 5);
    CHECK(n == 5);
    CHECK(rs_out[0] == 0 && rs_out[1] == 100 && rs_out[2] == 250 && rs_out[3] == 450 && rs_out[4] == 700);
    CHECK(in.rs_ratio == 3.5f);
    CHECK(rs_out[5] == 0x5555); // room was 5 frames: nothing past it
    free(in.rs_frames);

    // output room limits production; the rest stays held for the next job
    memset(&in, 0, sizeof(in));
    in.format = AJM_FORMAT_S16;
    in.rs_set = true;
    in.rs_ratio = 1.0f;
    n = rs_run(&in, 20, 4);
    CHECK(n == 4);
    CHECK(ajm_rs_held(&in) == 16); // 21 stored (lead-in + 20), positions 1..4 used, next is 5
    free(in.rs_frames);

    // unset reads as ratio 1.0 and is inactive; S16 output saturates
    memset(&in, 0, sizeof(in));
    CHECK(!ajm_rs_active(&in));
    CHECK(ajm_rs_ratio(&in) == 1.0f);
    uint8_t b[2];
    ajm_pcm_store(40000.0, b, AJM_FORMAT_S16);
    CHECK(*(int16_t *)b == 32767);
}

static void test_gapless_set(void) {
    AjmInstance in;
    memset(&in, 0, sizeof(in));
    OrbisAjmSidebandGaplessDecode p = {1000, 100, 0};
    ajm5_set_gapless(&in, &p, true);
    CHECK(in.gapless.current.total_samples == 1000 && in.gapless.current.skip_samples == 100);
    // 400 produced, all 100 skipped; without reset a new total / skip apply to what is done
    in.gapless.current.total_samples = 600;
    in.gapless.current.skip_samples = 0;
    in.total_samples = 400;
    OrbisAjmSidebandGaplessDecode q = {1500, 120, 0};
    ajm5_set_gapless(&in, &q, false);
    CHECK(in.gapless.init.total_samples == 1500 && in.gapless.current.total_samples == 1100);
    CHECK(in.gapless.init.skip_samples == 120 && in.gapless.current.skip_samples == 20);
    OrbisAjmSidebandGaplessDecode r = {300, 0, 0}; // total below what is done: segment ends
    ajm5_set_gapless(&in, &r, false);
    CHECK(in.gapless.current.total_samples == 0 && ajm_gapless_end(&in));
    ajm5_set_gapless(&in, &r, true); // reset restarts the counters
    CHECK(in.gapless.current.total_samples == 300 && in.total_samples == 0);
}

// ---- PS5 SceAjmBatchInfo builders end to end (MP3 silence, stereo S16) ----
static uint32_t g_cid;
static uint64_t binfo, bbuf, perr5, pbid5;
static void b5_init(uint64_t size) {
    regs0();
    C->rdi = bbuf;
    C->rsi = size;
    C->rdx = binfo;
    CALL(shim_sceAjmBatchInitialize);
    CHECK((int32_t)C->rax == 0);
}
static void b5_run(void) {
    regs0();
    C->rdi = g_cid;
    C->rsi = binfo;
    C->rcx = perr5;
    C->r8 = pbid5;
    CALL(shim_sceAjmBatchStart);
    CHECK((int32_t)C->rax == 0);
    regs0();
    C->rdi = g_cid;
    C->rsi = *(uint32_t *)H(pbid5);
    C->rdx = 5000;
    C->rcx = perr5;
    CALL(shim_sceAjmBatchWait);
    CHECK((int32_t)C->rax == 0);
}
static uint32_t mp3_instance(void) {
    uint64_t pinst = galloc(8);
    regs0();
    C->rdi = g_cid;
    C->rsi = AJM_CODEC_MP3_DEC;
    C->rdx = 2ULL << 3;
    C->rcx = pinst;
    CALL(shim_sceAjmInstanceCreate);
    CHECK((int32_t)C->rax == 0);
    return *(uint32_t *)H(pinst);
}
static uint64_t mp3_frame(void) {
    uint64_t in = galloc(512);
    memset(H(in), 0, 512);
    H(in)[0] = 0xFF;
    H(in)[1] = 0xFB;
    H(in)[2] = 0x90;
    H(in)[3] = 0x00;
    return in;
}
static void b5_job_init(uint32_t inst, uint64_t res) {
    regs0();
    C->rdi = binfo;
    C->rsi = inst;
    C->r8 = res;
    CALL(shim_sceAjmBatchJobInitialize);
    CHECK((int32_t)C->rax == 0);
}

static void test_ps5_builders(void) {
    binfo = galloc(24);
    bbuf = galloc(4096);
    perr5 = galloc(64);
    pbid5 = galloc(8);
    uint64_t in = mp3_frame();
    uint64_t r0 = galloc(64), r1 = galloc(64), r2 = galloc(64), r3 = galloc(64);
    uint64_t o1 = galloc(4096), o2 = galloc(4096);
    uint64_t ilist = galloc(64), olist = galloc(64);

    // DecodeSplit: the 417-byte frame in two input pieces, the PCM over two outputs
    uint32_t a = mp3_instance();
    b5_init(4096);
    b5_job_init(a, r0);
    memset(H(o1), 0xAA, 4096);
    memset(H(o2), 0xAA, 4096);
    memset(H(r1), 0xCC, 64);
    uint64_t *il = (uint64_t *)H(ilist), *ol = (uint64_t *)H(olist);
    il[0] = in;
    il[1] = 200;
    il[2] = in + 200;
    il[3] = 217;
    ol[0] = o1;
    ol[1] = 1000;
    ol[2] = o2;
    ol[3] = 4000;
    regs0();
    C->rdi = binfo;
    C->rsi = a;
    C->rdx = ilist;
    C->rcx = 2;
    C->r8 = olist;
    C->r9 = 2;
    stk(0, r1);
    CALL(shim_sceAjmBatchJobDecodeSplit);
    CHECK((int32_t)C->rax == 0);
    b5_run();
    CHECK(*(int32_t *)H(r1) == 0);
    CHECK(*(int32_t *)H(r1 + 8) == 417); // input consumed over both pieces
    CHECK(*(int32_t *)H(r1 + 12) == 4608); // 1152 stereo S16 frames over both outputs
    CHECK(*(uint64_t *)H(r1 + 16) == 1152);
    CHECK(H(r1)[24] == 0xCC); // 24-byte sideband, nothing past it
    int ok = 1;
    for (int i = 0; i < 1000; i++)
        ok &= H(o1)[i] == 0;
    for (int i = 0; i < 3608; i++)
        ok &= H(o2)[i] == 0;
    ok &= H(o1)[1000] == 0xAA && H(o2)[3608] == 0xAA;
    CHECK(ok);

    // SetResampleParametersEx rejects a non-positive / non-finite ratio and a non-finite change
    b5_init(4096);
    regs0();
    C->rdi = binfo;
    C->rsi = a;
    C->xmm[0].f32[0] = 0.0f;
    C->xmm[1].f32[0] = 0.0f;
    C->rcx = r0;
    CALL(shim_sceAjmBatchJobSetResampleParametersEx);
    CHECK((uint32_t)C->rax == ORBIS_AJM_ERROR_INVALID_PARAMETER);
    regs0();
    C->rdi = binfo;
    C->rsi = a;
    C->xmm[0].f32[0] = 1.0f;
    C->xmm[1].f32[0] = __builtin_nanf("");
    CALL(shim_sceAjmBatchJobSetResampleParametersEx);
    CHECK((uint32_t)C->rax == ORBIS_AJM_ERROR_INVALID_PARAMETER);
    CHECK(*(uint64_t *)H(binfo + 8) == 0); // nothing appended

    // ratio 2: the next frame comes out at half length; GetResampleInfo reports ratio and held
    float *fr = NULL;
    (void)fr;
    regs0();
    C->rdi = binfo;
    C->rsi = a;
    C->xmm[0].f32[0] = 2.0f;
    C->xmm[1].f32[0] = 0.0f;
    C->rcx = r0;
    CALL(shim_sceAjmBatchJobSetResampleParametersEx);
    CHECK((int32_t)C->rax == 0);
    C->xmm[0].f32[0] = 7.0f; // the batch keeps its own copy of the parameters
    memset(H(r1), 0xCC, 64);
    regs0();
    C->rdi = binfo;
    C->rsi = a;
    C->rdx = ilist;
    C->rcx = 2;
    C->r8 = olist;
    C->r9 = 2;
    stk(0, r1);
    CALL(shim_sceAjmBatchJobDecodeSplit);
    CHECK((int32_t)C->rax == 0);
    memset(H(r2), 0xCC, 64);
    regs0();
    C->rdi = binfo;
    C->rsi = a;
    C->rdx = r2;
    CALL(shim_sceAjmBatchJobGetResampleInfo);
    CHECK((int32_t)C->rax == 0);
    b5_run();
    CHECK(*(int32_t *)H(r0) == 0);
    CHECK(*(int32_t *)H(r1 + 8) == 417);
    CHECK(*(int32_t *)H(r1 + 12) == 575 * 4); // positions 1, 3, .. 1149 of 1153 stored frames
    CHECK(*(int32_t *)H(r2) == 0);
    CHECK(*(float *)H(r2 + 8) == 2.0f);
    CHECK(*(int32_t *)H(r2 + 12) == 2);
    CHECK(H(r2)[48] == 0xCC);

    // SetGaplessDecode copies its 8 bytes now; a gapless sideband read shows the state
    b5_init(4096);
    uint64_t gp = galloc(16);
    *(uint32_t *)H(gp) = 1000;
    *(uint16_t *)H(gp + 4) = 100;
    *(uint16_t *)H(gp + 6) = 0;
    regs0();
    C->rdi = binfo;
    C->rsi = a;
    C->rdx = gp;
    C->rcx = 1;
    C->r8 = r0;
    CALL(shim_sceAjmBatchJobSetGaplessDecode);
    CHECK((int32_t)C->rax == 0);
    *(uint32_t *)H(gp) = 5; // caller reuses its struct before the batch runs
    AjmBatchInfo *bi = (AjmBatchInfo *)H(binfo);
    memset(H(r3), 0xCC, 64);
    regs0();
    C->rdi = bi->p_buffer + bi->offset;
    C->rsi = a;
    C->rdx = (uint64_t)AJM_SIDEBAND_GAPLESS << 45;
    C->r9 = 0;
    stk(0, 0);
    stk(1, r3);
    stk(2, 16);
    stk(3, 0);
    CALL(shim_sceAjmBatchJobRunBufferRa);
    bi->offset = C->rax - bi->p_buffer;
    b5_run();
    CHECK(*(int32_t *)H(r0) == 0);
    CHECK(*(uint32_t *)H(r3 + 8) == 1000 && *(uint16_t *)H(r3 + 12) == 100);

    // A full batch buffer reports SCE_AJM_ERROR_JOB_CREATION
    b5_init(16);
    regs0();
    C->rdi = binfo;
    C->rsi = a;
    C->rdx = r2;
    CALL(shim_sceAjmBatchJobGetResampleInfo);
    CHECK((uint32_t)C->rax == ORBIS_AJM_ERROR_JOB_CREATION);
    // More than 16 buffers, or a NULL list with a count, is an invalid parameter
    b5_init(4096);
    regs0();
    C->rdi = binfo;
    C->rsi = a;
    C->rdx = ilist;
    C->rcx = 17;
    C->r8 = olist;
    C->r9 = 1;
    stk(0, r1);
    CALL(shim_sceAjmBatchJobDecodeSplit);
    CHECK((uint32_t)C->rax == ORBIS_AJM_ERROR_INVALID_PARAMETER);
    regs0();
    C->rdi = binfo;
    C->rsi = a;
    C->rdx = 0;
    C->rcx = 1;
    C->r8 = olist;
    C->r9 = 1;
    stk(0, r1);
    CALL(shim_sceAjmBatchJobDecodeSplit);
    CHECK((uint32_t)C->rax == ORBIS_AJM_ERROR_INVALID_PARAMETER);

    // sceAjmBatchJobDecode: 16-byte sideband by default, 24 with NPS5_AJM5_STRICT=1
    for (int strict = 0; strict < 2; strict++) {
        if (strict)
            setenv("NPS5_AJM5_STRICT", "1", 1);
        else
            unsetenv("NPS5_AJM5_STRICT");
        uint32_t d = mp3_instance();
        b5_init(4096);
        b5_job_init(d, r0);
        memset(H(r1), 0xCC, 64);
        regs0();
        C->rdi = binfo;
        C->rsi = d;
        C->rdx = in;
        C->rcx = 417;
        C->r8 = o1;
        C->r9 = 8192;
        stk(0, r1); // o1 + o2: one region
        CALL(shim_sceAjmBatchJobDecode);
        CHECK((int32_t)C->rax == 0);
        b5_run();
        CHECK(*(int32_t *)H(r1) == 0);
        if (strict) {
            CHECK(*(int32_t *)H(r1 + 8) == 417 && *(int32_t *)H(r1 + 12) == 4608);
        } else {
            CHECK(*(uint32_t *)H(r1 + 8) == 0xCCCCCCCC); // the stream part does not fit in 16 bytes
        }
        CHECK(H(r1)[24] == 0xCC);
        regs0();
        C->rdi = g_cid;
        C->rsi = d;
        CALL(shim_sceAjmInstanceDestroy);
    }
    unsetenv("NPS5_AJM5_STRICT");

    // NPS5_UNRESOLVED_RET0 titles keep the unbound answer (0, nothing appended) unless NPS5_HLE2612=1
    setenv("NPS5_UNRESOLVED_RET0", "1", 1);
    b5_init(4096);
    regs0();
    C->rdi = binfo;
    C->rsi = a;
    C->rdx = r2;
    CALL(shim_sceAjmBatchJobGetResampleInfo);
    CHECK(C->rax == 0 && *(uint64_t *)H(binfo + 8) == 0);
    regs0();
    C->rdi = binfo;
    C->rsi = a;
    C->xmm[0].f32[0] = 0.0f;
    CALL(shim_sceAjmBatchJobSetResampleParametersEx);
    CHECK(C->rax == 0); // not even validated: the legacy answer
    setenv("NPS5_HLE2612", "1", 1);
    regs0();
    C->rdi = binfo;
    C->rsi = a;
    C->rdx = r2;
    CALL(shim_sceAjmBatchJobGetResampleInfo);
    CHECK(C->rax == 0 && *(uint64_t *)H(binfo + 8) != 0);
    unsetenv("NPS5_HLE2612");
    unsetenv("NPS5_UNRESOLVED_RET0");
    regs0();
    C->rdi = g_cid;
    C->rsi = a;
    CALL(shim_sceAjmInstanceDestroy);
}

// sceAjmInitialize with a nonzero first argument: refused by default (nothing written), accepted with
// NPS5_AJM_INIT_ANY_RESERVED=1 (a working context: a codec registers on it, Finalize ends it).
static void test_init_reserved(void) {
    const uint64_t vals[3] = {1, 0x200000000ULL, ~0ULL};
    uint64_t pctx = galloc(8);
    for (int on = 0; on < 3; on++) {
        if (on == 1)
            setenv("NPS5_AJM_INIT_ANY_RESERVED", "1", 1);
        else if (on == 2)
            setenv("NPS5_AJM_INIT_ANY_RESERVED", "0", 1);
        else
            unsetenv("NPS5_AJM_INIT_ANY_RESERVED");
        for (int i = 0; i < 3; i++) {
            *(uint32_t *)H(pctx) = 0xDEADBEEF;
            regs0();
            C->rdi = vals[i];
            C->rsi = pctx;
            CALL(shim_sceAjmInitialize);
            if (on != 1) {
                CHECK((uint32_t)C->rax == ORBIS_AJM_ERROR_INVALID_PARAMETER);
                CHECK(*(uint32_t *)H(pctx) == 0xDEADBEEF);
                continue;
            }
            CHECK((int32_t)C->rax == 0);
            const uint32_t cid = *(uint32_t *)H(pctx);
            CHECK(cid != 0xDEADBEEF && cid != 0);
            regs0();
            C->rdi = cid;
            C->rsi = AJM_CODEC_AT9_DEC;
            CALL(shim_sceAjmModuleRegister);
            CHECK((int32_t)C->rax == 0);
            regs0();
            C->rdi = cid;
            CALL(shim_sceAjmFinalize);
            CHECK((int32_t)C->rax == 0);
        }
        // a NULL context pointer stays refused, switch or not
        regs0();
        C->rdi = 1;
        C->rsi = 0;
        CALL(shim_sceAjmInitialize);
        CHECK((uint32_t)C->rax == ORBIS_AJM_ERROR_INVALID_PARAMETER);
        // reserved 0 is unchanged
        regs0();
        C->rdi = 0;
        C->rsi = pctx;
        CALL(shim_sceAjmInitialize);
        CHECK((int32_t)C->rax == 0);
        regs0();
        C->rdi = *(uint32_t *)H(pctx);
        CALL(shim_sceAjmFinalize);
        CHECK((int32_t)C->rax == 0);
    }
    unsetenv("NPS5_AJM_INIT_ANY_RESERVED");
}

int main(void) {
  C = calloc(1, sizeof(GuestContext));
  C->mem_size = ARENA;
  C->mem_base = calloc(1, ARENA);
  C->fs_base = 0x2000;
  C->rsp = 0x6000;

  uint64_t pctx = galloc(8), pinst = galloc(8), pbid = galloc(8), perr = galloc(64);
  regs0(); C->rsi = pctx; CALL(shim_sceAjmInitialize); CHECK((int32_t)C->rax == 0);
  uint32_t cid = *(uint32_t *)H(pctx);
  regs0(); C->rdi = cid; C->rsi = AJM_CODEC_MP3_DEC; CALL(shim_sceAjmModuleRegister); CHECK((int32_t)C->rax == 0);
  regs0(); C->rdi = cid; C->rsi = AJM_CODEC_MP3_DEC; C->rdx = 2ULL << 3 /* stereo, S16 */; C->rcx = pinst;
  CALL(shim_sceAjmInstanceCreate); CHECK((int32_t)C->rax == 0);
  uint32_t inst = *(uint32_t *)H(pinst);

  // One MPEG-1 Layer III frame of silence: 128 kbit/s, 44.1 kHz, no padding -> 417 bytes.
  uint64_t in = galloc(512), out = galloc(8192), sb = galloc(64), csb = galloc(64), batch = galloc(1024);
  memset(H(in), 0, 512);
  H(in)[0] = 0xFF; H(in)[1] = 0xFB; H(in)[2] = 0x90; H(in)[3] = 0x00;

  regs0(); C->rdi = batch; C->rsi = inst; C->rdx = (uint64_t)AJM_CONTROL_INITIALIZE << 13;
  C->rcx = 0; C->r8 = 0; C->r9 = csb; stk(0, 64); stk(1, 0);
  CALL(shim_sceAjmBatchJobControlBufferRa);
  uint64_t cur = C->rax; CHECK(cur > batch);

  regs0(); C->rdi = cur; C->rsi = inst; C->rdx = 0; C->rcx = in; C->r8 = 417; C->r9 = out;
  stk(0, 4608); stk(1, sb); stk(2, 64); stk(3, 0);
  CALL(shim_sceAjmBatchJobRunBufferRa);
  uint64_t end = C->rax; CHECK(end > cur);

  regs0(); C->rdi = cid; C->rsi = batch; C->rdx = end - batch; C->r8 = perr; C->r9 = pbid;
  CALL(shim_sceAjmBatchStartBuffer); CHECK((int32_t)C->rax == 0);
  regs0(); C->rdi = cid; C->rsi = *(uint32_t *)H(pbid); C->rdx = 5000; C->rcx = perr;
  CALL(shim_sceAjmBatchWait); CHECK((int32_t)C->rax == 0);
  CHECK(*(int32_t *)H(perr) == 0);

  PS4AjmInstanceStats st;
  CHECK(ps4_ajm_instance_stats(cid, inst, &st) == 0);
  CHECK(st.jobs == 2);
  CHECK(st.errors == 0);
  CHECK(st.frames_decoded == 1);
  CHECK(st.samples_out == 1152);
  int nz = 0;
  for (int i = 0; i < 4608; i++) nz |= H(out)[i];
  CHECK(nz == 0); // silence in, silence out

  // A batch naming an instance that does not exist reports the failure, not a crash.
  regs0(); C->rdi = cid; C->rsi = 0x7fff; CALL(shim_sceAjmInstanceDestroy);

  test_resampler_core();
  test_gapless_set();
  g_cid = cid;
  test_ps5_builders();
  test_init_reserved();
  ps4_ajm_destroy();
  printf(fails ? "AJM FAIL (%d)\n" : "AJM OK\n", fails);
  return fails != 0;
}
