// SPDX-License-Identifier: GPL-2.0-or-later

// libSceAjm HLE: ATRAC9 (libatrac9) and MP3 (minimp3) decoding on a worker thread per context.
//
// Debug env var:
//   PS4_AJM_LOG=1   log codec registration, instance creation and, every ~2 s (from the worker,
//                   after a batch), each live instance's jobs, frames, samples and errors.
// The destroy line with an instance's totals is always printed.
//   NPS5_AUDIO_STATS=1  time every job on the worker and every sceAjmBatchWait in the guest, for the "[audiostats] ajm"
//                   line of the AudioOut stats thread (nps5_ajm_stats_snapshot); off: nothing is timed.

#include "nps5_avstats.h"
#include "ps4_ajm.h"
#include "nps5_thunk.h"
#include <pthread.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <time.h>
#include <unistd.h>
#include <sys/time.h>
#include <stdbool.h>
#include <math.h>

#include "libatrac9.h"

#define MINIMP3_IMPLEMENTATION
#include "minimp3.h"

#define AJM_CODEC_LIMIT 32 // registered_codecs slots: ids below AJM_CODEC_MAX plus Opus (24)
#define MAX_AJM_CONTEXTS 16
#define MAX_AJM_INSTANCES 128
#define MAX_AJM_BATCHES 256
#define INSTANCE_ID_MASK 0x3FFF

// Private job kinds of the PS5 builders below, carried in job-flag bits 39..44. On the PS4 those
// bits are reserved (zero in every job a PS4 title builds), and the chunk records keep flag bits
// 32..51, so a PS4 batch never reaches the paths these select.
#define AJM5_PRIV_RESAMPLE_INFO (1ULL << 39) // write Result + SidebandResampleInfo
#define AJM5_PRIV_ALL_FRAMES (1ULL << 40) // ATRAC9, Opus (not resampling): decode all that fits
#define AJM5_PRIV_JOIN_INPUTS (1ULL << 41) // several input buffers are one bitstream
#define AJM5_PRIV_SET_GAPLESS (1ULL << 42) // control input: SidebandGaplessDecode
#define AJM5_PRIV_GAPLESS_RESET (1ULL << 43) // ... and restart the gapless counters
#define AJM5_PRIV_SET_RESAMPLE (1ULL << 44) // control input: float ratio, float change/sample
#define AJM5_PRIV_KINDS (AJM5_PRIV_RESAMPLE_INFO | AJM5_PRIV_SET_GAPLESS | AJM5_PRIV_SET_RESAMPLE)

#define FOURCC(a,b,c,d) ((uint32_t)(uint8_t)(a) | ((uint32_t)(uint8_t)(b) << 8) | ((uint32_t)(uint8_t)(c) << 16) | ((uint32_t)(uint8_t)(d) << 24))

enum AjmIdent {
    AjmIdentJob = 0,
    AjmIdentInputRunBuf = 1,
    AjmIdentInputControlBuf = 2,
    AjmIdentControlFlags = 3,
    AjmIdentRunFlags = 4,
    AjmIdentReturnAddressBuf = 6,
    AjmIdentInlineBuf = 7,
    AjmIdentOutputRunBuf = 17,
    AjmIdentOutputControlBuf = 18,
};

typedef struct {
    uint32_t val; // 6 bits ident, 20 bits payload, 6 bits reserved
} AjmChunkHeader;

static inline uint8_t chunk_ident(AjmChunkHeader h) { return (uint8_t)(h.val & 0x3F); }
static inline uint32_t chunk_payload(AjmChunkHeader h) { return (h.val >> 6) & 0xFFFFF; }
static inline AjmChunkHeader make_chunk_header(uint8_t ident, uint32_t payload) {
    AjmChunkHeader h;
    h.val = (ident & 0x3F) | ((payload & 0xFFFFF) << 6);
    return h;
}

typedef struct {
    AjmChunkHeader header;
    uint32_t size;
} AjmChunkJob;

typedef struct {
    AjmChunkHeader header;
    uint32_t flags_low;
} AjmChunkFlags;

typedef struct {
    AjmChunkHeader header;
    uint32_t size;
    void *p_address;
} AjmChunkBuffer;

typedef struct {
    uint8_t *cur;
    uint8_t *end;
} AjmStream;

static inline bool stream_has(AjmStream *s, size_t sz) {
    return (s->cur + sz <= s->end);
}

static inline void *stream_consume(AjmStream *s, size_t sz) {
    if (!stream_has(s, sz)) return NULL;
    void *p = s->cur;
    s->cur += sz;
    return p;
}

static const uint8_t s_at9_guid[16] = {
    0xD2, 0x42, 0xE1, 0x47, 0xBA, 0x36, 0x8D, 0x4D,
    0x88, 0xFC, 0x61, 0x65, 0x4F, 0x8C, 0x83, 0x6C
};

typedef struct {
    uint16_t fmt_type;
    uint16_t num_channels;
    uint32_t avg_sample_rate;
    uint32_t avg_byte_rate;
    uint16_t block_align;
    uint16_t bits_per_sample;
    uint16_t ext_size;
    uint16_t samples_per_block;
    uint32_t channel_mask;
    uint8_t guid[16];
    uint32_t version;
    uint8_t config_data[4];
    uint32_t reserved2;
} __attribute__((packed)) WaveFormatExtensible;

typedef struct {
    uint32_t sample_length;
    uint32_t encoder_delay;
    uint32_t encoder_padding;
} __attribute__((packed)) FactSampleData;

typedef struct {
    OrbisAjmSidebandGaplessDecode init;
    OrbisAjmSidebandGaplessDecode current;
} AjmGapless;

typedef struct {
    bool in_use;
    uint32_t id;
    uint32_t context_id;
    OrbisAjmCodecType codec_type;
    OrbisAjmFormatEncoding format;
    uint32_t channels;
    uint64_t flags;
    uint32_t codec_flags; // AjmInstanceFlags.codec (bits 32..59)
    bool is_initialized;

    uint64_t total_samples; // per-channel samples produced since last reset
    AjmGapless gapless;

    // AT9 state
    void *at9_handle;
    Atrac9CodecInfo at9_info;
    uint8_t at9_config[4];
    uint32_t superframe_bytes_remain;
    uint32_t at9_num_frames;

    // MP3 state
    mp3dec_t mp3d;
    bool mp3_inited;
    uint32_t mp3_channels;
    uint32_t mp3_hz;
    uint32_t mp3_bitrate_kbps;

    // Opus state (codec 24, NPS5_AJM_OPUS=1; see ps4_ajm_opus.inc.h)
    void *opus_dec;
    float *opus_f;
    uint32_t opus_ch;
    uint32_t opus_family;
    bool opus_layout_pending;
    int opus_streams;
    int opus_coupled;
    uint8_t opus_map[8];
    uint32_t opus_frames_last;
    float opus_softclip_mem[8]; // S16 soft clip memory, one per output channel

    // Common PCM intermediate buffer (one decoded frame)
    uint8_t *pcm_buffer;
    size_t pcm_buffer_cap;

    // PS5 resampler (sceAjmBatchJobSetResampleParametersEx), applied after gapless trimming.
    // Held decoded frames, interleaved; frame 0 is a repeated lead-in, rs_pos indexes them.
    bool rs_set; // ratio/change were set (unset reads as ratio 1.0, change 0)
    float rs_ratio; // input frames per output frame
    float rs_change; // added to rs_ratio after every output frame
    double rs_pos;
    double *rs_frames;
    size_t rs_nframes;
    size_t rs_cap; // doubles
    uint32_t rs_channels;

    PS4AjmInstanceStats stats; // see ps4_ajm.h
} AjmInstance;

#define MAX_AJM_OUTPUT_BUFS 16

typedef struct {
    uint32_t instance_id;
    uint64_t flags;
    void *input_buf;
    size_t input_size;
    void *input_bufs[MAX_AJM_OUTPUT_BUFS]; // every input run buffer, in order (input_buf = [0])
    size_t input_sizes[MAX_AJM_OUTPUT_BUFS];
    uint32_t num_inputs;
    void *output_bufs[MAX_AJM_OUTPUT_BUFS];
    size_t output_sizes[MAX_AJM_OUTPUT_BUFS];
    uint32_t num_outputs;
    void *control_in_buf;
    size_t control_in_size;
    void *control_out_buf;
    size_t control_out_size;
    void *return_addr;
    const void *chunk_addr;  // the job chunk inside the batch buffer
    uint32_t cmd_offset;     // its byte offset from the start of the batch buffer
} AjmParsedJob;

typedef struct AjmBatch {
    bool in_use;
    uint32_t id;
    uint32_t context_id;
    bool finished;
    bool canceled;
    pthread_mutex_t mutex;
    pthread_cond_t cond;
    AjmParsedJob *jobs;
    size_t num_jobs;
    size_t cap_jobs;
    // First job the engine could not run; written by the worker before `finished` is set and
    // read by sceAjmBatchWait after it, so the batch mutex orders both.
    bool has_error;
    int32_t error_code;
    const void *error_job_addr;
    uint32_t error_cmd_offset;
    const void *error_job_ra;
    struct AjmBatch *next;
} AjmBatch;

typedef struct {
    bool in_use;
    uint32_t id;
    bool registered_codecs[AJM_CODEC_LIMIT];

    pthread_t worker_thread;
    pthread_mutex_t queue_mutex;
    pthread_cond_t queue_cond;
    bool worker_stop;
    AjmBatch *queue_head;
    AjmBatch *queue_tail;
} AjmContext;

static pthread_mutex_t g_ajm_lock = PTHREAD_MUTEX_INITIALIZER;
static AjmContext g_ajm_contexts[MAX_AJM_CONTEXTS];
static AjmInstance g_ajm_instances[MAX_AJM_INSTANCES];
static AjmBatch g_ajm_batches[MAX_AJM_BATCHES];
static uint32_t g_next_batch_id = 1;
static _Atomic uint64_t g_ajm_st_frames; // NPS5_AUDIO_STATS: frames decoded by every job (cumulative, all instances)

// Result bits that make a job an error (see PS4AjmInstanceStats).
#define AJM_RESULT_ERROR_MASK                                                                   \
    (ORBIS_AJM_RESULT_NOT_INITIALIZED | ORBIS_AJM_RESULT_INVALID_DATA |                         \
     ORBIS_AJM_RESULT_INVALID_PARAM | ORBIS_AJM_RESULT_TOO_MANY_CHANS |                         \
     ORBIS_AJM_RESULT_UNSUPP_FLAG | ORBIS_AJM_RESULT_CODEC_ERROR | ORBIS_AJM_RESULT_FATAL)

#define AJM_LOG_PERIOD_US 2000000ULL
static int g_ajm_log = -1;
static uint64_t g_ajm_last_log_us = 0; // guarded by g_ajm_lock

static bool ajm_log_enabled(void) {
    if (g_ajm_log < 0) {
        const char *e = getenv("PS4_AJM_LOG");
        g_ajm_log = (e && *e && strcmp(e, "0") != 0) ? 1 : 0;
    }
    return g_ajm_log == 1;
}

static uint64_t ajm_now_us(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000ULL + (uint64_t)ts.tv_nsec / 1000ULL;
}

// The guest-visible id of an instance slot: slot | codec << 14.
static uint32_t ajm_instance_full_id(const AjmInstance *inst) {
    return inst->id | ((uint32_t)inst->codec_type << 14);
}

// Called with g_ajm_lock held.
static void ajm_log_destroyed(const AjmInstance *inst) {
    fprintf(stderr, "[AJM] instance 0x%x destroyed: jobs %llu, frames %llu, errors %llu\n",
            ajm_instance_full_id(inst), (unsigned long long)inst->stats.jobs,
            (unsigned long long)inst->stats.frames_decoded, (unsigned long long)inst->stats.errors);
}

// Called by the worker after a batch, without locks held: every AJM_LOG_PERIOD_US, one line per
// live instance.
static void ajm_log_maybe(void) {
    if (!ajm_log_enabled()) {
        return;
    }
    uint64_t now = ajm_now_us();
    pthread_mutex_lock(&g_ajm_lock);
    if (g_ajm_last_log_us != 0 && now - g_ajm_last_log_us < AJM_LOG_PERIOD_US) {
        pthread_mutex_unlock(&g_ajm_lock);
        return;
    }
    g_ajm_last_log_us = now;
    for (int i = 1; i < MAX_AJM_INSTANCES; i++) {
        const AjmInstance *inst = &g_ajm_instances[i];
        if (!inst->in_use) continue;
        fprintf(stderr, "[AJM] instance 0x%x: jobs %llu, frames %llu, samples %llu, errors %llu (last 0x%x)\n",
                ajm_instance_full_id(inst), (unsigned long long)inst->stats.jobs,
                (unsigned long long)inst->stats.frames_decoded,
                (unsigned long long)inst->stats.samples_out, (unsigned long long)inst->stats.errors,
                (uint32_t)inst->stats.last_error);
    }
    pthread_mutex_unlock(&g_ajm_lock);
}

static inline void *guest_to_host(GuestContext *ctx, uint64_t gaddr) {
    if (!ctx || !RECOMP_MEM_OK(ctx) || gaddr == 0) return NULL;
    if (gaddr >= (uintptr_t)ctx->mem_base && gaddr < (uintptr_t)ctx->mem_base + ctx->mem_size) {
        return (void *)gaddr;
    }
    return (void *)(ctx->mem_base + gaddr);
}

static AjmInstance *get_instance_locked(uint32_t instance_id) {
    uint32_t idx = instance_id & INSTANCE_ID_MASK;
    if (idx >= MAX_AJM_INSTANCES) return NULL;
    if (!g_ajm_instances[idx].in_use) return NULL;
    return &g_ajm_instances[idx];
}

static inline size_t ajm_sample_size(OrbisAjmFormatEncoding fmt) {
    return fmt == AJM_FORMAT_S16 ? 2 : 4;
}

static uint32_t ajm_channel_mask(uint32_t channels) {
    switch (channels) {
    case 1: return 0x0004;
    case 2: return 0x0003;
    case 4: return 0x0033;
    case 6: return 0x060F;
    case 8: return 0x063F;
    default: return 0;
    }
}

static bool ajm_ensure_pcm(AjmInstance *inst, size_t bytes) {
    if (inst->pcm_buffer_cap >= bytes) return true;
    uint8_t *p = (uint8_t *)realloc(inst->pcm_buffer, bytes);
    if (!p) return false;
    inst->pcm_buffer = p;
    inst->pcm_buffer_cap = bytes;
    return true;
}

// --- sparse output writer (split output buffers) ---
typedef struct {
    AjmParsedJob *job;
    uint32_t idx;
    size_t off;
} AjmOut;

static size_t ajm_out_remaining(const AjmOut *o) {
    size_t rem = 0;
    for (uint32_t i = o->idx; i < o->job->num_outputs; i++) {
        rem += o->job->output_sizes[i] - (i == o->idx ? o->off : 0);
    }
    return rem;
}

static size_t ajm_out_write(AjmOut *o, const uint8_t *src, size_t bytes) {
    size_t written = 0;
    while (bytes > 0 && o->idx < o->job->num_outputs) {
        size_t room = o->job->output_sizes[o->idx] - o->off;
        if (room == 0) { o->idx++; o->off = 0; continue; }
        size_t n = bytes < room ? bytes : room;
        memcpy((uint8_t *)o->job->output_bufs[o->idx] + o->off, src, n);
        o->off += n; src += n; bytes -= n; written += n;
    }
    return written;
}

// --- PS5 resampler: 4-point Catmull-Rom over the decoded frames, the ratio moving by rs_change
// per output frame (port of AnyPS5 libSceAjm.native ResamplerPush/ResamplerProduce, GPL-2.0).

