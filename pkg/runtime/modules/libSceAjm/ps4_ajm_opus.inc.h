// SPDX-License-Identifier: GPL-2.0-or-later
//
// libSceAjm Opus decoder (codec 24), included by ps4_ajm.c. Gated by NPS5_AJM_OPUS=1 (default off:
// with it off nothing here runs and codec 24 stays refused). libopus (BSD-3-Clause) is loaded with
// dlopen the first time Opus is enabled and used, so no other title and no release build links or
// loads it. Packet framing and sideband semantics follow rps5e crates/ps5hle audio/ajm/opus.rs
// (GPL-2.0-only): the run input is a sequence of packets, each prefixed by its 16-bit little-endian
// size; Initialize parameters are {u32 channels, u32 sample_rate (48000), u32 mapping_family}
// (family may be left out = 0); codec info is {u32 frames in the last packet}.
// Mapping family 0: mono/stereo. Family 1: Vorbis channel order, 1..8 channels (RFC 7845). Family
// 255: the stream layout is read from the first packet (self-delimited streams).
// Signed 16-bit output is soft clipped per decoded packet (opus_pcm_soft_clip, memory per channel,
// cleared by Initialize and Reset) and stored as x * 32768 saturated: what the libopus integer
// decoder (opus_decode / opus_multistream_decode) returns. Float and S32 output are not soft
// clipped. Hand port of AnyPS5 #28208; the console's own clipping curve is not measured.

#include <dlfcn.h>

#define AJM_OPUS_MAX_CH 8
#define AJM_OPUS_MAX_SAMPLES 5760 // 120 ms at 48 kHz, per channel
#define AJM_OPUS_INTERNAL_INVALID_PACKET 0x1043
#define AJM_OPUS_INTERNAL_BAD_LAYOUT ((int32_t)0xFFFF8800u)

typedef struct {
    void *(*create)(int32_t fs, int ch, int streams, int coupled, const unsigned char *mapping, int *err);
    int (*decode_float)(void *dec, const unsigned char *data, int32_t len, float *pcm, int frame_size, int decode_fec);
    void (*destroy)(void *dec);
    void (*soft_clip)(float *pcm, int frame_size, int channels, float *softclip_mem); // optional
} AjmOpusLib;

static AjmOpusLib g_ajm_opus_lib;
static int g_ajm_opus_lib_state; // 0 = not tried, 1 = loaded, -1 = failed (guarded by g_ajm_lock)
static bool g_ajm_opus_logged_framing;

bool ps4_ajm_opus_enabled(void) {
    const char *e = getenv("NPS5_AJM_OPUS");
    return e && *e && strcmp(e, "0") != 0;
}

// Load libopus. NPS5_LIBOPUS (a path) overrides the search list. Called with g_ajm_lock held.
static bool ajm_opus_lib_load(void) {
    if (g_ajm_opus_lib_state != 0) return g_ajm_opus_lib_state > 0;
    const char *env = getenv("NPS5_LIBOPUS");
    const char *names[] = {env && *env ? env : NULL,         "libopus.0.dylib", "/opt/homebrew/lib/libopus.0.dylib",
                           "/usr/local/lib/libopus.0.dylib", "libopus.so.0",    NULL};
    void *h = NULL;
    for (int i = 0; names[i] || i == 0; i++) {
        if (!names[i]) continue;
        h = dlopen(names[i], RTLD_NOW | RTLD_LOCAL);
        if (h) break;
    }
    AjmOpusLib l;
    memset(&l, 0, sizeof(l));
    if (h) {
        *(void **)&l.create = dlsym(h, "opus_multistream_decoder_create");
        *(void **)&l.decode_float = dlsym(h, "opus_multistream_decode_float");
        *(void **)&l.destroy = dlsym(h, "opus_multistream_decoder_destroy");
        *(void **)&l.soft_clip = dlsym(h, "opus_pcm_soft_clip"); // libopus >= 1.1; else S16 hard clips
    }
    if (!l.create || !l.decode_float || !l.destroy) {
        fprintf(stderr, "[AJM] NPS5_AJM_OPUS=1 but libopus could not be loaded (set NPS5_LIBOPUS=<path>)\n");
        g_ajm_opus_lib_state = -1;
        return false;
    }
    g_ajm_opus_lib = l;
    g_ajm_opus_lib_state = 1;
    return true;
}