static float ajm_rs_ratio(const AjmInstance *inst) { return inst->rs_set ? inst->rs_ratio : 1.0f; }

static bool ajm_rs_active(const AjmInstance *inst) {
    return (inst->rs_set && (inst->rs_ratio != 1.0f || inst->rs_change != 0.0f)) || inst->rs_nframes > 0;
}

static uint32_t ajm_rs_held(const AjmInstance *inst) {
    if (inst->rs_nframes == 0 || inst->rs_pos >= (double)inst->rs_nframes) return 0;
    return (uint32_t)(inst->rs_nframes - (size_t)inst->rs_pos);
}

static void ajm_rs_clear(AjmInstance *inst) {
    inst->rs_nframes = 0;
    inst->rs_pos = 1.0;
}

static double ajm_pcm_load(const uint8_t *p, OrbisAjmFormatEncoding fmt) {
    if (fmt == AJM_FORMAT_S16) {
        int16_t v;
        memcpy(&v, p, 2);
        return v;
    }
    if (fmt == AJM_FORMAT_S32) {
        int32_t v;
        memcpy(&v, p, 4);
        return v;
    }
    float f;
    memcpy(&f, p, 4);
    return f;
}

static void ajm_pcm_store(double v, uint8_t *p, OrbisAjmFormatEncoding fmt) {
    if (fmt == AJM_FORMAT_S16) {
        double r = v < -32768.0 ? -32768.0 : v > 32767.0 ? 32767.0 : v;
        int16_t s = (int16_t)lrint(r);
        memcpy(p, &s, 2);
    } else if (fmt == AJM_FORMAT_S32) {
        double r = v < -2147483648.0 ? -2147483648.0 : v > 2147483647.0 ? 2147483647.0 : v;
        int32_t s = (int32_t)llrint(r);
        memcpy(p, &s, 4);
    } else {
        float f = (float)v;
        memcpy(p, &f, 4);
    }
}

// Appends frames of interleaved PCM (the instance's output encoding). The first push of a stream
// also stores its first frame once more in front, as the left neighbour of position 1.0.
static bool ajm_rs_push(AjmInstance *inst, const uint8_t *pcm, size_t frames, uint32_t ch) {
    if (frames == 0 || ch == 0) return true;
    if (inst->rs_channels != ch) {
        ajm_rs_clear(inst);
        inst->rs_channels = ch;
    }
    const size_t ss = ajm_sample_size(inst->format);
    const bool lead = inst->rs_nframes == 0;
    const size_t need = (inst->rs_nframes + frames + (lead ? 1 : 0)) * ch;
    if (need > inst->rs_cap) {
        size_t ncap = inst->rs_cap ? inst->rs_cap : 4096;
        while (ncap < need)
            ncap *= 2;
        double *p = (double *)realloc(inst->rs_frames, ncap * sizeof(double));
        if (!p) return false;
        inst->rs_frames = p;
        inst->rs_cap = ncap;
    }
    double *dst = inst->rs_frames + inst->rs_nframes * ch;
    if (lead) {
        for (uint32_t c = 0; c < ch; c++)
            dst[c] = ajm_pcm_load(pcm + (size_t)c * ss, inst->format);
        dst += ch;
        inst->rs_nframes = 1;
        inst->rs_pos = 1.0;
    }
    for (size_t i = 0; i < frames * ch; i++)
        dst[i] = ajm_pcm_load(pcm + i * ss, inst->format);
    inst->rs_nframes += frames;
    return true;
}

static double ajm_catmull_rom(double p0, double p1, double p2, double p3, double t) {
    return p1 + 0.5 * t * (p2 - p0 + t * (2.0 * p0 - 5.0 * p1 + 4.0 * p2 - p3 + t * (3.0 * (p1 - p2) + p3 - p0)));
}

// Writes resampled frames while a whole frame fits in out and two frames of look-ahead exist,
// then drops the held frames no later output can need. Returns the frames written.
static size_t ajm_rs_produce(AjmInstance *inst, AjmOut *out, uint32_t ch) {
    if (inst->rs_nframes == 0 || ch == 0 || ch != inst->rs_channels || ch > 16) return 0;
    const size_t ss = ajm_sample_size(inst->format);
    const size_t fb = (size_t)ch * ss;
    const size_t avail = inst->rs_nframes;
    const double *f = inst->rs_frames;
    uint8_t frame[16 * 4];
    size_t produced = 0;
    while (ajm_out_remaining(out) >= fb) {
        if (avail <= 2 || inst->rs_pos >= (double)(avail - 2)) break;
        const size_t idx = (size_t)inst->rs_pos;
        const double t = inst->rs_pos - (double)idx;
        for (uint32_t c = 0; c < ch; c++) {
            double v = ajm_catmull_rom(f[(idx - 1) * ch + c], f[idx * ch + c], f[(idx + 1) * ch + c],
                                       f[(idx + 2) * ch + c], t);
            ajm_pcm_store(v, frame + (size_t)c * ss, inst->format);
        }
        ajm_out_write(out, frame, fb);
        produced++;
        inst->rs_pos += ajm_rs_ratio(inst);
        if (inst->rs_change != 0.0f) {
            float r = inst->rs_ratio + inst->rs_change;
            inst->rs_ratio = r < 0.0f ? 0.0f : r;
        }
    }
    const size_t index = inst->rs_pos >= (double)avail ? avail : (size_t)inst->rs_pos;
    if (index > 1) {
        memmove(inst->rs_frames, inst->rs_frames + (index - 1) * ch, (avail - (index - 1)) * ch * sizeof(double));
        inst->rs_nframes -= index - 1;
        inst->rs_pos -= (double)(index - 1);
    }
    return produced;
}

// --- ATRAC9 helpers ---
static bool at9_init(AjmInstance *inst, const uint8_t *cfg) {
    memcpy(inst->at9_config, cfg, 4);
    if (cfg[0] != 0xFE) {
        // Not a standalone ATRAC9 config (likely relies on stream RIFF/WAVE header); defer init
        return false;
    }
    if (inst->at9_handle) {
        Atrac9ReleaseHandle(inst->at9_handle);
        inst->at9_handle = NULL;
    }
    inst->is_initialized = false;
    inst->at9_handle = Atrac9GetHandle();
    if (!inst->at9_handle) return false;
    int ret = Atrac9InitDecoder(inst->at9_handle, inst->at9_config);
    if (ret != 0) {
        return false;
    }
    Atrac9GetCodecInfo(inst->at9_handle, &inst->at9_info);
    if (inst->at9_info.channels <= 0 || inst->at9_info.frameSamples <= 0 ||
        inst->at9_info.framesInSuperframe <= 0) {
        return false;
    }
    if (!ajm_ensure_pcm(inst, (size_t)inst->at9_info.frameSamples * inst->at9_info.channels * 4)) {
        return false;
    }
    inst->superframe_bytes_remain = (uint32_t)inst->at9_info.superframeSize;
    inst->at9_num_frames = 0;
    inst->is_initialized = true;
    return true;
}

// Parse a RIFF/WAVE AT9 header; on success advances *pin past the header to the
// start of the 'data' chunk payload.
static bool at9_parse_riff(AjmInstance *inst, uint8_t **pin, size_t *prem) {
    const uint8_t *data = *pin;
    size_t size = *prem;
    if (size < 12) return false;
    if (memcmp(data, "RIFF", 4) != 0 || memcmp(data + 8, "WAVE", 4) != 0) return false;

    size_t offset = 12;
    while (offset + 8 <= size) {
        uint32_t chunk_tag, chunk_len;
        memcpy(&chunk_tag, data + offset, 4);
        memcpy(&chunk_len, data + offset + 4, 4);
        offset += 8;
        if (chunk_tag == FOURCC('d','a','t','a')) {
            *pin += offset;
            *prem -= offset;
            return true;
        }
        if (offset + chunk_len > size) break;

        if (chunk_tag == FOURCC('f','m','t',' ') && chunk_len >= sizeof(WaveFormatExtensible)) {
            WaveFormatExtensible fmt;
            memcpy(&fmt, data + offset, sizeof(fmt));
            if (fmt.fmt_type == 0xFFFE && memcmp(fmt.guid, s_at9_guid, 16) == 0) {
                at9_init(inst, fmt.config_data);
            }
        } else if (chunk_tag == FOURCC('f','a','c','t') && chunk_len >= 8) {
            FactSampleData fact = {0};
            memcpy(&fact, data + offset, chunk_len >= sizeof(fact) ? sizeof(fact) : chunk_len);
            inst->gapless.init.total_samples = fact.sample_length;
            inst->gapless.init.skip_samples = (uint16_t)fact.encoder_delay;
            inst->gapless.init.skipped_samples = 0;
            inst->gapless.current = inst->gapless.init;
        }
        offset += (chunk_len + 1) & ~1u;
    }
    // No data chunk found inside this buffer: consume what we parsed.
    if (offset > size) offset = size;
    *pin += offset;
    *prem -= offset;
    return true;
}

static inline bool ajm_gapless_end(const AjmInstance *inst);
#include "ps4_ajm_opus.inc.h"

// Codec ids the module accepts: those below AJM_CODEC_MAX, plus Opus when NPS5_AJM_OPUS=1.
static bool ajm_codec_ok(uint32_t codec) {
    return codec < AJM_CODEC_MAX || (codec == AJM_CODEC_OPUS_DEC && ps4_ajm_opus_enabled());
}

static void ajm_instance_reset(AjmInstance *inst) {
    inst->total_samples = 0;
    memset(&inst->gapless, 0, sizeof(inst->gapless));
    ajm_rs_clear(inst);
    if (inst->codec_type == AJM_CODEC_AT9_DEC) {
        if (inst->is_initialized) {
            uint8_t cfg[4];
            memcpy(cfg, inst->at9_config, 4);
            at9_init(inst, cfg);
        }
    } else if (inst->codec_type == AJM_CODEC_MP3_DEC) {
        mp3dec_init(&inst->mp3d);
        inst->mp3_inited = true;
    } else if ((uint32_t)inst->codec_type == AJM_CODEC_OPUS_DEC) {
        ajm_opus_reset(inst);
    }
}

static inline bool ajm_gapless_end(const AjmInstance *inst) {
    return inst->gapless.init.total_samples != 0 && inst->gapless.current.total_samples == 0;
}

static void ajm_apply_gapless_input(AjmInstance *inst, const OrbisAjmSidebandGaplessDecode *p, bool fresh) {
    AjmGapless *g = &inst->gapless;
    if (fresh) {
        g->init.total_samples = p->total_samples;
        g->init.skip_samples = p->skip_samples;
        g->init.skipped_samples = 0;
        g->current = g->init;
        return;
    }
    if (p->total_samples != 0) {
        uint32_t mx = p->total_samples > g->init.total_samples ? p->total_samples : g->init.total_samples;
        g->current.total_samples += mx - g->init.total_samples;
        g->init.total_samples = mx;
    }
    if (p->skip_samples != 0) {
        uint16_t mx = p->skip_samples > g->init.skip_samples ? p->skip_samples : g->init.skip_samples;
        g->current.skip_samples += mx - g->init.skip_samples;
        g->init.skip_samples = mx;
    }
}

// Decode AT9 frames. Returns AJM result bits.
static int32_t at9_decode(AjmInstance *inst, AjmParsedJob *job, uint8_t **pin, size_t *prem,
                          AjmOut *out, uint32_t run_flags, bool has_mframe, uint32_t *frames_out,
                          int32_t *internal_result) {
    int32_t result = 0;
    uint32_t frames = 0;
    (void)job;

    if (*prem >= 12 && memcmp(*pin, "RIFF", 4) == 0) {
        if (at9_parse_riff(inst, pin, prem)) {
            inst->total_samples = 0;
        }
    }
    if (!inst->is_initialized || !inst->at9_handle) {
        *frames_out = 0;
        return ORBIS_AJM_RESULT_NOT_INITIALIZED;
    }

    const uint32_t ch = (uint32_t)inst->at9_info.channels;
    const uint32_t fs = (uint32_t)inst->at9_info.frameSamples;
    const size_t ss = ajm_sample_size(inst->format);
    const int nointerleave = (inst->codec_flags & AJM_AT9_FLAG_NON_INTERLEAVED) ? 1 : 0;

    while (*prem > 0 && ajm_out_remaining(out) > 0 && !ajm_gapless_end(inst)) {
        AjmGapless *g = &inst->gapless;
        // AT9 frames inside a superframe are variable length; only the superframe
        // size is fixed. Never decode from an incomplete superframe: libatrac9 would
        // zero-fill past the end, produce garbage and desync the stream. Leave the
        // remainder unconsumed so the game resubmits it with more data.
        if (*prem < inst->superframe_bytes_remain) {
            if (frames == 0) result |= ORBIS_AJM_RESULT_PARTIAL_INPUT;
            break;
        }
        uint32_t max_samples = g->init.total_samples != 0
                                   ? (g->current.total_samples < fs ? g->current.total_samples : fs)
                                   : fs;
        uint32_t skip_need = g->current.skip_samples < max_samples ? g->current.skip_samples : max_samples;
        size_t need = (size_t)(max_samples - skip_need) * ch * ss;
        if (ajm_out_remaining(out) < need) {
            if (!has_mframe || frames == 0) result |= ORBIS_AJM_RESULT_NOT_ENOUGH_ROOM;
            break;
        }

        int bytes_used = 0;
        int ret;
        int in_sz = *prem > 0x7FFFFFFF ? 0x7FFFFFFF : (int)*prem;
        if (inst->format == AJM_FORMAT_S32) {
            ret = Atrac9DecodeS32(inst->at9_handle, *pin, in_sz, (int *)inst->pcm_buffer, &bytes_used, nointerleave);
        } else if (inst->format == AJM_FORMAT_FLOAT) {
            ret = Atrac9DecodeF32(inst->at9_handle, *pin, in_sz, (float *)inst->pcm_buffer, &bytes_used, nointerleave);
        } else {
            ret = Atrac9Decode(inst->at9_handle, *pin, in_sz, (short *)inst->pcm_buffer, &bytes_used, nointerleave);
        }
        if (ret != 0) {
            result |= ORBIS_AJM_RESULT_CODEC_ERROR | ORBIS_AJM_RESULT_INVALID_DATA;
            *internal_result = ret;
            break;
        }
        if (bytes_used < 0) bytes_used = 0;
        if ((size_t)bytes_used > *prem) bytes_used = (int)*prem;
        *pin += bytes_used;
        *prem -= (size_t)bytes_used;
        inst->superframe_bytes_remain = (uint32_t)bytes_used >= inst->superframe_bytes_remain
                                            ? 0 : inst->superframe_bytes_remain - (uint32_t)bytes_used;

        uint32_t skip = g->current.skip_samples < fs ? g->current.skip_samples : fs;
        g->current.skip_samples -= (uint16_t)skip;
        uint32_t avail = fs - skip;
        uint32_t n = avail;
        if (g->init.total_samples != 0 && g->current.total_samples < n) n = g->current.total_samples;

        size_t written = ajm_out_write(out, inst->pcm_buffer + (size_t)skip * ch * ss, (size_t)n * ch * ss);
        uint32_t wrote_samples = (uint32_t)(written / (ch * ss));
        g->current.skipped_samples = (uint16_t)(g->current.skipped_samples + (fs - wrote_samples));
        if (g->init.total_samples != 0) g->current.total_samples -= wrote_samples;
        inst->total_samples += wrote_samples;
        frames++;

        inst->at9_num_frames++;
        if (inst->at9_num_frames % (uint32_t)inst->at9_info.framesInSuperframe == 0) {
            size_t pad = inst->superframe_bytes_remain;
            if (pad > *prem) pad = *prem;
            *pin += pad;
            *prem -= pad;
            inst->superframe_bytes_remain = (uint32_t)inst->at9_info.superframeSize;
            inst->at9_num_frames = 0;
        }

        if (!(run_flags & AJM_RUN_MULTIPLE_FRAMES)) break;
    }

    if ((inst->flags & AJM_INSTANCE_FLAG_GAPLESS_LOOP) && ajm_gapless_end(inst)) {
        *pin += *prem;
        *prem = 0;
        inst->gapless.current = inst->gapless.init;
        uint8_t cfg[4];
        memcpy(cfg, inst->at9_config, 4);
        at9_init(inst, cfg);
    }

    *frames_out = frames;
    return result;
}

static void s16_convert(const short *src, uint8_t *dst, size_t count, OrbisAjmFormatEncoding fmt) {
    if (fmt == AJM_FORMAT_S32) {
        int32_t *d = (int32_t *)dst;
        for (size_t i = 0; i < count; i++) d[i] = (int32_t)src[i] << 16;
    } else if (fmt == AJM_FORMAT_FLOAT) {
        float *d = (float *)dst;
        for (size_t i = 0; i < count; i++) d[i] = (float)src[i] / 32768.0f;
    } else {
        memcpy(dst, src, count * sizeof(short));
    }
}

static int32_t mp3_decode(AjmInstance *inst, uint8_t **pin, size_t *prem, AjmOut *out,
                          uint32_t run_flags, bool has_mframe, uint32_t *frames_out) {
    int32_t result = 0;
    uint32_t frames = 0;
    const size_t ss = ajm_sample_size(inst->format);
    if (!inst->mp3_inited) {
        mp3dec_init(&inst->mp3d);
        inst->mp3_inited = true;
    }
    if (!ajm_ensure_pcm(inst, MINIMP3_MAX_SAMPLES_PER_FRAME * 4)) {
        *frames_out = 0;
        return ORBIS_AJM_RESULT_FATAL;
    }
    while (*prem > 0 && ajm_out_remaining(out) > 0) {
        mp3dec_frame_info_t info;
        short pcm_frame[MINIMP3_MAX_SAMPLES_PER_FRAME];
        int in_sz = *prem > 0x7FFFFFFF ? 0x7FFFFFFF : (int)*prem;
        int samples = mp3dec_decode_frame(&inst->mp3d, *pin, in_sz, pcm_frame, &info);
        if (info.frame_bytes <= 0) break; // need more data
        size_t fb = (size_t)info.frame_bytes > *prem ? *prem : (size_t)info.frame_bytes;
        *pin += fb;
        *prem -= fb;
        if (samples <= 0) continue; // skipped junk / ID3
        inst->mp3_channels = (uint32_t)info.channels;
        inst->mp3_hz = (uint32_t)info.hz;
        inst->mp3_bitrate_kbps = (uint32_t)info.bitrate_kbps;
        size_t count = (size_t)samples * (size_t)info.channels;
        s16_convert(pcm_frame, inst->pcm_buffer, count, inst->format);
        size_t bytes = count * ss;
        if (ajm_out_remaining(out) < bytes) {
            if (!has_mframe || frames == 0) result |= ORBIS_AJM_RESULT_NOT_ENOUGH_ROOM;
        }
        size_t written = ajm_out_write(out, inst->pcm_buffer, bytes);
        inst->total_samples += written / ((size_t)info.channels * ss);
        frames++;
        if (result || !(run_flags & AJM_RUN_MULTIPLE_FRAMES)) break;
    }
    *frames_out = frames;
    return result;
}

#define SB_TAKE(T, ptr)                                   \
    do {                                                  \
        if (sb_cur && sb_cur + sizeof(T) <= sb_end) {     \
            (ptr) = (T *)sb_cur;                          \
            sb_cur += sizeof(T);                          \
        } else {                                          \
            truncated = true;                             \
        }                                                 \
    } while (0)

static uint32_t ajm_out_channels(const AjmInstance *inst) {
    if ((uint32_t)inst->codec_type == AJM_CODEC_OPUS_DEC) return inst->opus_ch;
    return inst->codec_type == AJM_CODEC_AT9_DEC ? (uint32_t)inst->at9_info.channels : inst->mp3_channels;
}

// A run job of an instance that resamples: held frames go out first, then the codec decodes into
// a scratch buffer about ratio times the free output (at least one codec frame), and those frames
// are pushed and resampled into the job's outputs. Frames that do not fit stay held for the next
// job (sceAjmBatchJobGetResampleInfo reports how many).
static int32_t ajm_rs_decode(AjmInstance *inst, AjmParsedJob *job, uint8_t **pin, size_t *prem, AjmOut *out,
                             uint32_t run_flags, bool has_mframe, uint32_t *frames_out, int32_t *internal_result) {
    (void)job;
    const size_t ss = ajm_sample_size(inst->format);
    *frames_out = 0;
    uint32_t ch = ajm_out_channels(inst);
    if (ch) ajm_rs_produce(inst, out, ch);
    const uint32_t ch_room = ch ? ch : 2;
    if (ajm_out_remaining(out) < (size_t)ch_room * ss) return 0;
    const size_t room = ajm_out_remaining(out) / ((size_t)ch_room * ss);
    const float r0 = ajm_rs_ratio(inst);
    const float r1 = r0 + inst->rs_change * (float)room;
    const double rmax = r0 > r1 ? r0 : (r1 > 0.0f ? r1 : 0.0f);
    size_t want = (size_t)ceil((double)room * rmax) + 3;
    size_t frame_min = inst->codec_type == AJM_CODEC_AT9_DEC              ? (size_t)inst->at9_info.frameSamples
                       : (uint32_t)inst->codec_type == AJM_CODEC_OPUS_DEC ? 5760
                                                                          : 1152;
    if (frame_min == 0) frame_min = 1152;
    if (want < frame_min) want = frame_min;
    if (want > ((size_t)1 << 20)) want = (size_t)1 << 20;
    const size_t bytes = want * (inst->codec_type == AJM_CODEC_MP3_DEC ? 2 : ch_room) * ss;
    uint8_t *scratch = (uint8_t *)malloc(bytes);
    if (!scratch) return ORBIS_AJM_RESULT_FATAL;
    AjmParsedJob tmp;
    memset(&tmp, 0, sizeof(tmp));
    tmp.output_bufs[0] = scratch;
    tmp.output_sizes[0] = bytes;
    tmp.num_outputs = 1;
    AjmOut sout = {.job = &tmp, .idx = 0, .off = 0};
    int32_t result = 0;
    if (inst->codec_type == AJM_CODEC_AT9_DEC) {
        result = at9_decode(inst, &tmp, pin, prem, &sout, run_flags, has_mframe, frames_out, internal_result);
    } else if (inst->codec_type == AJM_CODEC_MP3_DEC) {
        result = mp3_decode(inst, pin, prem, &sout, run_flags, has_mframe, frames_out);
    } else if ((uint32_t)inst->codec_type == AJM_CODEC_OPUS_DEC) {
        result = opus_decode_run(inst, pin, prem, &sout, run_flags, has_mframe, frames_out, internal_result);
    }
    ch = ajm_out_channels(inst);
    if (ch) {
        const size_t got = (bytes - ajm_out_remaining(&sout)) / ((size_t)ch * ss);
        if (!ajm_rs_push(inst, scratch, got, ch)) result |= ORBIS_AJM_RESULT_FATAL;
        ajm_rs_produce(inst, out, ch);
    }
    free(scratch);
    // Room in the scratch buffer is not room in the job's output: that is not reported.
    return result & ~ORBIS_AJM_RESULT_NOT_ENOUGH_ROOM;
}

// sceAjmBatchJobSetGaplessDecode: reset restarts the counters (nothing decoded, nothing skipped);
// otherwise the new total / skip apply to what this segment already produced and skipped.
static void ajm5_set_gapless(AjmInstance *inst, const OrbisAjmSidebandGaplessDecode *p, bool reset) {
    AjmGapless *g = &inst->gapless;
    if (reset) {
        g->init.total_samples = p->total_samples;
        g->init.skip_samples = p->skip_samples;
        g->init.skipped_samples = 0;
        g->current = g->init;
        inst->total_samples = 0;
        return;
    }
    uint64_t produced =
        g->init.total_samples != 0 ? (uint64_t)(g->init.total_samples - g->current.total_samples) : inst->total_samples;
    uint32_t skipped = g->init.skip_samples >= g->current.skip_samples
                           ? (uint32_t)(g->init.skip_samples - g->current.skip_samples)
                           : 0;
    g->init.total_samples = p->total_samples;
    g->current.total_samples =
        (uint64_t)p->total_samples > produced ? (uint32_t)((uint64_t)p->total_samples - produced) : 0;
    g->init.skip_samples = p->skip_samples;
    g->current.skip_samples = p->skip_samples > skipped ? (uint16_t)(p->skip_samples - skipped) : 0;
}