// (frames, samples per frame at 48 kHz) of an Opus packet from its TOC byte.
static void ajm_opus_packet_layout(const uint8_t *p, size_t n, uint32_t *frames, uint32_t *frame_samples) {
    const uint32_t config = p[0] >> 3;
    switch (p[0] & 3) {
        case 0: *frames = 1; break;
        case 3: *frames = n > 1 ? (uint32_t)(p[1] & 0x3F) : 0; break;
        default: *frames = 2; break;
    }
    if (config >= 16)
        *frame_samples = 120u << (config & 3);
    else if (config >= 12)
        *frame_samples = 480u << (config & 1);
    else if ((config & 3) == 3)
        *frame_samples = 2880;
    else
        *frame_samples = 480u << (config & 3);
}

static bool ajm_opus_frame_len(const uint8_t *d, size_t n, size_t *at, size_t *len) {
    if (*at >= n) return false;
    size_t first = d[(*at)++];
    if (first < 252) {
        *len = first;
        return true;
    }
    if (*at >= n) return false;
    *len = first + 4 * (size_t)d[(*at)++];
    return true;
}

// Bytes of the self-delimited packet at the start of d (RFC 6716 appendix B); 0 when malformed.
static size_t ajm_opus_self_delimited(const uint8_t *d, size_t n) {
    if (n == 0) return 0;
    size_t at = 1, a, b;
    switch (d[0] & 3) {
        case 0: return ajm_opus_frame_len(d, n, &at, &a) ? at + a : 0;
        case 1: return ajm_opus_frame_len(d, n, &at, &a) ? at + 2 * a : 0;
        case 2:
            if (!ajm_opus_frame_len(d, n, &at, &a) || !ajm_opus_frame_len(d, n, &at, &b)) return 0;
            return at + a + b;
        default: {
            if (at >= n) return 0;
            uint8_t count = d[at++];
            size_t frames = count & 0x3F, padding = 0, total = 0;
            if (frames == 0) return 0;
            if (count & 0x40) {
                for (;;) {
                    if (at >= n) return 0;
                    uint8_t v = d[at++];
                    padding += v == 255 ? 254 : v;
                    if (v != 255) break;
                }
            }
            if (count & 0x80) {
                for (size_t i = 0; i < frames; i++) {
                    if (!ajm_opus_frame_len(d, n, &at, &a)) return 0;
                    total += a;
                }
            } else {
                if (!ajm_opus_frame_len(d, n, &at, &a)) return 0;
                total = a * frames;
            }
            return at + total + padding;
        }
    }
}

// Streams / coupled streams of a family 255 packet of `ch` channels (streams are counted until
// they make the channels; a stream whose TOC has the stereo bit is coupled).
static bool ajm_opus_packet_streams(const uint8_t *p, size_t n, uint32_t ch, int *streams, int *coupled) {
    uint32_t s = 0, c = 0;
    size_t off = 0;
    while (off < n) {
        if (p[off] & 4) c++;
        s++;
        if (c * 2 + (s - c) >= ch) break;
        size_t b = ajm_opus_self_delimited(p + off, n - off);
        if (b == 0 || b >= n - off) break;
        off += b;
    }
    if (c * 2 + (s - c) != ch) return false;
    *streams = (int)s;
    *coupled = (int)c;
    return true;
}

static const uint8_t k_vorbis_streams[8] = {1, 1, 2, 2, 3, 4, 4, 5};
static const uint8_t k_vorbis_coupled[8] = {0, 1, 1, 2, 2, 2, 3, 3};
static const uint8_t k_vorbis_map[8][8] = {
    {0, 0, 0, 0, 0, 0, 0, 0}, {0, 1, 0, 0, 0, 0, 0, 0}, {0, 2, 1, 0, 0, 0, 0, 0}, {0, 1, 2, 3, 0, 0, 0, 0},
    {0, 4, 1, 2, 3, 0, 0, 0}, {0, 4, 1, 2, 3, 5, 0, 0}, {0, 4, 1, 2, 3, 5, 6, 0}, {0, 6, 1, 2, 3, 4, 5, 7},
};

static void ajm_opus_close(AjmInstance *inst) {
    if (inst->opus_dec && g_ajm_opus_lib.destroy) g_ajm_opus_lib.destroy(inst->opus_dec);
    inst->opus_dec = NULL;
}