// Runs one job. Returns 0, or the ORBIS_AJM_ERROR_* code for a job the engine could not run at
// all (decode problems are not errors here: they are reported in the job's result sideband).
static int32_t process_single_job(AjmParsedJob *job) {
    const uint32_t run_flags = AJM_JOB_RUN_FLAGS(job->flags);
    const uint32_t control_flags = AJM_JOB_CONTROL_FLAGS(job->flags);
    const uint32_t sideband_flags = AJM_JOB_SIDEBAND_FLAGS(job->flags);

    // Lay out the output sideband: result, [stream], [format], [gapless], [mframe], [codec info]
    OrbisAjmSidebandResult *p_result = NULL;
    OrbisAjmSidebandStream *p_stream = NULL;
    OrbisAjmSidebandFormat *p_format = NULL;
    OrbisAjmSidebandGaplessDecode *p_gapless = NULL;
    OrbisAjmSidebandMFrame *p_mframe = NULL;
    uint8_t *p_codec_info = NULL;
    size_t codec_info_room = 0;
    bool truncated = false;

    uint8_t *sb_cur = (uint8_t *)job->control_out_buf;
    uint8_t *sb_end = sb_cur ? sb_cur + job->control_out_size : NULL;
    if (sb_cur) {
        SB_TAKE(OrbisAjmSidebandResult, p_result);
        if (p_result) memset(p_result, 0, sizeof(*p_result));
        if (sideband_flags & AJM_SIDEBAND_STREAM) {
            SB_TAKE(OrbisAjmSidebandStream, p_stream);
            if (p_stream) memset(p_stream, 0, sizeof(*p_stream));
        }
        if (sideband_flags & AJM_SIDEBAND_FORMAT) SB_TAKE(OrbisAjmSidebandFormat, p_format);
        if (sideband_flags & AJM_SIDEBAND_GAPLESS) SB_TAKE(OrbisAjmSidebandGaplessDecode, p_gapless);
        if (run_flags & AJM_RUN_MULTIPLE_FRAMES) {
            SB_TAKE(OrbisAjmSidebandMFrame, p_mframe);
            if (p_mframe) memset(p_mframe, 0, sizeof(*p_mframe));
        }
        if (run_flags & AJM_RUN_GET_CODEC_INFO) {
            p_codec_info = sb_cur;
            codec_info_room = (size_t)(sb_end - sb_cur);
        }
    }

    if (job->instance_id == AJM_INSTANCE_STATISTICS) {
        // Statistics sidebands are not modelled; result is already zeroed.
        return 0;
    }

    pthread_mutex_lock(&g_ajm_lock);
    AjmInstance *inst = get_instance_locked(job->instance_id);
    if (!inst) {
        pthread_mutex_unlock(&g_ajm_lock);
        if (p_result) p_result->result = ORBIS_AJM_RESULT_INVALID_PARAM | ORBIS_AJM_RESULT_FATAL;
        return ORBIS_AJM_ERROR_INVALID_INSTANCE;
    }

    int32_t result_code = 0;
    int32_t internal_result = 0;
    uint32_t frames_run = 0;
    uint64_t samples_run = 0;

    // PS5 builder settings jobs (SetGaplessDecode / SetResampleParametersEx / GetResampleInfo):
    // their parameters were copied into the batch, their sideband is Result [+ ResampleInfo].
    if (job->flags & AJM5_PRIV_KINDS) {
        const uint8_t *pin = (const uint8_t *)job->control_in_buf;
        const size_t pn = pin ? job->control_in_size : 0;
        if (job->flags & AJM5_PRIV_SET_GAPLESS) {
            OrbisAjmSidebandGaplessDecode gp;
            memset(&gp, 0, sizeof(gp));
            if (pn >= sizeof(gp)) memcpy(&gp, pin, sizeof(gp));
            ajm5_set_gapless(inst, &gp, (job->flags & AJM5_PRIV_GAPLESS_RESET) != 0);
        }
        if (job->flags & AJM5_PRIV_SET_RESAMPLE) {
            float prm[2] = {1.0f, 0.0f};
            if (pn >= sizeof(prm)) memcpy(prm, pin, sizeof(prm));
            inst->rs_set = true;
            inst->rs_ratio = prm[0];
            inst->rs_change = prm[1];
        }
        if ((job->flags & AJM5_PRIV_RESAMPLE_INFO) && sb_cur &&
            sb_cur + sizeof(OrbisAjmSidebandResampleInfo) <= sb_end) {
            OrbisAjmSidebandResampleInfo ri;
            memset(&ri, 0, sizeof(ri));
            ri.ratio = ajm_rs_ratio(inst);
            ri.held_samples = (int32_t)ajm_rs_held(inst);
            memcpy(sb_cur, &ri, sizeof(ri));
        }
        inst->stats.jobs++;
        pthread_mutex_unlock(&g_ajm_lock);
        if (p_result) memset(p_result, 0, sizeof(*p_result));
        return 0;
    }

    // Control flags
    if (control_flags & AJM_CONTROL_RESET) {
        ajm_instance_reset(inst);
    }
    // Input control sideband order (per PS4 SDK / shadPS4): Format -> Gapless -> Resample -> Initialize
    {
        uint8_t *in_cur = (uint8_t *)job->control_in_buf;
        uint8_t *in_end = in_cur ? in_cur + job->control_in_size : NULL;
        if (in_cur && (sideband_flags & AJM_SIDEBAND_FORMAT) &&
            in_cur + sizeof(OrbisAjmSidebandFormat) <= in_end) {
            in_cur += sizeof(OrbisAjmSidebandFormat); // output format request: not modelled
        }
        if (in_cur && (sideband_flags & AJM_SIDEBAND_GAPLESS) &&
            in_cur + sizeof(OrbisAjmSidebandGaplessDecode) <= in_end) {
            OrbisAjmSidebandGaplessDecode gp;
            memcpy(&gp, in_cur, sizeof(gp));
            ajm_apply_gapless_input(inst, &gp, (control_flags & AJM_CONTROL_RESET) != 0);
            in_cur += sizeof(gp);
        }
        if (in_cur && (control_flags & AJM_CONTROL_RESAMPLE) &&
            in_cur + 8 <= in_end) {
            in_cur += 8; // resample parameters
        }
        if (in_cur && (control_flags & AJM_CONTROL_INITIALIZE)) {
            size_t rem = (size_t)(in_end - in_cur);
            if (inst->codec_type == AJM_CODEC_AT9_DEC) {
                if (rem >= 4) {
                    memcpy(inst->at9_config, in_cur, 4);
                    if (in_cur[0] == 0xFE) {
                        at9_init(inst, in_cur);
                    }
                }
            } else if (inst->codec_type == AJM_CODEC_MP3_DEC) {
                mp3dec_init(&inst->mp3d);
                inst->mp3_inited = true;
                inst->is_initialized = true;
            } else if ((uint32_t)inst->codec_type == AJM_CODEC_OPUS_DEC) {
                size_t used = 0;
                result_code |= ajm_opus_initialize(inst, in_cur, rem, &used);
                in_cur += used;
                rem = 0;
            }
            in_cur += rem < 8 ? rem : 8;
        }
    }

    // Run data. A PS5 split decode hands its input buffers in as one bitstream.
    uint8_t *run_in = (uint8_t *)job->input_buf;
    size_t run_in_size = job->input_size;
    uint8_t *joined = NULL;
    if ((job->flags & AJM5_PRIV_JOIN_INPUTS) && job->num_inputs > 1) {
        size_t total = 0;
        for (uint32_t i = 0; i < job->num_inputs; i++)
            total += job->input_sizes[i];
        joined = (uint8_t *)malloc(total);
        if (joined) {
            size_t at = 0;
            for (uint32_t i = 0; i < job->num_inputs; i++) {
                memcpy(joined + at, job->input_bufs[i], job->input_sizes[i]);
                at += job->input_sizes[i];
            }
            run_in = joined;
            run_in_size = total;
        } else {
            result_code |= ORBIS_AJM_RESULT_FATAL;
        }
    }
    if (run_in && run_in_size > 0 && job->num_outputs > 0) {
        uint8_t *in_data = run_in;
        size_t in_rem = run_in_size;
        AjmOut out = { .job = job, .idx = 0, .off = 0 };
        size_t out_total = ajm_out_remaining(&out);
        uint32_t frames = 0;
        uint32_t dec_flags = run_flags;
        bool mframe_like = p_mframe != NULL;
        if ((job->flags & AJM5_PRIV_ALL_FRAMES) && inst->codec_type == AJM_CODEC_AT9_DEC) {
            dec_flags |= AJM_RUN_MULTIPLE_FRAMES;
            mframe_like = true;
        }
        // A PS5 builder job on an Opus instance decodes its whole input, packet after packet, while
        // the output has room for the next one; a caller may pass several packets and not resubmit
        // the rest. A resampling instance keeps one packet per job, a PS4 batch job (no private
        // flag) one packet unless it asks for MULTIPLE_FRAMES. Hand port of AnyPS5 #28046.
        if ((job->flags & AJM5_PRIV_ALL_FRAMES) && (uint32_t)inst->codec_type == AJM_CODEC_OPUS_DEC &&
            !ajm_rs_active(inst)) {
            dec_flags |= AJM_RUN_MULTIPLE_FRAMES;
            mframe_like = true;
        }

        if (ajm_rs_active(inst)) {
            result_code |=
                ajm_rs_decode(inst, job, &in_data, &in_rem, &out, dec_flags, mframe_like, &frames, &internal_result);
        } else if (inst->codec_type == AJM_CODEC_AT9_DEC) {
            result_code |=
                at9_decode(inst, job, &in_data, &in_rem, &out, dec_flags, mframe_like, &frames, &internal_result);
        } else if (inst->codec_type == AJM_CODEC_MP3_DEC) {
            result_code |= mp3_decode(inst, &in_data, &in_rem, &out, dec_flags, mframe_like, &frames);
        } else if ((uint32_t)inst->codec_type == AJM_CODEC_OPUS_DEC) {
            if (!g_ajm_opus_logged_framing) { // title-gated: only runs with NPS5_AJM_OPUS=1
                g_ajm_opus_logged_framing = true;
                fprintf(stderr,
                        "[AJM] opus first run: %zu input bytes in %u buffer(s), head %02x %02x %02x %02x %02x %02x, "
                        "flags 0x%llx\n",
                        run_in_size, job->num_inputs, run_in[0], run_in_size > 1 ? run_in[1] : 0,
                        run_in_size > 2 ? run_in[2] : 0, run_in_size > 3 ? run_in[3] : 0,
                        run_in_size > 4 ? run_in[4] : 0, run_in_size > 5 ? run_in[5] : 0,
                        (unsigned long long)job->flags);
            }
            result_code |=
                opus_decode_run(inst, &in_data, &in_rem, &out, dec_flags, mframe_like, &frames, &internal_result);
        }

        if (p_mframe) p_mframe->num_frames = frames;
        const size_t written = out_total - ajm_out_remaining(&out);
        if (p_stream) {
            p_stream->input_consumed = (int32_t)(run_in_size - in_rem);
            p_stream->output_written = (int32_t)written;
            p_stream->total_decoded_samples = inst->total_samples;
        }
        const uint32_t out_ch = ajm_out_channels(inst);
        frames_run = frames;
        if (out_ch > 0) samples_run = written / (out_ch * ajm_sample_size(inst->format));
    } else if (p_stream) {
        p_stream->total_decoded_samples = inst->total_samples;
    }
    free(joined);

    if (p_format) {
        memset(p_format, 0, sizeof(*p_format));
        if (inst->codec_type == AJM_CODEC_AT9_DEC && inst->is_initialized) {
            const Atrac9CodecInfo *ci = &inst->at9_info;
            p_format->num_channels = (uint32_t)ci->channels;
            p_format->channel_mask = ajm_channel_mask((uint32_t)ci->channels);
            p_format->sample_freq = (uint32_t)ci->samplingRate;
            p_format->sample_encoding = inst->format;
            uint64_t denom = (uint64_t)ci->framesInSuperframe * (uint64_t)ci->frameSamples;
            p_format->bitrate = denom ? (uint32_t)(((uint64_t)ci->samplingRate * ci->superframeSize * 8) / denom) : 0;
        } else if ((uint32_t)inst->codec_type == AJM_CODEC_OPUS_DEC && inst->is_initialized) {
            p_format->num_channels = inst->opus_ch;
            p_format->channel_mask = ajm_channel_mask(inst->opus_ch);
            p_format->sample_freq = 48000;
            p_format->sample_encoding = inst->format;
        } else if (inst->codec_type == AJM_CODEC_MP3_DEC) {
            p_format->num_channels = inst->mp3_channels;
            p_format->channel_mask = ajm_channel_mask(inst->mp3_channels);
            p_format->sample_freq = inst->mp3_hz;
            p_format->sample_encoding = inst->format;
            p_format->bitrate = inst->mp3_bitrate_kbps * 1000;
        }
    }
    if (p_gapless) {
        *p_gapless = inst->gapless.current;
    }
    if (p_codec_info) {
        if ((uint32_t)inst->codec_type == AJM_CODEC_OPUS_DEC) {
            if (codec_info_room >= 4)
                memcpy(p_codec_info, &inst->opus_frames_last, 4);
            else
                truncated = true;
        } else if (inst->codec_type == AJM_CODEC_AT9_DEC) {
            if (codec_info_room >= sizeof(OrbisAjmSidebandDecAt9CodecInfo)) {
                OrbisAjmSidebandDecAt9CodecInfo info;
                info.super_frame_size = (uint32_t)inst->at9_info.superframeSize;
                info.frames_in_super_frame = (uint32_t)inst->at9_info.framesInSuperframe;
                info.next_frame_size = inst->superframe_bytes_remain;
                info.frame_samples = (uint32_t)inst->at9_info.frameSamples;
                memcpy(p_codec_info, &info, sizeof(info));
            } else {
                truncated = true;
            }
        }
    }
    inst->stats.jobs++;
    inst->stats.frames_decoded += frames_run;
    atomic_fetch_add_explicit(&g_ajm_st_frames, frames_run, memory_order_relaxed);
    inst->stats.samples_out += samples_run;
    if (result_code & AJM_RESULT_ERROR_MASK) {
        inst->stats.errors++;
        inst->stats.last_error = result_code;
    }
    pthread_mutex_unlock(&g_ajm_lock);

    if (truncated) {
        // shadPS4 never reports SIDEBAND_TRUNC; we only write the sections that fit.
        // Keep a rate-limited diagnostic so a layout mismatch can still be spotted.
        static int s_trunc_logs = 0;
        if (s_trunc_logs < 16) {
            s_trunc_logs++;
            fprintf(stderr,
                    "[AJM] sideband truncated: inst=%x flags=%016llx run=%x ctrl=%x sb=%x out_sb_size=%zu\n",
                    job->instance_id, (unsigned long long)job->flags, run_flags, control_flags,
                    sideband_flags, job->control_out_size);
        }
    }
    if (p_result) {
        p_result->result = result_code;
        p_result->internal_result = internal_result;
    }
    return 0;
}

#undef SB_TAKE

// NPS5_AUDIO_STATS counters (see nps5_avstats.h).
static _Atomic uint64_t g_ajm_st_batches, g_ajm_st_jobs, g_ajm_st_job_ns, g_ajm_st_job_ns_max;
static _Atomic uint64_t g_ajm_st_waits, g_ajm_st_wait_ns, g_ajm_st_wait_ns_max;
static int ajm_stats_on(void) {
    static int on = -1;
    if (on < 0) {
        const char *e = getenv("NPS5_AUDIO_STATS");
        on = e && *e && strcmp(e, "0") != 0;
    }
    return on;
}
static uint64_t ajm_now_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}
static void ajm_stats_max(_Atomic uint64_t *m, uint64_t v) {
    uint64_t cur = atomic_load_explicit(m, memory_order_relaxed);
    while (v > cur && !atomic_compare_exchange_weak_explicit(m, &cur, v, memory_order_relaxed, memory_order_relaxed)) {
    }
}

void nps5_ajm_stats_snapshot(Nps5AjmSnap *out) {
    memset(out, 0, sizeof *out);
    out->batches = atomic_load(&g_ajm_st_batches);
    out->jobs = atomic_load(&g_ajm_st_jobs);
    out->job_ns_total = atomic_load(&g_ajm_st_job_ns);
    out->job_ns_max = atomic_exchange(&g_ajm_st_job_ns_max, 0);
    out->wait_calls = atomic_load(&g_ajm_st_waits);
    out->wait_ns_total = atomic_load(&g_ajm_st_wait_ns);
    out->wait_ns_max = atomic_exchange(&g_ajm_st_wait_ns_max, 0);
    out->frames = atomic_load(&g_ajm_st_frames);
    pthread_mutex_lock(&g_ajm_lock);
    for (int i = 0; i < MAX_AJM_CONTEXTS; i++)
        if (g_ajm_contexts[i].in_use) out->workers++;
    pthread_mutex_unlock(&g_ajm_lock);
}

static void *ajm_worker_thread(void *arg) {
    AjmContext *ctx = (AjmContext *)arg;
    while (1) {
        pthread_mutex_lock(&ctx->queue_mutex);
        while (!ctx->worker_stop && !ctx->queue_head) {
            pthread_cond_wait(&ctx->queue_cond, &ctx->queue_mutex);
        }
        if (ctx->worker_stop) {
            pthread_mutex_unlock(&ctx->queue_mutex);
            break;
        }
        AjmBatch *batch = ctx->queue_head;
        ctx->queue_head = batch->next;
        if (!ctx->queue_head) ctx->queue_tail = NULL;
        pthread_mutex_unlock(&ctx->queue_mutex);

        if (!batch->canceled) {
            const int st = ajm_stats_on();
            if (st) atomic_fetch_add_explicit(&g_ajm_st_batches, 1, memory_order_relaxed);
            for (size_t i = 0; i < batch->num_jobs; i++) {
                AjmParsedJob *job = &batch->jobs[i];
                const uint64_t j0 = st ? ajm_now_ns() : 0;
                const int32_t err = process_single_job(job);
                if (st) {
                    const uint64_t dt = ajm_now_ns() - j0;
                    atomic_fetch_add_explicit(&g_ajm_st_jobs, 1, memory_order_relaxed);
                    atomic_fetch_add_explicit(&g_ajm_st_job_ns, dt, memory_order_relaxed);
                    ajm_stats_max(&g_ajm_st_job_ns_max, dt);
                }
                if (err != 0 && !batch->has_error) {
                    batch->has_error = true;
                    batch->error_code = err;
                    batch->error_job_addr = job->chunk_addr;
                    batch->error_cmd_offset = job->cmd_offset;
                    batch->error_job_ra = job->return_addr;
                }
            }
        }

        pthread_mutex_lock(&batch->mutex);
        batch->finished = true;
        pthread_cond_broadcast(&batch->cond);
        pthread_mutex_unlock(&batch->mutex);
        ajm_log_maybe();
    }
    return NULL;
}

// sceAjmInitialize(int64 reserved, uint32 *context). A nonzero first argument is refused with
// INVALID_PARAMETER (PS4 behaviour, as shadPS4), and that stays the default. Some PS5 titles pass a
// nonzero value there and treat the refusal as "no AJM", so their sound engine never starts (no
// codec registered, no decode job, no audio output). NPS5_AJM_INIT_ANY_RESERVED=1 (title profile
// switch, default off) accepts any value, as AnyPS5 (libSceAjm.native sceAjmInitialize) and rps5e
// (audio/ajm cb_initialize) do: both ignore the argument. One stderr line names a refused value.
static bool ajm_init_any_reserved(void) {
    const char *e = getenv("NPS5_AJM_INIT_ANY_RESERVED");
    return e && e[0] == '1' && e[1] == '\0';
}

void shim_sceAjmInitialize(GuestContext *ctx) {
    uint64_t reserved = ctx->rdi;
    uint64_t out_context_gaddr = ctx->rsi;

    if (reserved != 0) {
        static _Atomic int logged;
        const bool accept = ajm_init_any_reserved();
        if (atomic_exchange(&logged, 1) == 0) {
            fprintf(stderr, "[AJM] sceAjmInitialize: first argument 0x%llx %s\n", (unsigned long long)reserved,
                    accept ? "accepted (NPS5_AJM_INIT_ANY_RESERVED=1)"
                           : "refused with INVALID_PARAMETER (NPS5_AJM_INIT_ANY_RESERVED=1 accepts it)");
        }
        if (accept) reserved = 0;
    }
    if (reserved != 0 || out_context_gaddr == 0) {
        ctx->rax = ORBIS_AJM_ERROR_INVALID_PARAMETER;
        SHIM_RETURN();
    }

    uint32_t *p_context_id = (uint32_t *)guest_to_host(ctx, out_context_gaddr);
    if (!p_context_id) {
        ctx->rax = ORBIS_AJM_ERROR_INVALID_PARAMETER;
        SHIM_RETURN();
    }

    pthread_mutex_lock(&g_ajm_lock);
    int slot = -1;
    for (int i = 1; i < MAX_AJM_CONTEXTS; i++) {
        if (!g_ajm_contexts[i].in_use) {
            slot = i;
            break;
        }
    }

    if (slot < 0) {
        pthread_mutex_unlock(&g_ajm_lock);
        ctx->rax = ORBIS_AJM_ERROR_OUT_OF_RESOURCES;
        SHIM_RETURN();
    }

    AjmContext *ajm_ctx = &g_ajm_contexts[slot];
    memset(ajm_ctx, 0, sizeof(*ajm_ctx));
    ajm_ctx->in_use = true;
    ajm_ctx->id = (uint32_t)slot;
    pthread_mutex_init(&ajm_ctx->queue_mutex, NULL);
    pthread_cond_init(&ajm_ctx->queue_cond, NULL);
    pthread_create(&ajm_ctx->worker_thread, NULL, ajm_worker_thread, ajm_ctx);

    *p_context_id = (uint32_t)slot;
    pthread_mutex_unlock(&g_ajm_lock);

    ctx->rax = 0;
    SHIM_RETURN();
}

void shim_sceAjmFinalize(GuestContext *ctx) {
    uint32_t context_id = (uint32_t)ctx->rdi;
    pthread_mutex_lock(&g_ajm_lock);
    if (context_id >= MAX_AJM_CONTEXTS || !g_ajm_contexts[context_id].in_use) {
        pthread_mutex_unlock(&g_ajm_lock);
        ctx->rax = ORBIS_AJM_ERROR_INVALID_CONTEXT;
        SHIM_RETURN();
    }

    AjmContext *ajm_ctx = &g_ajm_contexts[context_id];
    pthread_mutex_lock(&ajm_ctx->queue_mutex);
    ajm_ctx->worker_stop = true;
    pthread_cond_broadcast(&ajm_ctx->queue_cond);
    pthread_mutex_unlock(&ajm_ctx->queue_mutex);

    pthread_join(ajm_ctx->worker_thread, NULL);
    pthread_mutex_destroy(&ajm_ctx->queue_mutex);
    pthread_cond_destroy(&ajm_ctx->queue_cond);
    ajm_ctx->in_use = false;

    pthread_mutex_unlock(&g_ajm_lock);
    ctx->rax = 0;
    SHIM_RETURN();
}

void shim_sceAjmModuleRegister(GuestContext *ctx) {
    uint32_t context_id = (uint32_t)ctx->rdi;
    uint32_t codec_type = (uint32_t)ctx->rsi;
    uint64_t reserved = ctx->rdx;

    if (reserved != 0 || !ajm_codec_ok(codec_type)) {
        ctx->rax = ORBIS_AJM_ERROR_INVALID_PARAMETER;
        SHIM_RETURN();
    }

    pthread_mutex_lock(&g_ajm_lock);
    if (context_id >= MAX_AJM_CONTEXTS || !g_ajm_contexts[context_id].in_use) {
        pthread_mutex_unlock(&g_ajm_lock);
        ctx->rax = ORBIS_AJM_ERROR_INVALID_CONTEXT;
        SHIM_RETURN();
    }

    AjmContext *ajm_ctx = &g_ajm_contexts[context_id];
    if (ajm_ctx->registered_codecs[codec_type]) {
        pthread_mutex_unlock(&g_ajm_lock);
        ctx->rax = ORBIS_AJM_ERROR_CODEC_ALREADY_REGISTERED;
        SHIM_RETURN();
    }

    ajm_ctx->registered_codecs[codec_type] = true;
    pthread_mutex_unlock(&g_ajm_lock);
    if (ajm_log_enabled()) {
        fprintf(stderr, "[AJM] register codec %u\n", codec_type);
    }

    ctx->rax = 0;
    SHIM_RETURN();
}

void shim_sceAjmModuleUnregister(GuestContext *ctx) {
    uint32_t context_id = (uint32_t)ctx->rdi;
    uint32_t codec_type = (uint32_t)ctx->rsi;

    if (!ajm_codec_ok(codec_type)) {
        ctx->rax = ORBIS_AJM_ERROR_INVALID_PARAMETER;
        SHIM_RETURN();
    }

    pthread_mutex_lock(&g_ajm_lock);
    if (context_id >= MAX_AJM_CONTEXTS || !g_ajm_contexts[context_id].in_use) {
        pthread_mutex_unlock(&g_ajm_lock);
        ctx->rax = ORBIS_AJM_ERROR_INVALID_CONTEXT;
        SHIM_RETURN();
    }

    g_ajm_contexts[context_id].registered_codecs[codec_type] = false;
    pthread_mutex_unlock(&g_ajm_lock);

    ctx->rax = 0;
    SHIM_RETURN();
}

void shim_sceAjmInstanceCreate(GuestContext *ctx) {
    uint32_t context_id = (uint32_t)ctx->rdi;
    uint32_t codec_type = (uint32_t)ctx->rsi;
    uint64_t flags = ctx->rdx;
    uint64_t out_instance_gaddr = ctx->rcx;

    if (!ajm_codec_ok(codec_type) || out_instance_gaddr == 0) {
        ctx->rax = ORBIS_AJM_ERROR_INVALID_PARAMETER;
        SHIM_RETURN();
    }

    uint32_t *p_out_instance = (uint32_t *)guest_to_host(ctx, out_instance_gaddr);
    if (!p_out_instance) {
        ctx->rax = ORBIS_AJM_ERROR_INVALID_PARAMETER;
        SHIM_RETURN();
    }

    pthread_mutex_lock(&g_ajm_lock);
    if (context_id >= MAX_AJM_CONTEXTS || !g_ajm_contexts[context_id].in_use) {
        pthread_mutex_unlock(&g_ajm_lock);
        ctx->rax = ORBIS_AJM_ERROR_INVALID_CONTEXT;
        SHIM_RETURN();
    }

    if (!g_ajm_contexts[context_id].registered_codecs[codec_type]) {
        pthread_mutex_unlock(&g_ajm_lock);
        ctx->rax = ORBIS_AJM_ERROR_CODEC_NOT_REGISTERED;
        SHIM_RETURN();
    }

    int slot = -1;
    for (int i = 1; i < MAX_AJM_INSTANCES; i++) {
        if (!g_ajm_instances[i].in_use) {
            slot = i;
            break;
        }
    }

    if (slot < 0) {
        pthread_mutex_unlock(&g_ajm_lock);
        ctx->rax = ORBIS_AJM_ERROR_OUT_OF_RESOURCES;
        SHIM_RETURN();
    }

    AjmInstance *inst = &g_ajm_instances[slot];
    memset(inst, 0, sizeof(*inst));
    inst->in_use = true;
    inst->id = (uint32_t)slot;
    inst->context_id = context_id;
    inst->codec_type = (OrbisAjmCodecType)codec_type;
    inst->format = (OrbisAjmFormatEncoding)((flags >> 7) & 0x7);
    inst->channels = (uint32_t)((flags >> 3) & 0xF);
    inst->flags = flags;
    inst->codec_flags = (uint32_t)((flags >> 32) & 0x0FFFFFFF);
    inst->opus_ch = 0;

    if (inst->codec_type == AJM_CODEC_AT9_DEC) {
        inst->at9_handle = Atrac9GetHandle();
    } else if (inst->codec_type == AJM_CODEC_MP3_DEC) {
        mp3dec_init(&inst->mp3d);
        inst->mp3_inited = true;
    }

    uint32_t full_id = ajm_instance_full_id(inst);
    *p_out_instance = full_id;
    pthread_mutex_unlock(&g_ajm_lock);
    if (ajm_log_enabled()) {
        fprintf(stderr, "[AJM] instance 0x%x created: codec %u flags 0x%llx\n", full_id, codec_type,
                (unsigned long long)flags);
    }

    ctx->rax = 0;
    SHIM_RETURN();
}

void shim_sceAjmInstanceDestroy(GuestContext *ctx) {
    uint32_t context_id = (uint32_t)ctx->rdi;
    uint32_t instance_id = (uint32_t)ctx->rsi;

    pthread_mutex_lock(&g_ajm_lock);
    AjmInstance *inst = get_instance_locked(instance_id);
    if (!inst || inst->context_id != context_id) {
        pthread_mutex_unlock(&g_ajm_lock);
        ctx->rax = ORBIS_AJM_ERROR_INVALID_INSTANCE;
        SHIM_RETURN();
    }

    ajm_log_destroyed(inst);
    if (inst->at9_handle) {
        Atrac9ReleaseHandle(inst->at9_handle);
        inst->at9_handle = NULL;
    }
    if (inst->pcm_buffer) {
        free(inst->pcm_buffer);
        inst->pcm_buffer = NULL;
    }
    free(inst->rs_frames);
    inst->rs_frames = NULL;
    ajm_opus_close(inst);
    free(inst->opus_f);
    inst->opus_f = NULL;
    inst->in_use = false;
    pthread_mutex_unlock(&g_ajm_lock);

    ctx->rax = 0;
    SHIM_RETURN();
}

int ps4_ajm_instance_stats(uint32_t context, uint32_t instance, PS4AjmInstanceStats *out) {
    if (!out) {
        return (int)ORBIS_AJM_ERROR_INVALID_PARAMETER;
    }
    pthread_mutex_lock(&g_ajm_lock);
    const AjmInstance *inst = get_instance_locked(instance);
    if (!inst || inst->context_id != context || ajm_instance_full_id(inst) != instance) {
        pthread_mutex_unlock(&g_ajm_lock);
        return (int)ORBIS_AJM_ERROR_INVALID_INSTANCE;
    }
    *out = inst->stats;
    pthread_mutex_unlock(&g_ajm_lock);
    return 0;
}

void shim_sceAjmInstanceCodecType(GuestContext *ctx) {
    uint32_t instance_id = (uint32_t)ctx->rdi;
    ctx->rax = (instance_id >> 14) & 0x1F;
    SHIM_RETURN();
}

void shim_sceAjmInstanceExtend(GuestContext *ctx) {
    ctx->rax = 0;
    SHIM_RETURN();
}

void shim_sceAjmInstanceSwitch(GuestContext *ctx) {
    ctx->rax = 0;
    SHIM_RETURN();
}

void shim_sceAjmMemoryRegister(GuestContext *ctx) {
    ctx->rax = 0;
    SHIM_RETURN();
}

void shim_sceAjmMemoryUnregister(GuestContext *ctx) {
    ctx->rax = 0;
    SHIM_RETURN();
}

void shim_sceAjmBatchJobControlBufferRa(GuestContext *ctx) {
    uint64_t buf_gaddr = ctx->rdi;
    uint32_t instance_id = (uint32_t)ctx->rsi;
    uint64_t flags = ctx->rdx;
    uint64_t sideband_in_gaddr = ctx->rcx;
    uint64_t sideband_in_sz = ctx->r8;
    uint64_t sideband_out_gaddr = ctx->r9;
    uint64_t rsp = ctx->rsp;
    uint64_t sideband_out_sz = *(uint64_t *)(ctx->mem_base + rsp + 8);
    uint64_t ret_addr = *(uint64_t *)(ctx->mem_base + rsp + 16);

    uint8_t *p_buf = (uint8_t *)guest_to_host(ctx, buf_gaddr);
    if (!p_buf) {
        ctx->rax = 0;
        SHIM_RETURN();
    }

    AjmChunkJob *job_chunk = (AjmChunkJob *)p_buf;
    job_chunk->header = make_chunk_header(AjmIdentJob, instance_id);
    uint8_t *cur = p_buf + sizeof(AjmChunkJob);

    if (ret_addr != 0) {
        AjmChunkBuffer *ra = (AjmChunkBuffer *)cur;
        ra->header = make_chunk_header(AjmIdentReturnAddressBuf, 0);
        ra->size = 0;
        ra->p_address = guest_to_host(ctx, ret_addr);
        cur += sizeof(AjmChunkBuffer);
    }
    {
        AjmChunkBuffer *in_buf = (AjmChunkBuffer *)cur;
        in_buf->header = make_chunk_header(AjmIdentInputControlBuf, 0);
        in_buf->size = (uint32_t)sideband_in_sz;
        in_buf->p_address = guest_to_host(ctx, sideband_in_gaddr);
        cur += sizeof(AjmChunkBuffer);
    }
    {
        AjmChunkFlags *fl = (AjmChunkFlags *)cur;
        fl->header = make_chunk_header(AjmIdentControlFlags, (uint32_t)(flags >> 32));
        fl->flags_low = (uint32_t)flags;
        cur += sizeof(AjmChunkFlags);
    }
    {
        AjmChunkBuffer *out_buf = (AjmChunkBuffer *)cur;
        out_buf->header = make_chunk_header(AjmIdentOutputControlBuf, 0);
        out_buf->size = (uint32_t)sideband_out_sz;
        out_buf->p_address = guest_to_host(ctx, sideband_out_gaddr);
        cur += sizeof(AjmChunkBuffer);
    }

    job_chunk->size = (uint32_t)(cur - (p_buf + sizeof(AjmChunkJob)));
    ctx->rax = (uint64_t)(cur - ctx->mem_base);
    SHIM_RETURN();
}

void shim_sceAjmBatchJobRunBufferRa(GuestContext *ctx) {
    uint64_t buf_gaddr = ctx->rdi;
    uint32_t instance_id = (uint32_t)ctx->rsi;
    uint64_t flags = ctx->rdx;
    uint64_t data_in_gaddr = ctx->rcx;
    uint64_t data_in_sz = ctx->r8;
    uint64_t data_out_gaddr = ctx->r9;
    uint64_t rsp = ctx->rsp;
    uint64_t data_out_sz = *(uint64_t *)(ctx->mem_base + rsp + 8);
    uint64_t sideband_out_gaddr = *(uint64_t *)(ctx->mem_base + rsp + 16);
    uint64_t sideband_out_sz = *(uint64_t *)(ctx->mem_base + rsp + 24);
    uint64_t ret_addr = *(uint64_t *)(ctx->mem_base + rsp + 32);

    uint8_t *p_buf = (uint8_t *)guest_to_host(ctx, buf_gaddr);
    if (!p_buf) {
        ctx->rax = 0;
        SHIM_RETURN();
    }

    AjmChunkJob *job_chunk = (AjmChunkJob *)p_buf;
    job_chunk->header = make_chunk_header(AjmIdentJob, instance_id);
    uint8_t *cur = p_buf + sizeof(AjmChunkJob);

    if (ret_addr != 0) {
        AjmChunkBuffer *ra = (AjmChunkBuffer *)cur;
        ra->header = make_chunk_header(AjmIdentReturnAddressBuf, 0);
        ra->size = 0;
        ra->p_address = guest_to_host(ctx, ret_addr);
        cur += sizeof(AjmChunkBuffer);
    }
    {
        AjmChunkBuffer *in_buf = (AjmChunkBuffer *)cur;
        in_buf->header = make_chunk_header(AjmIdentInputRunBuf, 0);
        in_buf->size = (uint32_t)data_in_sz;
        in_buf->p_address = guest_to_host(ctx, data_in_gaddr);
        cur += sizeof(AjmChunkBuffer);
    }
    {
        AjmChunkFlags *fl = (AjmChunkFlags *)cur;
        fl->header = make_chunk_header(AjmIdentRunFlags, (uint32_t)(flags >> 32));
        fl->flags_low = (uint32_t)flags;
        cur += sizeof(AjmChunkFlags);
    }
    {
        AjmChunkBuffer *out_buf = (AjmChunkBuffer *)cur;
        out_buf->header = make_chunk_header(AjmIdentOutputRunBuf, 0);
        out_buf->size = (uint32_t)data_out_sz;
        out_buf->p_address = guest_to_host(ctx, data_out_gaddr);
        cur += sizeof(AjmChunkBuffer);
    }
    {
        AjmChunkBuffer *sb_buf = (AjmChunkBuffer *)cur;
        sb_buf->header = make_chunk_header(AjmIdentOutputControlBuf, 0);
        sb_buf->size = (uint32_t)sideband_out_sz;
        sb_buf->p_address = guest_to_host(ctx, sideband_out_gaddr);
        cur += sizeof(AjmChunkBuffer);
    }

    job_chunk->size = (uint32_t)(cur - (p_buf + sizeof(AjmChunkJob)));
    ctx->rax = (uint64_t)(cur - ctx->mem_base);
    SHIM_RETURN();
}