static bool ajm_opus_open(AjmInstance *inst, int streams, int coupled) {
    ajm_opus_close(inst);
    const uint32_t c = inst->opus_ch;
    uint8_t map[AJM_OPUS_MAX_CH];
    if (inst->opus_family == 1) {
        streams = k_vorbis_streams[c - 1];
        coupled = k_vorbis_coupled[c - 1];
        memcpy(map, k_vorbis_map[c - 1], sizeof(map));
    } else if (inst->opus_family == 255 && c > 1) {
        for (uint32_t i = 0; i < c; i++)
            map[i] = (uint8_t)i;
    } else { // family 0
        streams = 1;
        coupled = c == 2 ? 1 : 0;
        map[0] = 0;
        map[1] = 1;
    }
    inst->opus_streams = streams;
    inst->opus_coupled = coupled;
    memcpy(inst->opus_map, map, sizeof(map));
    int err = 0;
    inst->opus_dec = g_ajm_opus_lib.create(48000, (int)c, streams, coupled, map, &err);
    return inst->opus_dec != NULL && err == 0;
}

// Control INITIALIZE for an Opus instance. Returns AJM result bits (0 = ok). *used = parameter bytes.
static int32_t ajm_opus_initialize(AjmInstance *inst, const uint8_t *p, size_t n, size_t *used) {
    *used = n < 12 ? n : 12;
    ajm_opus_close(inst);
    inst->opus_layout_pending = false;
    inst->is_initialized = false;
    inst->total_samples = 0;
    inst->opus_frames_last = 0;
    memset(inst->opus_softclip_mem, 0, sizeof(inst->opus_softclip_mem));
    if (n < 8) return ORBIS_AJM_RESULT_INVALID_PARAM | ORBIS_AJM_RESULT_FATAL;
    uint32_t w[3] = {0, 0, 0};
    memcpy(w, p, n >= 12 ? 12 : 8);
    const uint32_t ch = w[0], rate = w[1], family = n >= 12 ? w[2] : 0;
    if (ch == 0 || ch > AJM_OPUS_MAX_CH || rate != 48000 || (family > 1 && family != 255) || (family == 0 && ch > 2)) {
        return ORBIS_AJM_RESULT_INVALID_PARAM | ORBIS_AJM_RESULT_FATAL;
    }
    if (ch > (inst->channels ? inst->channels : 2)) return ORBIS_AJM_RESULT_TOO_MANY_CHANS | ORBIS_AJM_RESULT_FATAL;
    if (!ajm_opus_lib_load()) return ORBIS_AJM_RESULT_CODEC_ERROR | ORBIS_AJM_RESULT_FATAL;
    inst->opus_ch = ch;
    inst->opus_family = family;
    inst->opus_layout_pending = family == 255 && ch > 1;
    if (!inst->opus_layout_pending && !ajm_opus_open(inst, 0, 0)) {
        return ORBIS_AJM_RESULT_CODEC_ERROR | ORBIS_AJM_RESULT_FATAL;
    }
    inst->is_initialized = true;
    return 0;
}

// Reset (control RESET): decoder state back to fresh, layout kept.
static void ajm_opus_reset(AjmInstance *inst) {
    inst->opus_frames_last = 0;
    memset(inst->opus_softclip_mem, 0, sizeof(inst->opus_softclip_mem));
    if (inst->opus_dec) ajm_opus_open(inst, inst->opus_streams, inst->opus_coupled);
}

static void ajm_opus_store(const float *src, size_t count, uint8_t *dst, OrbisAjmFormatEncoding fmt) {
    for (size_t i = 0; i < count; i++) {
        float v = src[i];
        if (v > 1.0f) v = 1.0f;
        if (v < -1.0f) v = -1.0f;
        if (fmt == AJM_FORMAT_FLOAT) {
            ((float *)dst)[i] = v;
        } else if (fmt == AJM_FORMAT_S32) {
            ((int32_t *)dst)[i] = (int32_t)lrintf(v * 2147483520.0f);
        } else { // libopus FLOAT2INT16: x * 32768, saturated to the int16 range
            const float x = v * 32768.0f;
            ((int16_t *)dst)[i] = (int16_t)lrintf(x > 32767.0f ? 32767.0f : x);
        }
    }
}