void shim_sceAjmBatchJobInlineBuffer(GuestContext *ctx) {
    uint64_t buf_gaddr = ctx->rdi;
    uint64_t data_in_gaddr = ctx->rsi;
    size_t data_sz = (size_t)ctx->rdx;
    uint64_t out_batch_addr_gaddr = ctx->rcx;

    uint8_t *p_buf = (uint8_t *)guest_to_host(ctx, buf_gaddr);
    const void *p_in = guest_to_host(ctx, data_in_gaddr);
    if (!p_buf) {
        ctx->rax = 0;
        SHIM_RETURN();
    }

    AjmChunkJob *job_chunk = (AjmChunkJob *)p_buf;
    job_chunk->header = make_chunk_header(AjmIdentInlineBuf, 0);
    size_t aligned_sz = (data_sz + 7) & ~7;
    job_chunk->size = (uint32_t)aligned_sz;

    uint8_t *dst = p_buf + sizeof(AjmChunkJob);
    if (out_batch_addr_gaddr) {
        uint64_t *p_out_addr = (uint64_t *)guest_to_host(ctx, out_batch_addr_gaddr);
        if (p_out_addr) *p_out_addr = (uint64_t)(dst - ctx->mem_base);
    }
    if (p_in && data_sz > 0) {
        memcpy(dst, p_in, data_sz);
    }
    ctx->rax = (uint64_t)((dst + aligned_sz) - ctx->mem_base);
    SHIM_RETURN();
}

// void *sceAjmBatchJobRunSplitBufferRa(void *p_buffer, u32 instance_id, u64 flags,
//     const AjmBuffer *p_data_input_buffers, u64 num_data_input_buffers,
//     const AjmBuffer *p_data_output_buffers, u64 num_data_output_buffers,
//     void *p_sideband_output, u64 sideband_output_size, const void *p_return_address)
void shim_sceAjmBatchJobRunSplitBufferRa(GuestContext *ctx) {
    uint64_t buf_gaddr = ctx->rdi;
    uint32_t instance_id = (uint32_t)ctx->rsi;
    uint64_t flags = ctx->rdx;
    uint64_t in_bufs_gaddr = ctx->rcx;
    uint64_t num_in = ctx->r8;
    uint64_t out_bufs_gaddr = ctx->r9;
    uint64_t rsp = ctx->rsp;
    uint64_t num_out = *(uint64_t *)(ctx->mem_base + rsp + 8);
    uint64_t sideband_out_gaddr = *(uint64_t *)(ctx->mem_base + rsp + 16);
    uint64_t sideband_out_sz = *(uint64_t *)(ctx->mem_base + rsp + 24);
    uint64_t ret_addr = *(uint64_t *)(ctx->mem_base + rsp + 32);

    uint8_t *p_buf = (uint8_t *)guest_to_host(ctx, buf_gaddr);
    if (!p_buf) {
        ctx->rax = 0;
        SHIM_RETURN();
    }

    AjmChunkJob *job_chunk = (AjmChunkJob *)p_buf;
    job_chunk->header = make_chunk_header(AjmIdentJob, instance_id);
    uint8_t *cur = p_buf + sizeof(AjmChunkJob);

    if (ret_addr != 0) {
        AjmChunkBuffer *ra = (AjmChunkBuffer *)cur;
        ra->header = make_chunk_header(AjmIdentReturnAddressBuf, 0);
        ra->size = 0;
        ra->p_address = guest_to_host(ctx, ret_addr);
        cur += sizeof(AjmChunkBuffer);
    }
    // Guest AjmBuffer = { u8 *p_address (guest); u64 size; }
    const uint64_t *in_arr = (const uint64_t *)guest_to_host(ctx, in_bufs_gaddr);
    for (uint64_t i = 0; in_arr && i < num_in; i++) {
        AjmChunkBuffer *in_buf = (AjmChunkBuffer *)cur;
        in_buf->header = make_chunk_header(AjmIdentInputRunBuf, 0);
        in_buf->size = (uint32_t)in_arr[i * 2 + 1];
        in_buf->p_address = guest_to_host(ctx, in_arr[i * 2]);
        cur += sizeof(AjmChunkBuffer);
    }
    {
        AjmChunkFlags *fl = (AjmChunkFlags *)cur;
        fl->header = make_chunk_header(AjmIdentRunFlags, (uint32_t)(flags >> 32));
        fl->flags_low = (uint32_t)flags;
        cur += sizeof(AjmChunkFlags);
    }
    const uint64_t *out_arr = (const uint64_t *)guest_to_host(ctx, out_bufs_gaddr);
    for (uint64_t i = 0; out_arr && i < num_out; i++) {
        AjmChunkBuffer *out_buf = (AjmChunkBuffer *)cur;
        out_buf->header = make_chunk_header(AjmIdentOutputRunBuf, 0);
        out_buf->size = (uint32_t)out_arr[i * 2 + 1];
        out_buf->p_address = guest_to_host(ctx, out_arr[i * 2]);
        cur += sizeof(AjmChunkBuffer);
    }
    {
        AjmChunkBuffer *sb_buf = (AjmChunkBuffer *)cur;
        sb_buf->header = make_chunk_header(AjmIdentOutputControlBuf, 0);
        sb_buf->size = (uint32_t)sideband_out_sz;
        sb_buf->p_address = guest_to_host(ctx, sideband_out_gaddr);
        cur += sizeof(AjmChunkBuffer);
    }

    job_chunk->size = (uint32_t)(cur - (p_buf + sizeof(AjmChunkJob)));
    ctx->rax = (uint64_t)(cur - ctx->mem_base);
    SHIM_RETURN();
}

// SceAjmBatchError: the BatchError argument of sceAjmBatchStartBuffer / sceAjmBatchWait, which
// the inFAMOUS call site at 0x872e4d hands to sceAjmBatchErrorDump. The layout is shadPS4's
// (AjmBatchError). Filling it is this runtime's own choice: shadPS4 never writes it. Addresses
// in it are guest addresses, 0 when outside guest memory.
static uint64_t ajm_host_to_guest(const GuestContext *ctx, const void *p) {
    const uint8_t *b = (const uint8_t *)p;
    if (b && RECOMP_MEM_OK(ctx) && b >= ctx->mem_base && b < ctx->mem_base + ctx->mem_size) {
        return (uint64_t)(b - ctx->mem_base);
    }
    return 0; // never hand a host pointer to the guest
}

static void ajm_write_batch_error(GuestContext *ctx, uint64_t record_gaddr, int32_t code,
                                  const void *job, uint32_t cmd_offset, const void *job_ra) {
    OrbisAjmBatchError *rec = (OrbisAjmBatchError *)guest_to_host(ctx, record_gaddr);
    if (!rec) return;
    memset(rec, 0, sizeof(*rec));
    rec->error_code = code;
    rec->job_addr = (const void *)(uintptr_t)ajm_host_to_guest(ctx, job);
    rec->cmd_offset = cmd_offset;
    rec->job_ra = (const void *)(uintptr_t)ajm_host_to_guest(ctx, job_ra);
}

// Fails sceAjmBatchStartBuffer with `code`, recording it for the caller's sceAjmBatchErrorDump.
static uint64_t ajm_start_fail(GuestContext *ctx, uint64_t record_gaddr, int32_t code) {
    ajm_write_batch_error(ctx, record_gaddr, code, NULL, 0, NULL);
    return (uint64_t)(uint32_t)code;
}

// Parses the chunk-encoded batch at guest batch_gaddr (batch_size bytes) and queues it on the
// context's worker. Shared by sceAjmBatchStartBuffer (PS4 shape) and sceAjmBatchStart (the PS5
// builder API, which produces the same chunks). Returns 0 or an ORBIS_AJM_ERROR_*.
static uint64_t ajm_batch_start(GuestContext *ctx, uint32_t context_id, uint64_t batch_gaddr,
                                uint32_t batch_size, uint64_t batch_err_gaddr,
                                uint64_t out_batch_id_gaddr) {
    if ((batch_size & 7) != 0 || out_batch_id_gaddr == 0) {
        return ajm_start_fail(ctx, batch_err_gaddr, ORBIS_AJM_ERROR_MALFORMED_BATCH);
    }

    uint8_t *p_batch = (uint8_t *)guest_to_host(ctx, batch_gaddr);
    uint32_t *p_out_batch_id = (uint32_t *)guest_to_host(ctx, out_batch_id_gaddr);
    if (!p_batch || !p_out_batch_id) {
        return ajm_start_fail(ctx, batch_err_gaddr, ORBIS_AJM_ERROR_INVALID_PARAMETER);
    }

    pthread_mutex_lock(&g_ajm_lock);
    if (context_id >= MAX_AJM_CONTEXTS || !g_ajm_contexts[context_id].in_use) {
        pthread_mutex_unlock(&g_ajm_lock);
        return ajm_start_fail(ctx, batch_err_gaddr, ORBIS_AJM_ERROR_INVALID_CONTEXT);
    }

    AjmContext *ajm_ctx = &g_ajm_contexts[context_id];
    int slot = -1;
    for (int i = 1; i < MAX_AJM_BATCHES; i++) {
        if (!g_ajm_batches[i].in_use) {
            slot = i;
            break;
        }
    }

    if (slot < 0) {
        pthread_mutex_unlock(&g_ajm_lock);
        return ajm_start_fail(ctx, batch_err_gaddr, ORBIS_AJM_ERROR_OUT_OF_MEMORY);
    }

    AjmBatch *b = &g_ajm_batches[slot];
    AjmParsedJob *saved_jobs = b->jobs;
    size_t saved_cap = b->cap_jobs;
    memset(b, 0, sizeof(*b));
    b->jobs = saved_jobs;
    b->cap_jobs = saved_cap;
    b->in_use = true;
    b->id = g_next_batch_id++;
    b->context_id = context_id;
    pthread_mutex_init(&b->mutex, NULL);
    pthread_cond_init(&b->cond, NULL);

    // Parse jobs from p_batch
    AjmStream stream = { .cur = p_batch, .end = p_batch + batch_size };
    while (stream_has(&stream, sizeof(AjmChunkJob))) {
        AjmChunkJob *job_chunk = (AjmChunkJob *)stream_consume(&stream, sizeof(AjmChunkJob));
        uint8_t ident = chunk_ident(job_chunk->header);
        if (ident == AjmIdentInlineBuf) {
            stream_consume(&stream, job_chunk->size);
            continue;
        }
        if (ident != AjmIdentJob) break;

        if (b->num_jobs == b->cap_jobs) {
            size_t ncap = b->cap_jobs ? b->cap_jobs * 2 : 32;
            AjmParsedJob *nj = (AjmParsedJob *)realloc(b->jobs, ncap * sizeof(AjmParsedJob));
            if (nj) {
                b->jobs = nj;
                b->cap_jobs = ncap;
            }
        }
        if (b->num_jobs < b->cap_jobs) {
            AjmParsedJob *pj = &b->jobs[b->num_jobs++];
            memset(pj, 0, sizeof(*pj));
            pj->instance_id = chunk_payload(job_chunk->header);
            pj->chunk_addr = job_chunk;
            pj->cmd_offset = (uint32_t)((const uint8_t *)job_chunk - p_batch);

            AjmStream sub = { .cur = stream.cur, .end = stream.cur + job_chunk->size };
            while (stream_has(&sub, sizeof(AjmChunkHeader))) {
                AjmChunkHeader *h = (AjmChunkHeader *)sub.cur;
                uint8_t sub_ident = chunk_ident(*h);
                if (sub_ident == AjmIdentInputRunBuf) {
                    AjmChunkBuffer *buf = (AjmChunkBuffer *)stream_consume(&sub, sizeof(AjmChunkBuffer));
                    if (buf && buf->p_address && buf->size > 0 && !pj->input_buf) {
                        pj->input_buf = buf->p_address;
                        pj->input_size = buf->size;
                    }
                    if (buf && buf->p_address && buf->size > 0 && pj->num_inputs < MAX_AJM_OUTPUT_BUFS) {
                        pj->input_bufs[pj->num_inputs] = buf->p_address;
                        pj->input_sizes[pj->num_inputs] = buf->size;
                        pj->num_inputs++;
                    }
                } else if (sub_ident == AjmIdentOutputRunBuf) {
                    AjmChunkBuffer *buf = (AjmChunkBuffer *)stream_consume(&sub, sizeof(AjmChunkBuffer));
                    if (buf && buf->p_address && buf->size > 0 && pj->num_outputs < MAX_AJM_OUTPUT_BUFS) {
                        pj->output_bufs[pj->num_outputs] = buf->p_address;
                        pj->output_sizes[pj->num_outputs] = buf->size;
                        pj->num_outputs++;
                    }
                } else if (sub_ident == AjmIdentInputControlBuf) {
                    AjmChunkBuffer *buf = (AjmChunkBuffer *)stream_consume(&sub, sizeof(AjmChunkBuffer));
                    if (buf) { pj->control_in_buf = buf->p_address; pj->control_in_size = buf->size; }
                } else if (sub_ident == AjmIdentOutputControlBuf) {
                    AjmChunkBuffer *buf = (AjmChunkBuffer *)stream_consume(&sub, sizeof(AjmChunkBuffer));
                    if (buf) { pj->control_out_buf = buf->p_address; pj->control_out_size = buf->size; }
                } else if (sub_ident == AjmIdentControlFlags || sub_ident == AjmIdentRunFlags) {
                    AjmChunkFlags *fl = (AjmChunkFlags *)stream_consume(&sub, sizeof(AjmChunkFlags));
                    if (fl) { pj->flags = ((uint64_t)chunk_payload(fl->header) << 32) | fl->flags_low; }
                } else if (sub_ident == AjmIdentReturnAddressBuf) {
                    AjmChunkBuffer *buf = (AjmChunkBuffer *)stream_consume(&sub, sizeof(AjmChunkBuffer));
                    if (buf) { pj->return_addr = buf->p_address; }
                } else {
                    sub.cur += 4;
                }
            }
        }
        stream_consume(&stream, job_chunk->size);
    }

    *p_out_batch_id = b->id;
    ajm_write_batch_error(ctx, batch_err_gaddr, 0, NULL, 0, NULL);

    // Queue batch to worker
    pthread_mutex_lock(&ajm_ctx->queue_mutex);
    if (!ajm_ctx->queue_head) {
        ajm_ctx->queue_head = b;
        ajm_ctx->queue_tail = b;
    } else {
        ajm_ctx->queue_tail->next = b;
        ajm_ctx->queue_tail = b;
    }
    pthread_cond_signal(&ajm_ctx->queue_cond);
    pthread_mutex_unlock(&ajm_ctx->queue_mutex);

    pthread_mutex_unlock(&g_ajm_lock);
    return 0;
}

void shim_sceAjmBatchStartBuffer(GuestContext *ctx) {
    // rdi context, rsi batch, rdx size, rcx priority (unused), r8 &error, r9 &batch id
    ctx->rax = ajm_batch_start(ctx, (uint32_t)ctx->rdi, ctx->rsi, (uint32_t)ctx->rdx, ctx->r8, ctx->r9);
    SHIM_RETURN();
}

void shim_sceAjmBatchWait(GuestContext *ctx) {
    uint32_t context_id = (uint32_t)ctx->rdi;
    uint32_t batch_id = (uint32_t)ctx->rsi;
    uint32_t timeout_ms = (uint32_t)ctx->rdx;
    uint64_t batch_err_gaddr = ctx->rcx;
    (void)context_id;

    pthread_mutex_lock(&g_ajm_lock);
    AjmBatch *b = NULL;
    for (int i = 1; i < MAX_AJM_BATCHES; i++) {
        if (g_ajm_batches[i].in_use && g_ajm_batches[i].id == batch_id) {
            b = &g_ajm_batches[i];
            break;
        }
    }
    if (!b) {
        pthread_mutex_unlock(&g_ajm_lock);
        ctx->rax = ORBIS_AJM_ERROR_INVALID_BATCH;
        SHIM_RETURN();
    }
    pthread_mutex_unlock(&g_ajm_lock);

    const uint64_t w0 = ajm_stats_on() ? ajm_now_ns() : 0;
    pthread_mutex_lock(&b->mutex);
    int ret = 0;
    if (timeout_ms == 0xFFFFFFFFU) {
        while (!b->finished) {
            pthread_cond_wait(&b->cond, &b->mutex);
        }
    } else {
        struct timeval now;
        gettimeofday(&now, NULL);
        struct timespec ts;
        uint64_t nsec = (uint64_t)now.tv_usec * 1000 + (uint64_t)(timeout_ms % 1000) * 1000000;
        ts.tv_sec = now.tv_sec + (timeout_ms / 1000) + (nsec / 1000000000);
        ts.tv_nsec = nsec % 1000000000;

        while (!b->finished) {
            if (pthread_cond_timedwait(&b->cond, &b->mutex, &ts) != 0) {
                ret = ORBIS_AJM_ERROR_IN_PROGRESS;
                break;
            }
        }
    }
    if (w0) {
        const uint64_t dt = ajm_now_ns() - w0;
        atomic_fetch_add_explicit(&g_ajm_st_waits, 1, memory_order_relaxed);
        atomic_fetch_add_explicit(&g_ajm_st_wait_ns, dt, memory_order_relaxed);
        ajm_stats_max(&g_ajm_st_wait_ns_max, dt);
    }
    bool was_canceled = b->canceled;
    const bool finished = b->finished;
    // The worker wrote these before it set `finished`; they mean nothing before that.
    bool failed = false;
    int32_t error_code = 0;
    const void *error_job = NULL;
    uint32_t error_cmd_offset = 0;
    const void *error_job_ra = NULL;
    if (finished) {
        failed = b->has_error;
        error_code = b->error_code;
        error_job = b->error_job_addr;
        error_cmd_offset = b->error_cmd_offset;
        error_job_ra = b->error_job_ra;
    }
    pthread_mutex_unlock(&b->mutex);

    if (finished && !was_canceled) {
        // Fill the record for the caller's sceAjmBatchErrorDump: the first job the engine could
        // not run, or a cleared record. The call itself still returns 0 (as shadPS4's does): the
        // failure is also in that job's result sideband, and a batch that lost its instance to a
        // racing destroy must not turn into a fatal error for the game.
        if (failed) {
            ajm_write_batch_error(ctx, batch_err_gaddr, error_code, error_job, error_cmd_offset,
                                  error_job_ra);
        } else {
            ajm_write_batch_error(ctx, batch_err_gaddr, 0, NULL, 0, NULL);
        }
    }

    if (ret == 0) {
        pthread_mutex_lock(&g_ajm_lock);
        pthread_mutex_destroy(&b->mutex);
        pthread_cond_destroy(&b->cond);
        b->in_use = false;
        pthread_mutex_unlock(&g_ajm_lock);
    }

    if (was_canceled) {
        ctx->rax = ORBIS_AJM_ERROR_CANCELLED;
    } else {
        ctx->rax = ret;
    }
    SHIM_RETURN();
}

void shim_sceAjmBatchCancel(GuestContext *ctx) {
    uint32_t context_id = (uint32_t)ctx->rdi;
    uint32_t batch_id = (uint32_t)ctx->rsi;
    (void)context_id;

    pthread_mutex_lock(&g_ajm_lock);
    AjmBatch *b = NULL;
    for (int i = 1; i < MAX_AJM_BATCHES; i++) {
        if (g_ajm_batches[i].in_use && g_ajm_batches[i].id == batch_id) {
            b = &g_ajm_batches[i];
            break;
        }
    }
    if (!b) {
        pthread_mutex_unlock(&g_ajm_lock);
        ctx->rax = ORBIS_AJM_ERROR_INVALID_BATCH;
        SHIM_RETURN();
    }
    pthread_mutex_lock(&b->mutex);
    b->canceled = true;
    pthread_cond_broadcast(&b->cond);
    pthread_mutex_unlock(&b->mutex);
    pthread_mutex_unlock(&g_ajm_lock);

    ctx->rax = 0;
    SHIM_RETURN();
}

// SceAjmBatchInfo, the builder state of a batch: the buffer, the bytes used so far and its size.
typedef struct {
    uint64_t p_buffer;
    uint64_t offset;
    uint64_t size;
} AjmBatchInfo;

static const char *ajm_error_name(int32_t code) {
    switch ((uint32_t)code) {
    case ORBIS_AJM_ERROR_UNKNOWN: return "UNKNOWN";
    case ORBIS_AJM_ERROR_INVALID_CONTEXT: return "INVALID_CONTEXT";
    case ORBIS_AJM_ERROR_INVALID_INSTANCE: return "INVALID_INSTANCE";
    case ORBIS_AJM_ERROR_INVALID_BATCH: return "INVALID_BATCH";
    case ORBIS_AJM_ERROR_INVALID_PARAMETER: return "INVALID_PARAMETER";
    case ORBIS_AJM_ERROR_OUT_OF_MEMORY: return "OUT_OF_MEMORY";
    case ORBIS_AJM_ERROR_OUT_OF_RESOURCES: return "OUT_OF_RESOURCES";
    case ORBIS_AJM_ERROR_CODEC_NOT_SUPPORTED: return "CODEC_NOT_SUPPORTED";
    case ORBIS_AJM_ERROR_CODEC_ALREADY_REGISTERED: return "CODEC_ALREADY_REGISTERED";
    case ORBIS_AJM_ERROR_CODEC_NOT_REGISTERED: return "CODEC_NOT_REGISTERED";
    case ORBIS_AJM_ERROR_WRONG_REVISION_FLAG: return "WRONG_REVISION_FLAG";
    case ORBIS_AJM_ERROR_FLAG_NOT_SUPPORTED: return "FLAG_NOT_SUPPORTED";
    case ORBIS_AJM_ERROR_BUSY: return "BUSY";
    case ORBIS_AJM_ERROR_BAD_PRIORITY: return "BAD_PRIORITY";
    case ORBIS_AJM_ERROR_IN_PROGRESS: return "IN_PROGRESS";
    case ORBIS_AJM_ERROR_RETRY: return "RETRY";
    case ORBIS_AJM_ERROR_MALFORMED_BATCH: return "MALFORMED_BATCH";
    case ORBIS_AJM_ERROR_JOB_CREATION: return "JOB_CREATION";
    case ORBIS_AJM_ERROR_INVALID_OPCODE: return "INVALID_OPCODE";
    case ORBIS_AJM_ERROR_PRIORITY_VIOLATION: return "PRIORITY_VIOLATION";
    case ORBIS_AJM_ERROR_BUFFER_TOO_BIG: return "BUFFER_TOO_BIG";
    case ORBIS_AJM_ERROR_INVALID_ADDRESS: return "INVALID_ADDRESS";
    case ORBIS_AJM_ERROR_CANCELLED: return "CANCELLED";
    default: return "?";
    }
}

// sceAjmBatchErrorDump(const SceAjmBatchInfo *batch, const SceAjmBatchError *error).
// Evidence: the inFAMOUS call site at 0x872e4d passes a 24-byte SceAjmBatchInfo (shadPS4's
// AjmBatchInfo: buffer, offset, size) and the 32-byte record that sceAjmBatchStartBuffer just
// failed to fill, in that order. Everything else is this runtime's own choice: the stderr
// print, INVALID_PARAMETER for a NULL argument and INVALID_BATCH for a batch whose named
// command lies outside its used bytes (shadPS4 stubs the function, so there is no console
// reference for the codes). An empty record (error_code 0) prints nothing; a record without a
// job (a StartBuffer failure) prints the code only.
void shim_sceAjmBatchErrorDump(GuestContext *ctx) {
    const AjmBatchInfo *info = (const AjmBatchInfo *)guest_to_host(ctx, ctx->rdi);
    const OrbisAjmBatchError *err = (const OrbisAjmBatchError *)guest_to_host(ctx, ctx->rsi);
    if (!info || !err) {
        ctx->rax = ORBIS_AJM_ERROR_INVALID_PARAMETER;
        SHIM_RETURN();
    }
    if (err->error_code == 0) {
        ctx->rax = 0;
        SHIM_RETURN();
    }
    char hex[32 * 3 + 1];
    hex[0] = 0;
    if (err->job_addr) {
        // The failing command must lie inside the part of the buffer the builder has filled.
        const uint8_t *buf = (const uint8_t *)guest_to_host(ctx, info->p_buffer);
        if (!buf || info->offset > info->size || err->cmd_offset >= info->offset) {
            ctx->rax = ORBIS_AJM_ERROR_INVALID_BATCH;
            SHIM_RETURN();
        }
        const size_t room = (size_t)(info->offset - err->cmd_offset);
        const size_t n = room < 32 ? room : 32;
        for (size_t i = 0; i < n; i++) {
            snprintf(hex + i * 3, 4, "%02x ", buf[err->cmd_offset + i]);
        }
        hex[n * 3] = 0;
    }
    fprintf(stderr, "[AJM] batch error 0x%08x (%s)", (uint32_t)err->error_code,
            ajm_error_name(err->error_code));
    if (err->job_addr) {
        fprintf(stderr, ": command at offset 0x%x, job %p, return address %p\n[AJM]   command bytes: %s",
                err->cmd_offset, err->job_addr, err->job_ra, hex);
    }
    fprintf(stderr, "\n");
    ctx->rax = 0;
    SHIM_RETURN();
}

// sceAjmDecAt9ParseConfigData(config, info). Evidence: the config word layout is libatrac9's
// (decinit.c ReadConfigData: header 0xFE, 4-bit rate index, 3-bit channel config, a 0 bit,
// 11-bit frame bytes - 1, 2-bit superframe index) and the output fields are shadPS4's
// AjmSidebandDecAt9CodecInfo. inFAMOUS does not import this function, and no reference gives
// its signature: taking a pointer to the 4 config bytes (the start of
// AjmDecAt9InitializeParameters) and a pointer to the 16-byte codec info, and returning
// INVALID_PARAMETER for a config the decoder refuses, are this runtime's own choices.
void shim_sceAjmDecAt9ParseConfigData(GuestContext *ctx) {
    const uint8_t *config = (const uint8_t *)guest_to_host(ctx, ctx->rdi);
    OrbisAjmSidebandDecAt9CodecInfo *out = (OrbisAjmSidebandDecAt9CodecInfo *)guest_to_host(ctx, ctx->rsi);
    if (!config || !out) {
        ctx->rax = ORBIS_AJM_ERROR_INVALID_PARAMETER;
        SHIM_RETURN();
    }
    unsigned char cfg[ORBIS_AT9_CONFIG_DATA_SIZE];
    memcpy(cfg, config, sizeof(cfg));
    // Check what libatrac9 indexes tables with before handing it the word: header, the validation
    // bit, and a channel config below the 6 entries of its ChannelConfigs[]. All 16 rate indices
    // have entries in its sample-rate, frame-samples-power and band-count tables.
    const uint32_t word = ((uint32_t)cfg[0] << 24) | ((uint32_t)cfg[1] << 16) | ((uint32_t)cfg[2] << 8) | cfg[3];
    const uint32_t channel_config = (word >> 17) & 0x7;
    const uint32_t validation_bit = (word >> 16) & 0x1;
    if (cfg[0] != 0xFE || validation_bit != 0 || channel_config >= 6) {
        ctx->rax = ORBIS_AJM_ERROR_INVALID_PARAMETER;
        SHIM_RETURN();
    }
    void *handle = Atrac9GetHandle();
    if (!handle) {
        ctx->rax = ORBIS_AJM_ERROR_OUT_OF_MEMORY;
        SHIM_RETURN();
    }
    // Atrac9InitDecoder rebuilds the library's global tables, which the worker reads while it
    // decodes under g_ajm_lock.
    Atrac9CodecInfo info;
    pthread_mutex_lock(&g_ajm_lock);
    const bool ok = Atrac9InitDecoder(handle, cfg) == 0 && Atrac9GetCodecInfo(handle, &info) == 0 &&
                    info.superframeSize > 0 && info.framesInSuperframe > 0 && info.frameSamples > 0;
    pthread_mutex_unlock(&g_ajm_lock);
    Atrac9ReleaseHandle(handle);
    if (!ok) {
        ctx->rax = ORBIS_AJM_ERROR_INVALID_PARAMETER;
        SHIM_RETURN();
    }
    out->super_frame_size = (uint32_t)info.superframeSize;
    out->frames_in_super_frame = (uint32_t)info.framesInSuperframe;
    out->next_frame_size = (uint32_t)info.superframeSize; // a fresh stream starts at a superframe
    out->frame_samples = (uint32_t)info.frameSamples;
    ctx->rax = 0;
    SHIM_RETURN();
}

void shim_sceAjmDecMp3ParseFrame(GuestContext *ctx) {
    ctx->rax = 0;
    SHIM_RETURN();
}

void shim_sceAjmStrError(GuestContext *ctx) {
    ctx->rax = 0;
    SHIM_RETURN();
}


// ---- PS5 batch builder API (libSceAjm.native: sceAjmBatchInitialize / Job* / Start)
//
// The PS5 title builds a batch through a SceAjmBatchInfo {buffer, offset, size} (guest addresses
// and byte counts) and starts it with sceAjmBatchStart. The jobs are encoded as the same chunk
// records the PS4 *BufferRa functions write, so the PS4 parser, worker and codecs run them
// unchanged. Codecs without a decoder here (anything but ATRAC9 / MP3) fail the job with a codec
// result at Start/Wait time like any unsupported codec; never a silent success.

#define AJM5_CONTROL_RESET_FLAGS ((uint64_t)AJM_CONTROL_RESET << 13)
#define AJM5_CONTROL_INIT_FLAGS ((uint64_t)AJM_CONTROL_INITIALIZE << 13)
#define AJM5_DECODE_FLAGS ((uint64_t)AJM_SIDEBAND_STREAM << 45)
#define AJM5_RESULT_SIZE 8 // SidebandResult
#define AJM5_DECODE_SIDEBAND_SIZE (8 + 16) // SidebandResult + SidebandStream
#define AJM5_MAX_INLINE 256

// NPS5_AJM5_STRICT=1 (default off; title profile switch): sceAjmBatchJobDecode writes its whole
// 24-byte Result + Stream sideband and decodes every ATRAC9 frame / Opus packet that fits, as the
// PS5 library does (default: 16 bytes, one frame, the behaviour titles were validated with), and
// sceAjmBatchJobInitialize copies its codec parameters into the batch at build time.
static bool ajm5_strict(void) {
    const char *v = getenv("NPS5_AJM5_STRICT");
    return v && v[0] == '1';
}

// The four builders below were unbound imports before 2026-12. A title that runs with
// NPS5_UNRESOLVED_RET0=1 was validated with them answering 0 and appending nothing; it keeps that
// unless NPS5_HLE2612=1 opts it in. Every other title (unbound = abort) gets the builders.
static bool ajm5_legacy_ret0(void) {
    const char *on = getenv("NPS5_HLE2612");
    if (on && on[0] == '1') return false;
    const char *r0 = getenv("NPS5_UNRESOLVED_RET0");
    return r0 && r0[0] == '1';
}
#define AJM5_LEGACY_RET0()                                                                                             \
    do {                                                                                                               \
        if (ajm5_legacy_ret0()) {                                                                                      \
            ctx->rax = 0;                                                                                              \
            SHIM_RETURN();                                                                                             \
        }                                                                                                              \
    } while (0)

typedef struct {
    uint64_t gaddr;
    uint64_t size;
} Ajm5Buf; // guest SceAjmBuffer {void *p; size_t size}