static int32_t opus_decode_run(AjmInstance *inst, uint8_t **pin, size_t *prem, AjmOut *out, uint32_t run_flags,
                               bool has_mframe, uint32_t *frames_out, int32_t *internal_result) {
    int32_t result = 0;
    uint32_t frames = 0;
    *frames_out = 0;
    if (!inst->is_initialized || (!inst->opus_dec && !inst->opus_layout_pending)) {
        return ORBIS_AJM_RESULT_NOT_INITIALIZED;
    }
    const uint32_t ch = inst->opus_ch;
    const size_t ss = ajm_sample_size(inst->format);
    if (!inst->opus_f) {
        inst->opus_f = (float *)malloc(sizeof(float) * AJM_OPUS_MAX_SAMPLES * AJM_OPUS_MAX_CH);
        if (!inst->opus_f) return ORBIS_AJM_RESULT_FATAL;
    }
    if (!ajm_ensure_pcm(inst, (size_t)AJM_OPUS_MAX_SAMPLES * ch * 4)) return ORBIS_AJM_RESULT_FATAL;

    while (*prem > 0 && !ajm_gapless_end(inst)) { // input used up exactly = no flag
        if (*prem < 2) {
            result |= ORBIS_AJM_RESULT_PARTIAL_INPUT;
            break;
        }
        const size_t psize = (size_t)(*pin)[0] | ((size_t)(*pin)[1] << 8);
        if (psize > *prem - 2) {
            result |= ORBIS_AJM_RESULT_PARTIAL_INPUT;
            break;
        }
        const uint8_t *pk = *pin + 2;
        if (psize == 0 || ((pk[0] & 3) == 3 && psize < 2)) {
            result |= ORBIS_AJM_RESULT_CODEC_ERROR | ORBIS_AJM_RESULT_INVALID_DATA;
            *internal_result = AJM_OPUS_INTERNAL_INVALID_PACKET;
            break;
        }
        uint32_t nfr, fs;
        ajm_opus_packet_layout(pk, psize, &nfr, &fs);
        const uint32_t samples = nfr * fs;
        if (nfr == 0 || nfr > 6 || fs > 960) {
            result |= ORBIS_AJM_RESULT_CODEC_ERROR | ORBIS_AJM_RESULT_INVALID_DATA;
            *internal_result = AJM_OPUS_INTERNAL_BAD_LAYOUT;
            break;
        }
        AjmGapless *g = &inst->gapless;
        uint32_t max_samples = g->init.total_samples != 0
                                   ? (g->current.total_samples < samples ? g->current.total_samples : samples)
                                   : samples;
        uint32_t skip = g->current.skip_samples < max_samples ? g->current.skip_samples : max_samples;
        const uint32_t write = max_samples - skip;
        if (ajm_out_remaining(out) < (size_t)write * ch * ss) {
            if (!has_mframe || frames == 0) result |= ORBIS_AJM_RESULT_NOT_ENOUGH_ROOM;
            break;
        }
        if (inst->opus_layout_pending) {
            int s, c;
            if (!ajm_opus_packet_streams(pk, psize, ch, &s, &c)) {
                result |= ORBIS_AJM_RESULT_CODEC_ERROR | ORBIS_AJM_RESULT_INVALID_DATA;
                *internal_result = AJM_OPUS_INTERNAL_INVALID_PACKET;
                break;
            }
            if (!ajm_opus_open(inst, s, c)) {
                result |= ORBIS_AJM_RESULT_CODEC_ERROR | ORBIS_AJM_RESULT_FATAL;
                break;
            }
            inst->opus_layout_pending = false;
        }
        const int got = g_ajm_opus_lib.decode_float(inst->opus_dec, pk, (int32_t)psize, inst->opus_f, (int)samples, 0);
        if (got != (int)samples) {
            result |= ORBIS_AJM_RESULT_CODEC_ERROR | ORBIS_AJM_RESULT_INVALID_DATA;
            *internal_result = AJM_OPUS_INTERNAL_INVALID_PACKET;
            break;
        }
        // S16: soft clip the whole packet (before gapless trimming and resampling), as the libopus
        // integer decoder does. The non-linearity is per channel, so the interleaved call with one
        // memory cell per output channel equals libopus' per-stream call for every mapping.
        if (inst->format == AJM_FORMAT_S16 && g_ajm_opus_lib.soft_clip) {
            g_ajm_opus_lib.soft_clip(inst->opus_f, (int)samples, (int)ch, inst->opus_softclip_mem);
        }
        ajm_opus_store(inst->opus_f + (size_t)skip * ch, (size_t)write * ch, inst->pcm_buffer, inst->format);
        ajm_out_write(out, inst->pcm_buffer, (size_t)write * ch * ss);
        g->current.skip_samples -= (uint16_t)skip;
        g->current.skipped_samples = (uint16_t)(g->current.skipped_samples + (samples - write));
        if (g->init.total_samples != 0) g->current.total_samples -= write;
        inst->total_samples += write;
        *pin += psize + 2;
        *prem -= psize + 2;
        frames += nfr;
        inst->opus_frames_last = nfr;
        if (!(run_flags & AJM_RUN_MULTIPLE_FRAMES)) break;
    }
    *frames_out = frames;
    return result;
}