// Appends one job to the batch described by info (guest address). run != 0: a run job with the
// given input and output run buffers; otherwise a control job with ins[0] as its control input.
// inline_data (copied now, into an inline chunk ahead of the job) replaces ins for a control job:
// parameters the caller may free or reuse before the batch runs. Returns 0 or an ORBIS_AJM_ERROR_*.
static uint64_t ajm5_append(GuestContext *ctx, uint64_t info_gaddr, uint32_t instance, int run, uint64_t flags,
                            const Ajm5Buf *ins, size_t nin, const Ajm5Buf *outs, size_t nout, const void *inline_data,
                            size_t inline_size, uint64_t sb_gaddr, uint64_t sb_size) {
    AjmBatchInfo *info = (AjmBatchInfo *)guest_to_host(ctx, info_gaddr);
    if (!info || !info->p_buffer) return ORBIS_AJM_ERROR_INVALID_PARAMETER;
    const size_t inline_room = inline_data ? sizeof(AjmChunkJob) + ((inline_size + 7) & ~(size_t)7) : 0;
    const size_t need = inline_room + sizeof(AjmChunkJob) + nin * sizeof(AjmChunkBuffer) + sizeof(AjmChunkFlags) +
                        nout * sizeof(AjmChunkBuffer) + sizeof(AjmChunkBuffer);
    if (info->offset > info->size || need > info->size - info->offset) {
        return ORBIS_AJM_ERROR_JOB_CREATION;
    }
    uint8_t *base = (uint8_t *)guest_to_host(ctx, info->p_buffer);
    if (!base) return ORBIS_AJM_ERROR_INVALID_PARAMETER;
    uint8_t *p = base + info->offset;
    void *inline_copy = NULL;
    if (inline_data) {
        AjmChunkJob *il = (AjmChunkJob *)p;
        il->header = make_chunk_header(AjmIdentInlineBuf, 0);
        il->size = (uint32_t)(inline_room - sizeof(AjmChunkJob));
        inline_copy = p + sizeof(AjmChunkJob);
        memset(inline_copy, 0, il->size);
        memcpy(inline_copy, inline_data, inline_size);
        p += inline_room;
    }
    AjmChunkJob *job = (AjmChunkJob *)p;
    job->header = make_chunk_header(AjmIdentJob, instance);
    uint8_t *cur = p + sizeof(AjmChunkJob);
    for (size_t i = 0; i < nin; i++) {
        AjmChunkBuffer *in = (AjmChunkBuffer *)cur;
        in->header = make_chunk_header(run ? AjmIdentInputRunBuf : AjmIdentInputControlBuf, 0);
        if (!run && inline_copy) {
            in->size = (uint32_t)inline_size;
            in->p_address = inline_copy;
        } else {
            in->size = (uint32_t)ins[i].size;
            in->p_address = guest_to_host(ctx, ins[i].gaddr);
        }
        cur += sizeof(AjmChunkBuffer);
    }
    AjmChunkFlags *fl = (AjmChunkFlags *)cur;
    fl->header = make_chunk_header(run ? AjmIdentRunFlags : AjmIdentControlFlags, (uint32_t)(flags >> 32));
    fl->flags_low = (uint32_t)flags;
    cur += sizeof(AjmChunkFlags);
    for (size_t i = 0; run && i < nout; i++) {
        AjmChunkBuffer *out = (AjmChunkBuffer *)cur;
        out->header = make_chunk_header(AjmIdentOutputRunBuf, 0);
        out->size = (uint32_t)outs[i].size;
        out->p_address = guest_to_host(ctx, outs[i].gaddr);
        cur += sizeof(AjmChunkBuffer);
    }
    AjmChunkBuffer *sb = (AjmChunkBuffer *)cur;
    sb->header = make_chunk_header(AjmIdentOutputControlBuf, 0);
    sb->size = (uint32_t)sb_size;
    sb->p_address = guest_to_host(ctx, sb_gaddr);
    cur += sizeof(AjmChunkBuffer);
    job->size = (uint32_t)(cur - (p + sizeof(AjmChunkJob)));
    info->offset = (uint64_t)(cur - base);
    return 0;
}

// One input / one output (run) or one control input (control) job.
static uint64_t ajm5_append_job(GuestContext *ctx, uint64_t info_gaddr, uint32_t instance, int run, uint64_t flags,
                                uint64_t in_gaddr, uint64_t in_size, uint64_t out_gaddr, uint64_t out_size,
                                uint64_t sb_gaddr, uint64_t sb_size) {
    const Ajm5Buf in = {in_gaddr, in_size}, out = {out_gaddr, out_size};
    return ajm5_append(ctx, info_gaddr, instance, run, flags, &in, 1, &out, run ? 1 : 0, NULL, 0, sb_gaddr, sb_size);
}

// int sceAjmBatchInitialize(void *buffer, size_t size, SceAjmBatchInfo *info)
void shim_sceAjmBatchInitialize(GuestContext *ctx) {
    AjmBatchInfo *info = (AjmBatchInfo *)guest_to_host(ctx, ctx->rdx);
    if (!ctx->rdi || !info) {
        ctx->rax = ORBIS_AJM_ERROR_INVALID_PARAMETER;
    } else {
        info->p_buffer = ctx->rdi;
        info->offset = 0;
        info->size = ctx->rsi;
        ctx->rax = 0;
    }
    SHIM_RETURN();
}

// int sceAjmBatchJobInitialize(info, instance, const void *codecParams, size_t size, void *result)
void shim_sceAjmBatchJobInitialize(GuestContext *ctx) {
    const void *prm = guest_to_host(ctx, ctx->rdx);
    if (ajm5_strict() && prm && ctx->rcx > 0 && ctx->rcx <= AJM5_MAX_INLINE) {
        const Ajm5Buf none = {0, 0};
        ctx->rax = ajm5_append(ctx, ctx->rdi, (uint32_t)ctx->rsi, 0, AJM5_CONTROL_INIT_FLAGS, &none, 1, NULL, 0, prm,
                               (size_t)ctx->rcx, ctx->r8, AJM5_RESULT_SIZE);
    } else {
        ctx->rax = ajm5_append_job(ctx, ctx->rdi, (uint32_t)ctx->rsi, 0, AJM5_CONTROL_INIT_FLAGS, ctx->rdx, ctx->rcx, 0,
                                   0, ctx->r8, 8);
    }
    SHIM_RETURN();
}

// int sceAjmBatchJobClearContext(info, instance, void *result)
void shim_sceAjmBatchJobClearContext(GuestContext *ctx) {
    ctx->rax = ajm5_append_job(ctx, ctx->rdi, (uint32_t)ctx->rsi, 0, AJM5_CONTROL_RESET_FLAGS, 0, 0,
                               0, 0, ctx->rdx, 8);
    SHIM_RETURN();
}

// int sceAjmBatchJobDecode(info, instance, const void *in, size_t inSize, void *pcm, size_t pcmSize,
//                          void *result)   result is the 7th argument, on the stack
void shim_sceAjmBatchJobDecode(GuestContext *ctx) {
    uint64_t result = NPS5_GUEST_STACK_ARG(ctx, 0);
    if (ajm5_strict()) {
        ctx->rax = ajm5_append_job(ctx, ctx->rdi, (uint32_t)ctx->rsi, 1, AJM5_DECODE_FLAGS | AJM5_PRIV_ALL_FRAMES,
                                   ctx->rdx, ctx->rcx, ctx->r8, ctx->r9, result, AJM5_DECODE_SIDEBAND_SIZE);
    } else {
        ctx->rax = ajm5_append_job(ctx, ctx->rdi, (uint32_t)ctx->rsi, 1, AJM5_DECODE_FLAGS, ctx->rdx, ctx->rcx, ctx->r8,
                                   ctx->r9, result, 16);
    }
    SHIM_RETURN();
}

// int sceAjmBatchJobDecodeSplit(info, instance, const SceAjmBuffer *in, size_t inCount,
//                               const SceAjmBuffer *out, size_t outCount, void *result)
// result (7th argument, on the stack) receives Result + Stream (24 bytes). The input buffers are
// one bitstream (a ring buffer's tail and head); the PCM is spread over the outputs in order.
void shim_sceAjmBatchJobDecodeSplit(GuestContext *ctx) {
    AJM5_LEGACY_RET0();
    const uint64_t result = NPS5_GUEST_STACK_ARG(ctx, 0);
    const uint64_t nin = ctx->rcx, nout = ctx->r9;
    const uint64_t *in_arr = (const uint64_t *)guest_to_host(ctx, ctx->rdx);
    const uint64_t *out_arr = (const uint64_t *)guest_to_host(ctx, ctx->r8);
    if (nin > MAX_AJM_OUTPUT_BUFS || nout > MAX_AJM_OUTPUT_BUFS || (nin && !in_arr) || (nout && !out_arr)) {
        ctx->rax = ORBIS_AJM_ERROR_INVALID_PARAMETER;
        SHIM_RETURN();
    }
    Ajm5Buf ins[MAX_AJM_OUTPUT_BUFS], outs[MAX_AJM_OUTPUT_BUFS];
    for (uint64_t i = 0; i < nin; i++) {
        ins[i].gaddr = in_arr[2 * i];
        ins[i].size = in_arr[2 * i + 1];
    }
    for (uint64_t i = 0; i < nout; i++) {
        outs[i].gaddr = out_arr[2 * i];
        outs[i].size = out_arr[2 * i + 1];
    }
    ctx->rax = ajm5_append(ctx, ctx->rdi, (uint32_t)ctx->rsi, 1,
                           AJM5_DECODE_FLAGS | AJM5_PRIV_ALL_FRAMES | AJM5_PRIV_JOIN_INPUTS, ins, (size_t)nin, outs,
                           (size_t)nout, NULL, 0, result, AJM5_DECODE_SIDEBAND_SIZE);
    SHIM_RETURN();
}

// int sceAjmBatchJobSetGaplessDecode(info, instance, const SceAjmSidebandGaplessDecode *gapless,
//                                    int reset, void *result)
// The 8-byte {total, skip, skipped} is copied into the batch now (NULL reads as zeros).
void shim_sceAjmBatchJobSetGaplessDecode(GuestContext *ctx) {
    AJM5_LEGACY_RET0();
    OrbisAjmSidebandGaplessDecode gp;
    memset(&gp, 0, sizeof(gp));
    const void *src = guest_to_host(ctx, ctx->rdx);
    if (src) memcpy(&gp, src, sizeof(gp));
    const uint64_t flags = AJM5_PRIV_SET_GAPLESS | (((int32_t)ctx->rcx != 0) ? AJM5_PRIV_GAPLESS_RESET : 0);
    const Ajm5Buf none = {0, 0};
    ctx->rax = ajm5_append(ctx, ctx->rdi, (uint32_t)ctx->rsi, 0, flags, &none, 1, NULL, 0, &gp, sizeof(gp), ctx->r8,
                           AJM5_RESULT_SIZE);
    SHIM_RETURN();
}

// int sceAjmBatchJobSetResampleParametersEx(info, instance, float ratioStart,
//                                           float ratioChangePerSample, uint32_t flags, void *result)
// The floats arrive in xmm0 / xmm1, flags in rdx, result in rcx. ratioStart must be finite and
// > 0, the change finite (else SCE_AJM_ERROR_INVALID_PARAMETER, as the PS5 library answers).
void shim_sceAjmBatchJobSetResampleParametersEx(GuestContext *ctx) {
    AJM5_LEGACY_RET0();
    const float prm[2] = {ctx->xmm[0].f32[0], ctx->xmm[1].f32[0]};
    if (!isfinite(prm[0]) || prm[0] <= 0.0f || !isfinite(prm[1])) {
        ctx->rax = ORBIS_AJM_ERROR_INVALID_PARAMETER;
        SHIM_RETURN();
    }
    const Ajm5Buf none = {0, 0};
    ctx->rax = ajm5_append(ctx, ctx->rdi, (uint32_t)ctx->rsi, 0, AJM5_PRIV_SET_RESAMPLE, &none, 1, NULL, 0, prm,
                           sizeof(prm), ctx->rcx, AJM5_RESULT_SIZE);
    SHIM_RETURN();
}

// int sceAjmBatchJobGetResampleInfo(info, instance, void *result)
// result receives Result + SidebandResampleInfo {ratio, held samples} (48 bytes).
void shim_sceAjmBatchJobGetResampleInfo(GuestContext *ctx) {
    AJM5_LEGACY_RET0();
    const Ajm5Buf none = {0, 0};
    ctx->rax = ajm5_append(ctx, ctx->rdi, (uint32_t)ctx->rsi, 0, AJM5_PRIV_RESAMPLE_INFO, &none, 1, NULL, 0, NULL, 0,
                           ctx->rdx, AJM5_RESULT_SIZE + sizeof(OrbisAjmSidebandResampleInfo));
    SHIM_RETURN();
}

// int sceAjmBatchStart(uint32_t context, const SceAjmBatchInfo *info, int priority,
//                      SceAjmBatchError *error, uint32_t *batch)
void shim_sceAjmBatchStart(GuestContext *ctx) {
    const AjmBatchInfo *info = (const AjmBatchInfo *)guest_to_host(ctx, ctx->rsi);
    if (!info || !info->p_buffer || info->offset > info->size || (info->offset & 7) != 0) {
        ctx->rax = ajm_start_fail(ctx, ctx->rcx, ORBIS_AJM_ERROR_INVALID_PARAMETER);
    } else {
        ctx->rax = ajm_batch_start(ctx, (uint32_t)ctx->rdi, info->p_buffer, (uint32_t)info->offset,
                                   ctx->rcx, ctx->r8);
    }
    SHIM_RETURN();
}

void ps4_ajm_destroy(void) {
    pthread_mutex_lock(&g_ajm_lock);
    for (int i = 1; i < MAX_AJM_CONTEXTS; i++) {
        if (g_ajm_contexts[i].in_use) {
            AjmContext *ajm_ctx = &g_ajm_contexts[i];
            pthread_mutex_lock(&ajm_ctx->queue_mutex);
            ajm_ctx->worker_stop = true;
            pthread_cond_broadcast(&ajm_ctx->queue_cond);
            pthread_mutex_unlock(&ajm_ctx->queue_mutex);
            pthread_join(ajm_ctx->worker_thread, NULL);
            pthread_mutex_destroy(&ajm_ctx->queue_mutex);
            pthread_cond_destroy(&ajm_ctx->queue_cond);
            ajm_ctx->in_use = false;
        }
    }
    for (int i = 1; i < MAX_AJM_INSTANCES; i++) {
        if (g_ajm_instances[i].in_use) {
            ajm_log_destroyed(&g_ajm_instances[i]);
            if (g_ajm_instances[i].at9_handle) {
                Atrac9ReleaseHandle(g_ajm_instances[i].at9_handle);
                g_ajm_instances[i].at9_handle = NULL;
            }
            if (g_ajm_instances[i].pcm_buffer) {
                free(g_ajm_instances[i].pcm_buffer);
                g_ajm_instances[i].pcm_buffer = NULL;
            }
            free(g_ajm_instances[i].rs_frames);
            g_ajm_instances[i].rs_frames = NULL;
            ajm_opus_close(&g_ajm_instances[i]);
            free(g_ajm_instances[i].opus_f);
            g_ajm_instances[i].opus_f = NULL;
            g_ajm_instances[i].in_use = false;
        }
    }
    for (int i = 1; i < MAX_AJM_BATCHES; i++) {
        if (g_ajm_batches[i].in_use) {
            pthread_mutex_destroy(&g_ajm_batches[i].mutex);
            pthread_cond_destroy(&g_ajm_batches[i].cond);
            g_ajm_batches[i].in_use = false;
        }
        if (g_ajm_batches[i].jobs) {
            free(g_ajm_batches[i].jobs);
            g_ajm_batches[i].jobs = NULL;
            g_ajm_batches[i].cap_jobs = 0;
        }
    }
    pthread_mutex_unlock(&g_ajm_lock);
}
