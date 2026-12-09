// Host test of [vp9host] (pkg/runtime/modules/libSceAnyPS5/nps5_vp9host.c): the four wrapped VP9 decoder-interface
// shims driven the way the guest's libvpx generic layer drives them (vpx_codec_dec_init_ver -> init, the control
// setters and vpx_codec_set_frame_buffer_functions writing into the private block, vpx_codec_decode -> decode,
// vpx_codec_get_frame -> get_frame, vpx_codec_destroy -> destroy), on synthetic VP9 clips encoded here with the host
// libvpx. Every decoded frame (return code, presence, format, size, strides, md5 of every plane) must equal a direct
// host libvpx decode of the same packets; plus the guest-visible layout (private block offsets of the libvpx 1.11
// build, vpx_image_t in the block, iterator untouched), the guest frame-buffer callbacks (a copy of the title's
// callbacks: a 16-entry list in guest memory), own buffers, error paths, and switch off = the guest bodies only.
// Built and run by tools/vp9host_unit.sh. No guest code runs, no game data.
#include "nps5_vp9host.c"

#include <CommonCrypto/CommonDigest.h>
#include <sys/mman.h>
#include <vpx/vp8cx.h>
#include <vpx/vp8dx.h>
#include <vpx/vpx_decoder.h>
#include <vpx/vpx_encoder.h>

// ---- the local ABI must be libvpx's ----
_Static_assert(VPX_DECODER_ABI_VERSION == VH_DECODER_ABI, "decoder ABI");
_Static_assert(sizeof(vpx_codec_ctx_t) == sizeof(VhHostCtx) &&
                   offsetof(vpx_codec_ctx_t, priv) == offsetof(VhHostCtx, priv) &&
                   offsetof(vpx_codec_ctx_t, init_flags) == VH_CTX_INIT_FLAGS &&
                   offsetof(vpx_codec_ctx_t, config) == VH_CTX_CONFIG && offsetof(vpx_codec_ctx_t, priv) == VH_CTX_PRIV,
               "vpx_codec_ctx_t");
_Static_assert(sizeof(vpx_image_t) == sizeof(VhHostImg) &&
                   offsetof(vpx_image_t, planes) == offsetof(VhHostImg, planes) &&
                   offsetof(vpx_image_t, stride) == offsetof(VhHostImg, stride) &&
                   offsetof(vpx_image_t, bps) == offsetof(VhHostImg, bps) &&
                   offsetof(vpx_image_t, user_priv) == offsetof(VhHostImg, user_priv) &&
                   offsetof(vpx_image_t, img_data) == offsetof(VhHostImg, img_data) &&
                   offsetof(vpx_image_t, self_allocd) == offsetof(VhHostImg, self_allocd) &&
                   offsetof(vpx_image_t, fb_priv) == offsetof(VhHostImg, fb_priv) &&
                   offsetof(vpx_image_t, d_w) == offsetof(VhHostImg, d_w) &&
                   offsetof(vpx_image_t, y_chroma_shift) == offsetof(VhHostImg, y_chroma_shift),
               "vpx_image_t");
_Static_assert(sizeof(vpx_codec_frame_buffer_t) == sizeof(VhHostFb) &&
                   sizeof(vpx_codec_stream_info_t) == sizeof(VhHostSi) &&
                   sizeof(vpx_codec_dec_cfg_t) == sizeof(VhHostCfg),
               "fb / si / cfg");
_Static_assert(VP9_SET_BYTE_ALIGNMENT == VH_CTRL_BYTE_ALIGNMENT &&
                   VP9_INVERT_TILE_DECODE_ORDER == VH_CTRL_INVERT_TILE_ORDER &&
                   VP9_SET_SKIP_LOOP_FILTER == VH_CTRL_SKIP_LOOP_FILTER &&
                   VP9_DECODE_SVC_SPATIAL_LAYER == VH_CTRL_SVC_SPATIAL_LAYER && VP9D_SET_ROW_MT == VH_CTRL_ROW_MT &&
                   VP9D_SET_LOOP_FILTER_OPT == VH_CTRL_LPF_OPT,
               "control ids");
_Static_assert(VPX_CODEC_MEM_ERROR == VH_CODEC_MEM_ERROR && VPX_CODEC_INCAPABLE == VH_CODEC_INCAPABLE &&
                   VPX_CODEC_INVALID_PARAM == VH_CODEC_INVALID_PARAM,
               "error codes");

static int fails, checks;
#define CHECK(c)                                                                                                       \
    do {                                                                                                               \
        checks++;                                                                                                      \
        if (!(c)) {                                                                                                    \
            printf("FAIL %s:%d %s\n", __FILE__, __LINE__, #c);                                                         \
            fails++;                                                                                                   \
        }                                                                                                              \
    } while (0)

// ---- guest arena (base mode: guest address = offset into it) ----
#define ARENA (1ULL << 30)
static GuestContext *C;
static pthread_t g_main;
#define H(g) ((uint8_t *)C->mem_base + (g))
static uint64_t bump = 0x200000;
typedef struct {
    uint64_t a, n;
    int live;
} Blk;
static Blk blk[8192];
static int nblk;
static uint64_t live_blocks(void) {
    uint64_t n = 0;
    for (int i = 0; i < nblk; i++)
        n += blk[i].live;
    return n;
}
static uint64_t galloc(uint64_t n, uint64_t align) {
    bump = (bump + align - 1) & ~(align - 1);
    const uint64_t r = bump;
    bump += (n + 63) & ~63ULL;
    if (bump > ARENA) {
        printf("FAIL arena exhausted\n");
        exit(1);
    }
    return r;
}
uint64_t nps5_libc_memalign(GuestContext *ctx, uint64_t align, uint64_t size) {
    CHECK(ctx == C);
    const uint64_t g = galloc(size ? size : 1, align < 16 ? 16 : align);
    memset(H(g), 0xA5, size); // dirty, so a missing clear shows
    if (nblk < 8192) blk[nblk++] = (Blk){g, size, 1};
    return g;
}
void nps5_libc_free(GuestContext *ctx, uint64_t p) {
    CHECK(ctx == C);
    if (!p) return;
    for (int i = 0; i < nblk; i++)
        if (blk[i].a == p) {
            CHECK(blk[i].live);
            blk[i].live = 0;
            return;
        }
    CHECK(!"free of a block nobody allocated");
}

// ---- the title's frame-buffer callbacks, as disassembled (guest 0x13e7ba0 / 0x13e7cc0): a list {u32 count; u64 entries}
// of 24-byte entries {data, size, u32 in_use}; get takes the first free entry, reallocates it (free + malloc + memset 0)
// when it is smaller than min_size, returns {data, size, priv = entry}; release clears in_use. ----
#define FAKE_GET 0x5000010ULL
#define FAKE_REL 0x5000020ULL
static uint64_t g_get_calls, g_rel_calls, g_bad_calls;
static int g_get_fail;
static uint64_t g_req_min, g_req_max; // frame-buffer sizes asked for in a run
static uint64_t game_get(uint64_t lst, uint64_t min_size, uint64_t fbg) {
    if (min_size < g_req_min) g_req_min = min_size;
    if (min_size > g_req_max) g_req_max = min_size;
    if (!lst || g_get_fail) return 0xffffffffu;
    const uint32_t count = *(uint32_t *)H(lst);
    const uint64_t ents = *(uint64_t *)H(lst + 8);
    uint32_t i = 0;
    while (i < count && *(uint32_t *)H(ents + 24 * i + 16))
        i++;
    if (i == count) return 0xffffffffu;
    const uint64_t e = ents + 24 * i;
    if (*(uint64_t *)H(e + 8) < min_size) {
        if (*(uint64_t *)H(e)) nps5_libc_free(C, *(uint64_t *)H(e));
        const uint64_t d = nps5_libc_memalign(C, 16, min_size);
        *(uint64_t *)H(e) = d;
        memset(H(d), 0, min_size);
        *(uint64_t *)H(e + 8) = min_size;
    }
    *(uint64_t *)H(fbg) = *(uint64_t *)H(e);
    *(uint64_t *)H(fbg + 8) = *(uint64_t *)H(e + 8);
    *(uint32_t *)H(e + 16) = 1;
    *(uint64_t *)H(fbg + 16) = e;
    return 0;
}
static uint64_t game_rel(uint64_t lst, uint64_t fbg) {
    (void)lst;
    const uint64_t e = *(uint64_t *)H(fbg + 16);
    if (e) *(uint32_t *)H(e + 16) = 0;
    return 0;
}
uint64_t nps5_libc_call_guest(GuestContext *ctx, uint64_t fn, uint64_t a0, uint64_t a1, uint64_t a2, uint64_t a3) {
    (void)a3;
    CHECK(ctx == C);
    if (!pthread_equal(pthread_self(), g_main)) g_bad_calls++; // guest code only ever runs on the guest's thread
    if (fn == FAKE_GET) {
        g_get_calls++;
        return game_get(a0, a1, a2);
    }
    if (fn == FAKE_REL) {
        g_rel_calls++;
        return game_rel(a0, a1);
    }
    g_bad_calls++;
    return 0;
}
static uint64_t game_list(void) {
    const uint64_t lst = galloc(16, 16), ents = galloc(16 * 24, 16);
    memset(H(ents), 0, 16 * 24);
    *(uint32_t *)H(lst) = 16;
    *(uint64_t *)H(lst + 8) = ents;
    return lst;
}
static int list_in_use(uint64_t lst) {
    int n = 0;
    for (uint32_t i = 0; i < *(uint32_t *)H(lst); i++)
        n += *(uint32_t *)H(*(uint64_t *)H(lst + 8) + 24 * i + 16) != 0;
    return n;
}

// ---- translation-side stand-ins: wrapped bodies and params ----
static int g_body[4];
static uint64_t g_body_args[4][5];
static void body_any(int i) {
    g_body[i]++;
    g_body_args[i][0] = C->rdi;
    g_body_args[i][1] = C->rsi;
    g_body_args[i][2] = C->rdx;
    g_body_args[i][3] = C->rcx;
    g_body_args[i][4] = C->r8;
    CHECK(*(uint64_t *)H(C->rsp) == 0 && (C->rsp & 15) == 8); // entered as after a CALL, null return slot
    C->rax = 0xB0D10 + (uint64_t)i;
}
static void body_init(GuestContext *c) {
    (void)c;
    body_any(0);
}
static void body_destroy(GuestContext *c) {
    (void)c;
    body_any(1);
}
static void body_decode(GuestContext *c) {
    (void)c;
    body_any(2);
}
static void body_get_frame(GuestContext *c) {
    (void)c;
    body_any(3);
}
void *nps5_repl_wrap_body(const char *shim, uint64_t *guest) {
    static const struct {
        const char *s;
        void (*f)(GuestContext *);
        uint64_t g;
    } t[] = {{"nps5_vp9host_init", body_init, 0x55f9640},
             {"nps5_vp9host_destroy", body_destroy, 0x55f96d0},
             {"nps5_vp9host_decode", body_decode, 0x55f9760},
             {"nps5_vp9host_get_frame", body_get_frame, 0x55f9c00}};
    for (int i = 0; i < 4; i++)
        if (!strcmp(shim, t[i].s)) {
            *guest = t[i].g;
            return (void *)t[i].f;
        }
    return NULL;
}
static uint64_t p_abi = 0x10b00, p_cfg = 0x30;
static int p_have = 1;
bool nps5_repl_param(const char *key, uint64_t *out) {
    if (!p_have) return false;
    if (!strcmp(key, "vp9host.libvpx")) {
        *out = p_abi;
        return true;
    }
    if (!strcmp(key, "vp9host.cfg_size")) {
        *out = p_cfg;
        return true;
    }
    return false;
}

// ---- the guest's generic layer, as the title's libvpx runs it ----
#define CALL(fn)                                                                                                       \
    do {                                                                                                               \
        const uint64_t rsp0 = C->rsp;                                                                                  \
        fn(C);                                                                                                         \
        CHECK(C->rsp == rsp0 + 8);                                                                                     \
        C->rsp = rsp0;                                                                                                 \
    } while (0)
static void regs0(void) { C->rdi = C->rsi = C->rdx = C->rcx = C->r8 = C->r9 = C->rax = 0; }
static uint64_t g_cfg48;
// vpx_codec_dec_init_ver(ctx, vp9 iface, cfg, 0x80000, 12) after its checks: zero the ctx, fill it, iface->init(ctx, NULL)
static int g_dec_init(uint64_t gctx) {
    memset(H(gctx), 0, 0x38);
    *(uint64_t *)H(gctx + 0x00) = 0x5d9898a + 0x400000; // name
    *(uint64_t *)H(gctx + 0x08) = 0x72a9180 + 0x400000; // iface
    *(uint64_t *)H(gctx + 0x20) = 0x80000; // init_flags
    *(uint64_t *)H(gctx + 0x28) = g_cfg48; // config.dec
    regs0();
    C->rdi = gctx;
    CALL(nps5_vp9host_init);
    return (int)(uint32_t)C->rax;
}
static uint64_t priv_of(uint64_t gctx) { return *(uint64_t *)H(gctx + 0x30); }
// ctrl setters (row_mt / lpf_opt: guest 0x51fa050 / 0x51fa090) and decoder_set_fb_fn (0x51f9d10) write the block
static void g_set_int(uint64_t priv, uint32_t off, uint32_t v) { *(uint32_t *)H(priv + off) = v; }
static int g_set_fb(uint64_t priv, uint64_t get, uint64_t rel, uint64_t cbp) {
    if (!get || !rel) return VH_CODEC_INVALID_PARAM;
    if (*(uint64_t *)H(priv + 0x118)) return VH_CODEC_ERROR;
    *(uint64_t *)H(priv + 0x200) = get;
    *(uint64_t *)H(priv + 0x208) = rel;
    *(uint64_t *)H(priv + 0x1f8) = cbp;
    return 0;
}
static int g_decode(uint64_t priv, uint64_t data, uint32_t n, uint64_t user_priv) {
    regs0();
    C->rdi = priv;
    C->rsi = data;
    C->rdx = n;
    C->rcx = user_priv;
    C->r8 = 0;
    CALL(nps5_vp9host_decode);
    return (int)(uint32_t)C->rax;
}
static uint64_t g_get_frame(uint64_t priv, uint64_t iter) {
    regs0();
    C->rdi = priv;
    C->rsi = iter;
    CALL(nps5_vp9host_get_frame);
    return C->rax;
}
static int g_destroy(uint64_t priv) {
    regs0();
    C->rdi = priv;
    CALL(nps5_vp9host_destroy);
    return (int)(uint32_t)C->rax;
}

// ---- synthetic clips ----
typedef struct {
    uint8_t *d;
    size_t n;
} Pkt;
typedef struct {
    Pkt p[256];
    int n;
} Clip;
static void clip_add(Clip *c, const void *d, size_t n) {
    c->p[c->n].d = malloc(n);
    memcpy(c->p[c->n].d, d, n);
    c->p[c->n].n = n;
    c->n++;
}
// packets that end in a VP9 superframe index (hidden alt-ref + shown frame in one packet)
static int superframes(const Clip *c) {
    int n = 0;
    for (int i = 0; i < c->n; i++) {
        const uint8_t m = c->p[i].d[c->p[i].n - 1];
        if ((m & 0xe0) == 0xc0) {
            const size_t sz = 2 + (size_t)(((m >> 3) & 3) + 1) * (size_t)((m & 7) + 1);
            n += c->p[i].n >= sz && c->p[i].d[c->p[i].n - sz] == m;
        }
    }
    return n;
}
static void clip_free(Clip *c) {
    for (int i = 0; i < c->n; i++)
        free(c->p[i].d);
    c->n = 0;
}
static uint32_t rng = 12345;
static int g_enc_cs = 0, g_enc_range = 0; // VP9E_SET_COLOR_SPACE / VP9E_SET_COLOR_RANGE of the next encode
static uint32_t rnd(void) {
    rng = rng * 1664525u + 1013904223u;
    return rng >> 8;
}
// profile 0: I420 8-bit, 1: I444 8-bit, 2: I420 10-bit. altref: two-pass good quality with lag + auto alt-ref, so the
// encoder packs hidden alt-ref frames with the next shown frame into superframes (one-pass encodes have none).
static int encode_pass(Clip *c, int w, int h, int frames, int profile, int kf_every, int tiles_log2, int altref,
                       int fill_seed, int pass, uint8_t *stats, size_t *stats_n) {
    vpx_codec_iface_t *cx = vpx_codec_vp9_cx();
    vpx_codec_enc_cfg_t cfg;
    if (vpx_codec_enc_config_default(cx, &cfg, 0)) return 0;
    const int hbd = profile == 2;
    cfg.g_w = (unsigned)w;
    cfg.g_h = (unsigned)h;
    cfg.g_timebase.num = 1;
    cfg.g_timebase.den = 30;
    cfg.rc_target_bitrate = (unsigned)((uint64_t)w * h * 30 / 1000 / 8 + 50);
    cfg.g_lag_in_frames = altref ? 25 : 0;
    cfg.kf_max_dist = cfg.kf_min_dist = (unsigned)kf_every;
    cfg.g_threads = 4;
    cfg.g_profile = (unsigned)profile;
    if (hbd) {
        cfg.g_bit_depth = VPX_BITS_10;
        cfg.g_input_bit_depth = 10;
    }
    if (altref) {
        cfg.g_pass = pass == 1 ? VPX_RC_FIRST_PASS : VPX_RC_LAST_PASS;
        if (pass == 2) {
            cfg.rc_twopass_stats_in.buf = stats;
            cfg.rc_twopass_stats_in.sz = *stats_n;
        }
    }
    vpx_codec_ctx_t e;
    if (vpx_codec_enc_init(&e, cx, &cfg, hbd ? VPX_CODEC_USE_HIGHBITDEPTH : 0)) return 0;
    vpx_codec_control(&e, VP8E_SET_CPUUSED, altref ? 5 : 8);
    vpx_codec_control(&e, VP9E_SET_TILE_COLUMNS, tiles_log2);
    vpx_codec_control(&e, VP8E_SET_ENABLEAUTOALTREF, altref ? 1 : 0);
    vpx_codec_control(&e, VP9E_SET_COLOR_SPACE, g_enc_cs);
    vpx_codec_control(&e, VP9E_SET_COLOR_RANGE, g_enc_range);
    const vpx_img_fmt_t fmt = profile == 1 ? VPX_IMG_FMT_I444 : hbd ? VPX_IMG_FMT_I42016 : VPX_IMG_FMT_I420;
    vpx_image_t *img = vpx_img_alloc(NULL, fmt, (unsigned)w, (unsigned)h, 16);
    rng = (uint32_t)fill_seed;
    for (int f = 0; f < frames + (int)cfg.g_lag_in_frames + 2; f++) {
        vpx_image_t *in = NULL;
        if (f < frames) {
            for (int p = 0; p < 3; p++) {
                const int pw = p ? (w + (int)img->x_chroma_shift) >> img->x_chroma_shift : w;
                const int ph = p ? (h + (int)img->y_chroma_shift) >> img->y_chroma_shift : h;
                for (int y = 0; y < ph; y++)
                    for (int x = 0; x < pw; x++) {
                        int v = (x * 3 + y * 2 + f * 7 * (p + 1) + ((x / 8 + y / 8 + f) & 1) * 40 + (int)(rnd() & 15)) &
                                255;
                        if (hbd)
                            ((uint16_t *)(img->planes[p] + y * img->stride[p]))[x] = (uint16_t)(v * 4 + (x & 3));
                        else
                            img->planes[p][y * img->stride[p] + x] = (uint8_t)v;
                    }
            }
            in = img;
        }
        if (vpx_codec_encode(&e, in, f, 1, 0, altref ? VPX_DL_GOOD_QUALITY : VPX_DL_REALTIME)) {
            vpx_img_free(img);
            vpx_codec_destroy(&e);
            return 0;
        }
        const vpx_codec_cx_pkt_t *pk;
        vpx_codec_iter_t it = NULL;
        while ((pk = vpx_codec_get_cx_data(&e, &it))) {
            if (pk->kind == VPX_CODEC_STATS_PKT && pass == 1 && *stats_n + pk->data.twopass_stats.sz <= (1u << 20)) {
                memcpy(stats + *stats_n, pk->data.twopass_stats.buf, pk->data.twopass_stats.sz);
                *stats_n += pk->data.twopass_stats.sz;
            }
            if (pk->kind == VPX_CODEC_CX_FRAME_PKT && pass != 1 && c->n < 256)
                clip_add(c, pk->data.frame.buf, pk->data.frame.sz);
        }
    }
    vpx_img_free(img);
    vpx_codec_destroy(&e);
    return pass == 1 || c->n > 0;
}
static int encode(Clip *c, int w, int h, int frames, int profile, int kf_every, int tiles_log2, int altref,
                  int fill_seed) {
    static uint8_t stats[1 << 20];
    size_t n = 0;
    if (altref && !encode_pass(c, w, h, frames, profile, kf_every, tiles_log2, 1, fill_seed, 1, stats, &n)) return 0;
    return encode_pass(c, w, h, frames, profile, kf_every, tiles_log2, altref, fill_seed, altref ? 2 : 0, stats, &n);
}

// ---- per-packet signature of a decode: every vpx_image_t field the guest could read (pointers as offsets from
// img_data) and the md5 of every visible plane ----
typedef struct {
    int fmt, cs, range;
    unsigned w, h, bit_depth, d_w, d_h, r_w, r_h, xs, ys;
    int stride[4], bps;
    const uint8_t *planes[4], *img_data;
} View;
typedef struct {
    int rc, has;
    View v; // planes / img_data cleared after use
    int64_t off[4];
    uint8_t md5[4][16];
} Sig;
static void sig_img(Sig *s, const View *v) {
    s->has = 1;
    s->v = *v;
    const int bps = (v->fmt & 0x800) ? 2 : 1;
    for (int p = 0; p < 4; p++) {
        memset(s->md5[p], 0, 16);
        s->off[p] = v->planes[p] ? (int64_t)(v->planes[p] - v->img_data) : -1;
        if (!v->planes[p]) continue;
        const unsigned pw = (p == 1 || p == 2) ? (v->d_w + v->xs) >> v->xs : v->d_w,
                       ph = (p == 1 || p == 2) ? (v->d_h + v->ys) >> v->ys : v->d_h;
        CC_MD5_CTX m;
        CC_MD5_Init(&m);
        for (unsigned y = 0; y < ph; y++)
            CC_MD5_Update(&m, v->planes[p] + (size_t)y * (size_t)v->stride[p], pw * (unsigned)bps);
        CC_MD5_Final(s->md5[p], &m);
    }
    memset(s->v.planes, 0, sizeof s->v.planes);
    s->v.img_data = NULL;
}
static int sig_eq(const Sig *a, const Sig *b) {
    if (a->rc != b->rc || a->has != b->has) return 0;
    if (!a->has) return 1;
    return !memcmp(&a->v, &b->v, sizeof a->v) && !memcmp(a->off, b->off, sizeof a->off) &&
           !memcmp(a->md5, b->md5, sizeof a->md5);
}
#define VIEW(im, P, D)                                                                                                 \
    (View) {                                                                                                           \
        (im)->fmt, (im)->cs, (im)->range, (im)->w, (im)->h, (im)->bit_depth, (im)->d_w, (im)->d_h, (im)->r_w,          \
            (im)->r_h, (im)->x_chroma_shift, (im)->y_chroma_shift,                                                     \
            {(im)->stride[0], (im)->stride[1], (im)->stride[2], (im)->stride[3]}, (im)->bps, {P[0], P[1], P[2], P[3]}, \
            D                                                                                                          \
    }
// The guest's libvpx 1.11 yuvconfig2image (disassembled in the title: w = y_stride, h = (y_height + 0x147) & ~7 with
// y_height the height aligned to 8); host libvpx 1.17 reports the aligned width and height there instead. The reference
// is put in 1.11 terms; every other field is compared as the host libvpx gives it.
static void view_111(View *v) {
    v->w = (unsigned)v->stride[0] / ((v->fmt & 0x800) ? 2u : 1u);
    v->h = (((v->d_h + 7) & ~7u) + 0x147) & ~7u;
}
// direct host libvpx, internal frame buffers
static void ref_decode(const Clip *c, Sig *out, unsigned threads, int row_mt) {
    vpx_codec_ctx_t d;
    vpx_codec_dec_cfg_t cfg = {threads, 0, 0};
    CHECK(vpx_codec_dec_init(&d, vpx_codec_vp9_dx(), &cfg, 0) == 0);
    vpx_codec_control(&d, VP9D_SET_ROW_MT, row_mt);
    vpx_codec_control(&d, VP9D_SET_LOOP_FILTER_OPT, 1);
    for (int i = 0; i < c->n; i++) {
        memset(&out[i], 0, sizeof out[i]);
        out[i].rc = vpx_codec_decode(&d, c->p[i].d, (unsigned)c->p[i].n, NULL, 0);
        vpx_codec_iter_t it = NULL;
        vpx_image_t *im = vpx_codec_get_frame(&d, &it);
        if (im) {
            View v = VIEW(im, im->planes, im->img_data);
            view_111(&v);
            sig_img(&out[i], &v);
        }
    }
    vpx_codec_destroy(&d);
}

// one stream through the shims; checks the guest-visible invariants on the way
typedef struct {
    int game_fb;
    uint64_t lst;
    int frames;
    int fb_inside;
    int iter_ok;
    int img_at_block;
    int fbpriv_ok;
    int backend;
    uint64_t req_min, req_max;
    int max_in_use;
} Run;
static void shim_decode(const Clip *c, Sig *out, Run *r) {
    const uint64_t gctx = galloc(0x38, 16), iter = galloc(8, 8);
    CHECK(g_dec_init(gctx) == 0);
    const uint64_t priv = priv_of(gctx);
    CHECK(priv != 0);
    g_set_int(priv, 0x218, 1); // VP9D_SET_ROW_MT 1
    g_set_int(priv, 0x21c, 1); // VP9D_SET_LOOP_FILTER_OPT 1
    if (r->game_fb) {
        r->lst = game_list();
        CHECK(g_set_fb(priv, FAKE_GET, FAKE_REL, r->lst) == 0);
    }
    r->iter_ok = r->img_at_block = r->fb_inside = r->fbpriv_ok = 1;
    g_req_min = UINT64_MAX;
    g_req_max = 0;
    for (int i = 0; i < c->n; i++) {
        const uint64_t gd = galloc(c->p[i].n, 16);
        memcpy(H(gd), c->p[i].d, c->p[i].n);
        memset(&out[i], 0, sizeof out[i]);
        out[i].rc = g_decode(priv, gd, (uint32_t)c->p[i].n, 0x1234 + (uint64_t)i);
        if (r->game_fb && list_in_use(r->lst) > r->max_in_use) r->max_in_use = list_in_use(r->lst);
        // the title's loop: iter = 0; do img = get_frame(ctx, &iter); while (iter != 0)
        *(uint64_t *)H(iter) = 0;
        const uint64_t gi = g_get_frame(priv, iter);
        if (*(uint64_t *)H(iter) != 0) r->iter_ok = 0;
        if (!gi) continue;
        if (gi != priv + 0x148) r->img_at_block = 0;
        r->frames++;
        const VhGuestImg *im = (const VhGuestImg *)H(gi);
        const uint8_t *planes[4];
        for (int p = 0; p < 4; p++)
            planes[p] = im->planes[p] ? H(im->planes[p]) : NULL;
        const View v = VIEW(im, planes, H(im->img_data));
        sig_img(&out[i], &v);
        if (im->user_priv != 0x1234 + (uint64_t)i) r->fbpriv_ok = 0;
        // the title copies stride * rows from every plane (rows = d_h, d_h/2): that range must be inside the frame buffer
        uint64_t lo = 0, hi = 0;
        if (r->game_fb) {
            const uint64_t e = im->fb_priv;
            if (!e || e < *(uint64_t *)H(r->lst + 8) || e >= *(uint64_t *)H(r->lst + 8) + 16 * 24) {
                r->fbpriv_ok = 0;
                continue;
            }
            lo = *(uint64_t *)H(e);
            hi = lo + *(uint64_t *)H(e + 8);
            if (!*(uint32_t *)H(e + 16)) r->fbpriv_ok = 0; // the buffer on display is in use
        } else {
            for (int k = 0; k < nblk; k++)
                if (blk[k].live && im->img_data >= blk[k].a && im->img_data < blk[k].a + blk[k].n) {
                    lo = blk[k].a;
                    hi = lo + blk[k].n;
                }
            if (im->fb_priv != 0) r->fbpriv_ok = 0;
        }
        for (int p = 0; p < 3; p++) {
            const uint64_t rows = p ? (im->d_h + im->y_chroma_shift) >> im->y_chroma_shift : im->d_h;
            if (im->planes[p] < lo || im->planes[p] + (uint64_t)im->stride[p] * rows > hi) r->fb_inside = 0;
        }
    }
    // a second get_frame after the last one gives nothing (one image per decode)
    CHECK(g_get_frame(priv, iter) == 0);
    r->backend = vh_find(priv) ? vh_find(priv)->backend : -1;
    r->req_min = g_req_min;
    r->req_max = g_req_max;
    CHECK(g_destroy(priv) == 0);
}

static int compare(const char *name, const Clip *c, Run *run, unsigned threads_cap) {
    static Sig ref[256], got[256];
    ref_decode(c, ref, threads_cap, 1);
    g_vh.threads_cap = threads_cap;
    shim_decode(c, got, run);
    int same = 1, nref = 0;
    for (int i = 0; i < c->n; i++) {
        nref += ref[i].has;
        if (!sig_eq(&ref[i], &got[i])) {
            if (same)
                printf("  %s: packet %d differs: rc %d/%d has %d/%d %ux%u/%ux%u stride %d/%d\n", name, i, ref[i].rc,
                       got[i].rc, ref[i].has, got[i].has, ref[i].v.d_w, ref[i].v.d_h, got[i].v.d_w, got[i].v.d_h,
                       ref[i].v.stride[0], got[i].v.stride[0]);
            same = 0;
        }
    }
    printf("  %-34s %3d packets, %3d frames, %s (threads %u)\n", name, c->n, nref, same ? "md5 equal" : "DIFFERENT",
           threads_cap);
    CHECK(same);
    CHECK(nref > 0 && run->frames == nref);
    CHECK(run->iter_ok);
    CHECK(run->img_at_block);
    CHECK(run->fb_inside);
    CHECK(run->fbpriv_ok);
    return same;
}

static void *other_thread_get(void *arg) {
    VhHostFb fb;
    return (void *)(intptr_t)vh_get_fb((VhDec *)arg, 4096, &fb);
}

// libvpx 1.11 VP9 decoder strides: border 32 (VP9_DEC_BORDER_IN_PIXELS), width aligned to 8, stride aligned to 32
static int stride_111(unsigned d_w, int hbd) { return (int)((((d_w + 7) & ~7u) + 2 * 32 + 31) & ~31u) * (hbd ? 2 : 1); }

// ---- 9. movie state (NPS5_MOVIE_STATE=1): bit 0 = >= 3 frames within 250 ms, bits 8..23 w, 24..39 h, 40..63 serial ----
static uint64_t g_fake_ns;
static uint64_t fake_now(void) { return g_fake_ns; }
#define MS 1000000ull
static int mv_active(uint64_t w) { return (int)(w & 1u); }
static unsigned mv_w(uint64_t w) { return (unsigned)((w >> 8) & 0xffffu); }
static unsigned mv_h(uint64_t w) { return (unsigned)((w >> 24) & 0xffffu); }
static unsigned mv_serial(uint64_t w) { return (unsigned)(w >> 40); }
static void movie_reset(void) { memset(g_mv.s, 0, sizeof g_mv.s); }
static void movie_state_tests(void) {
    printf("movie state (NPS5_MOVIE_STATE):\n");
    // switch parsing; off answers 0 and notes nothing
    unsetenv("NPS5_MOVIE_STATE");
    vh_movie_config();
    CHECK(!g_mv.on);
    setenv("NPS5_MOVIE_STATE", "2", 1);
    vh_movie_config();
    CHECK(!g_mv.on);
    setenv("NPS5_MOVIE_STATE", "1", 1);
    vh_movie_config();
    CHECK(g_mv.on);
    unsetenv("NPS5_MOVIE_STATE");
    pthread_once(&g_mv.once, vh_movie_config); // the one-time config has run (earlier shims): later calls see g_mv.on
    uint64_t (*real_now)(void) = vh_mv_now;
    vh_mv_now = fake_now;
    g_fake_ns = 1000 * MS;
    movie_reset();
    g_mv.on = 0;
    vh_movie_note(0x9000, 3840, 2160);
    vh_movie_note(0x9000, 3840, 2160);
    vh_movie_note(0x9000, 3840, 2160);
    CHECK(nps5_host_movie_state() == 0 && g_mv.s[0].priv == 0);
    g_mv.on = 1;
    // a probe: one frame, then destroy -> never active (20 of them, as the title opens them)
    for (int i = 0; i < 20; i++) {
        vh_movie_note(0x9000 + 0x100 * (uint64_t)i, 3840, 2160);
        CHECK(nps5_host_movie_state() == 0);
        vh_movie_forget(0x9000 + 0x100 * (uint64_t)i);
        g_fake_ns += 15 * MS;
    }
    // a movie at 30 fps: active from the third frame, serial = frames delivered
    uint64_t w = 0;
    for (int f = 1; f <= 5; f++) {
        vh_movie_note(0xa000, 3840, 2160);
        w = nps5_host_movie_state();
        CHECK(mv_active(w) == (f >= 3));
        g_fake_ns += 33 * MS;
    }
    CHECK(mv_w(w) == 3840 && mv_h(w) == 2160 && mv_serial(w) == 5);
    // frames stop: active until the third-newest frame is 250 ms old, then 0
    g_fake_ns += 100 * MS; // newest 133 ms ago, third newest 199 ms ago
    CHECK(mv_active(nps5_host_movie_state()));
    g_fake_ns += 60 * MS;
    CHECK(nps5_host_movie_state() == 0);
    // frames come again (slow, 10 fps): 3 frames in 200 ms qualify, a 300 ms gap does not
    vh_movie_note(0xa000, 3840, 2160);
    g_fake_ns += 100 * MS;
    vh_movie_note(0xa000, 3840, 2160);
    g_fake_ns += 100 * MS;
    vh_movie_note(0xa000, 3840, 2160);
    CHECK(mv_active(nps5_host_movie_state()) && mv_serial(nps5_host_movie_state()) == 8);
    g_fake_ns += 300 * MS;
    vh_movie_note(0xa000, 3840, 2160);
    CHECK(nps5_host_movie_state() == 0);
    // destroy clears at once
    vh_movie_note(0xa000, 3840, 2160);
    vh_movie_note(0xa000, 3840, 2160);
    CHECK(mv_active(nps5_host_movie_state()));
    vh_movie_forget(0xa000);
    CHECK(nps5_host_movie_state() == 0);
    // two playing decoders: the larger frame wins; equal size: the most recent frame
    for (int f = 0; f < 3; f++) {
        vh_movie_note(0xb000, 1920, 1080);
        vh_movie_note(0xc000, 3840, 2160);
        g_fake_ns += 10 * MS;
    }
    w = nps5_host_movie_state();
    CHECK(mv_active(w) && mv_w(w) == 3840 && mv_h(w) == 2160);
    for (int f = 0; f < 3; f++) {
        vh_movie_note(0xd000, 3840, 2160);
        g_fake_ns += 10 * MS;
    }
    w = nps5_host_movie_state();
    CHECK(mv_w(w) == 3840 && mv_serial(w) == 3); // 0xd000's frame is the newest
    vh_movie_forget(0xc000);
    vh_movie_forget(0xd000);
    w = nps5_host_movie_state();
    CHECK(mv_active(w) && mv_w(w) == 1920 && mv_h(w) == 1080);
    vh_movie_forget(0xb000);
    // a full table: the decoder whose last frame is oldest gives way, nothing breaks
    movie_reset();
    for (int i = 0; i < VH_MOVIE_SLOTS + 4; i++) {
        vh_movie_note(0x10000 + 0x100 * (uint64_t)i, 640, 360);
        g_fake_ns += MS;
    }
    int used = 0;
    for (int i = 0; i < VH_MOVIE_SLOTS; i++)
        used += g_mv.s[i].priv != 0;
    CHECK(used == VH_MOVIE_SLOTS && nps5_host_movie_state() == 0);
    // the serial wraps at 24 bits, the size fields clip at 16 bits (never spill into the next field)
    movie_reset();
    for (int f = 0; f < 3; f++)
        vh_movie_note(0xe000, 70000, 2160);
    g_mv.s[0].frames = 0x1000002;
    vh_movie_note(0xe000, 70000, 2160);
    w = nps5_host_movie_state();
    CHECK(mv_serial(w) == 3 && mv_w(w) == (70000u & 0xffffu) && mv_h(w) == 2160);
    movie_reset();
    vh_mv_now = real_now;

    // through the shims (real clock): a host decoder's frames make the stream active, destroy clears it; the guest's own
    // decoder (switch off) the same, from the image its get_frame returns
    Clip c = {0};
    CHECK(encode(&c, 64, 64, 6, 0, 30, 0, 0, 21));
    const uint64_t gctx = galloc(0x38, 16), iter = galloc(8, 8);
    CHECK(g_dec_init(gctx) == 0);
    const uint64_t priv = priv_of(gctx);
    int frames = 0;
    for (int i = 0; i < c.n; i++) {
        const uint64_t gd = galloc(c.p[i].n, 16);
        memcpy(H(gd), c.p[i].d, c.p[i].n);
        CHECK(g_decode(priv, gd, (uint32_t)c.p[i].n, 0) == 0);
        *(uint64_t *)H(iter) = 0;
        if (g_get_frame(priv, iter)) frames++;
    }
    w = nps5_host_movie_state();
    CHECK(frames >= 3 && mv_active(w) && mv_w(w) == 64 && mv_h(w) == 64 && mv_serial(w) == (unsigned)frames);
    CHECK(g_destroy(priv) == 0 && nps5_host_movie_state() == 0);
    clip_free(&c);
    g_vh.on = 0; // guest decoder: the body stub returns 0xB0D13 as the image
    VhGuestImg gi;
    memset(&gi, 0, sizeof gi);
    gi.d_w = 3840;
    gi.d_h = 2160;
    memcpy(H(0xB0D13), &gi, sizeof gi);
    for (int i = 0; i < 3; i++) {
        regs0();
        C->rdi = 0x779000;
        CALL(nps5_vp9host_get_frame);
        CHECK(C->rax == 0xB0D13);
    }
    w = nps5_host_movie_state();
    CHECK(mv_active(w) && mv_w(w) == 3840 && mv_h(w) == 2160 && mv_serial(w) == 3);
    regs0();
    C->rdi = 0x779000;
    CALL(nps5_vp9host_destroy);
    CHECK(nps5_host_movie_state() == 0);
    g_vh.on = 1;
    g_mv.on = 0;
}

int main(void) {
    g_main = pthread_self();
    void *arena = mmap(NULL, ARENA, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    if (arena == MAP_FAILED) {
        printf("FAIL no arena\n");
        return 1;
    }
    C = calloc(1, sizeof(GuestContext));
    C->mem_base = arena;
    C->mem_size = ARENA;
    C->rsp = 0x100000 - 8;
    g_cfg48 = galloc(48, 16);
    memset(H(g_cfg48), 0, 48);
    *(uint32_t *)H(g_cfg48) = 16; // threads, as the title asks; w = h = 0; then four allocator pointers
    for (int i = 0; i < 4; i++)
        *(uint64_t *)H(g_cfg48 + 16 + 8 * i) = 0x405490 + 0x10 * (uint64_t)i;

    // 1. layout of the private block (libvpx 1.11, dec_cfg 0x30): the offsets the title's code uses
    VhLayout L;
    CHECK(vh_layout_111(0x30, &L));
    CHECK(L.size == 0x220 && L.si == 0x108 && L.pbi == 0x118 && L.user_priv == 0x120 && L.decrypt_cb == 0x138 &&
          L.img == 0x148);
    CHECK(L.flushed == 0x1d4 && L.invert_tile == 0x1d8 && L.last_show == 0x1dc && L.byte_align == 0x1e0 &&
          L.skip_lf == 0x1e4);
    CHECK(L.need_resync == 0x1e8 && L.ext_priv == 0x1f8 && L.get_cb == 0x200 && L.release_cb == 0x208);
    CHECK(L.svc_decoding == 0x210 && L.svc_layer == 0x214 && L.row_mt == 0x218 && L.lpf_opt == 0x21c);
    CHECK(vh_layout_111(12, &L) && L.si == 0xe4 && L.pbi == 0xf8 && L.size == 0x200); // stock dec_cfg
    CHECK(!vh_layout_111(0, &L) && !vh_layout_111(13, &L) && !vh_layout_111(0x10000, &L));

    // 2. switch parsing
    unsetenv("NPS5_RY_VP9_HOST");
    vh_config();
    CHECK(!g_vh.on && g_vh.layout_ok);
    setenv("NPS5_RY_VP9_HOST", "0", 1);
    vh_config();
    CHECK(!g_vh.on);
    setenv("NPS5_RY_VP9_THREADS", "3", 1);
    setenv("NPS5_RY_VP9_OWNFB", "1", 1);
    setenv("NPS5_RY_VP9_STATS", "0", 1);
    setenv("NPS5_RY_VP9_HOST", "1", 1);
    vh_config();
    CHECK(g_vh.on && g_vh.threads_cap == 3 && g_vh.ownfb && !g_vh.stats);
    p_abi = 0x10a00;
    g_vh.layout_ok = 0;
    vh_config();
    CHECK(!g_vh.layout_ok); // another libvpx layout: refused
    p_abi = 0x10b00;
    p_have = 0;
    g_vh.layout_ok = 0;
    vh_config();
    CHECK(!g_vh.layout_ok);
    // from here on: the profile's setting only (NPS5_RY_VP9_HOST=1), as the title runs it
    unsetenv("NPS5_RY_VP9_THREADS");
    unsetenv("NPS5_RY_VP9_OWNFB");
    unsetenv("NPS5_RY_VP9_STATS");
    p_have = 1;
    g_vh.layout_ok = 0;
    g_vh.threads_cap = 4;
    g_vh.stats = 1;
    pthread_once(&g_vh.once, vh_config); // the shims' own one-time config: later calls see exactly this
    CHECK(vh_enabled() && !g_vh.ownfb && g_vh.threads_cap == 4 && g_vh.stats);

    // 3. switch off: every shim runs its guest body with the arguments untouched; nothing allocated by us
    {
        g_vh.on = 0;
        const uint64_t gctx = galloc(0x38, 16), live0 = live_blocks();
        memset(H(gctx), 0, 0x38);
        regs0();
        C->rdi = gctx;
        C->rsi = 0;
        CALL(nps5_vp9host_init);
        CHECK(g_body[0] == 1 && C->rax == 0xB0D10 && g_body_args[0][0] == gctx && priv_of(gctx) == 0);
        regs0();
        C->rdi = 0x777000;
        C->rsi = 0x1000;
        C->rdx = 99;
        C->rcx = 5;
        C->r8 = 6;
        CALL(nps5_vp9host_decode);
        CHECK(g_body[2] == 1 && C->rax == 0xB0D12 && g_body_args[2][0] == 0x777000 && g_body_args[2][1] == 0x1000 &&
              g_body_args[2][2] == 99 && g_body_args[2][3] == 5 && g_body_args[2][4] == 6);
        regs0();
        C->rdi = 0x777000;
        C->rsi = 0x2000;
        CALL(nps5_vp9host_get_frame);
        CHECK(g_body[3] == 1 && C->rax == 0xB0D13 && g_body_args[3][1] == 0x2000);
        regs0();
        C->rdi = 0x777000;
        CALL(nps5_vp9host_destroy);
        CHECK(g_body[1] == 1 && C->rax == 0xB0D11);
        CHECK(live_blocks() == live0 && g_vh.lib_state == 0); // libvpx not even loaded
        CHECK(!vh_gstat(0x777000, 0)); // no guest timing unless asked for
        // off + NPS5_RY_VP9_STATS=1: the guest decoder timed around its body (the A/B control); arguments still intact
        g_vh.guest_stats = 1;
        for (int i = 0; i < 3; i++) {
            regs0();
            C->rdi = 0x778000;
            C->rsi = 0x1000;
            C->rdx = 99;
            C->rcx = 5;
            C->r8 = 6;
            CALL(nps5_vp9host_decode);
            CHECK(C->rax == 0xB0D12 && g_body_args[2][0] == 0x778000 && g_body_args[2][2] == 99 &&
                  g_body_args[2][4] == 6);
        }
        CHECK(vh_gstat(0x778000, 0) && vh_gstat(0x778000, 0)->decodes == 3 && g_body[2] == 4);
        regs0();
        C->rdi = 0x778000;
        CALL(nps5_vp9host_destroy);
        CHECK(g_body[1] == 2 && C->rax == 0xB0D11 && !vh_gstat(0x778000, 0)); // summary printed, slot free
        g_vh.guest_stats = 0;
        g_vh.on = 1;
        // on, but a block the host path did not create (a decoder made by the guest): the guest bodies again
        regs0();
        C->rdi = 0x777000;
        CALL(nps5_vp9host_decode);
        CHECK(g_body[2] == 5);
        regs0();
        C->rdi = 0x777000;
        CALL(nps5_vp9host_get_frame);
        CHECK(g_body[3] == 2);
        regs0();
        C->rdi = 0x777000;
        CALL(nps5_vp9host_destroy);
        CHECK(g_body[1] == 3);
        // on, libvpx missing: init keeps the guest decoder
        g_vh.lib_state = -1;
        memset(H(gctx), 0, 0x38);
        regs0();
        C->rdi = gctx;
        CALL(nps5_vp9host_init);
        CHECK(g_body[0] == 2 && priv_of(gctx) == 0);
        g_vh.lib_state = 0;
    }

    // 4. init as the title calls it
    {
        const uint64_t gctx = galloc(0x38, 16), live0 = live_blocks();
        CHECK(g_dec_init(gctx) == 0 && g_body[0] == 2);
        CHECK(g_vh.lib_state == 1);
        const uint64_t priv = priv_of(gctx);
        CHECK(priv && (priv & 15) == 0 && live_blocks() == live0 + 1);
        CHECK(*(uint64_t *)H(priv + 8) == 0x80000); // base.init_flags
        CHECK(*(uint32_t *)H(priv + 0x108) == 16); // si.sz
        CHECK(*(uint64_t *)H(gctx + 0x28) == priv + 0xd8); // config.dec -> the block's copy
        CHECK(!memcmp(H(priv + 0xd8), H(g_cfg48), 48)); // all 48 bytes of the title's dec_cfg
        CHECK(*(uint64_t *)H(priv + 0x118) == 0 && *(uint64_t *)H(priv) == 0); // pbi, err_detail
        for (uint32_t o = 0x120; o < 0x220; o += 4)
            if (o != 0x1d4 && *(uint32_t *)H(priv + o)) {
                CHECK(!"block not zeroed");
                break;
            }
        // init again on an initialised ctx: nothing happens (the guest's decoder_init returns OK)
        regs0();
        C->rdi = gctx;
        CALL(nps5_vp9host_init);
        CHECK(C->rax == 0 && priv_of(gctx) == priv && live_blocks() == live0 + 1);
        // before any data: no frame, flush is a note
        const uint64_t iter = galloc(8, 8);
        *(uint64_t *)H(iter) = 0;
        CHECK(g_get_frame(priv, iter) == 0 && *(uint64_t *)H(iter) == 0);
        CHECK(g_decode(priv, 0, 0, 0) == 0 && *(uint32_t *)H(priv + 0x1d4) == 1);
        // a data range outside the guest window
        CHECK(g_decode(priv, ARENA - 8, 64, 0) == VH_CODEC_INVALID_PARAM);
        // a decryptor (VPXD_SET_DECRYPTOR writes decrypt_cb): refused, not decoded unencrypted
        *(uint64_t *)H(priv + 0x138) = 0x1234;
        const uint64_t gd = galloc(16, 16);
        memset(H(gd), 0x55, 16);
        CHECK(g_decode(priv, gd, 16, 0) == VH_CODEC_INCAPABLE);
        *(uint64_t *)H(priv + 0x138) = 0;
        CHECK(g_destroy(priv) == 0 && live_blocks() == live0);
    }

    Clip c = {0};
    int ok;
    // 5. decode equality, the title's way (guest frame-buffer callbacks)
    printf("decode equality (shim path vs direct host libvpx):\n");
    {
        Run r = {.game_fb = 1};
        ok = encode(&c, 64, 64, 30, 0, 10, 0, 0, 1);
        CHECK(ok);
        compare("64x64 I420, guest fb", &c, &r, 8);
        CHECK(g_get_calls > 0 && g_rel_calls == g_get_calls && list_in_use(r.lst) == 0 && g_bad_calls == 0);
        Run r1 = {.game_fb = 1};
        compare("64x64 I420, guest fb, 1 thread", &c, &r1, 1);
        Run r2 = {.game_fb = 0};
        const uint64_t live0 = live_blocks();
        compare("64x64 I420, own fb", &c, &r2, 4);
        CHECK(live_blocks() == live0); // own buffers and the block are freed at destroy
        clip_free(&c);
    }
    {
        Run r = {.game_fb = 1};
        ok = encode(&c, 65, 33, 24, 0, 8, 0, 0, 2);
        CHECK(ok);
        compare("65x33 odd size, guest fb", &c, &r, 8);
        clip_free(&c);
    }
    {
        Run r = {.game_fb = 1};
        ok = encode(&c, 640, 360, 20, 0, 30, 1, 1, 3);
        CHECK(ok); // 2 tile columns, alt-ref superframes (hidden frames)
        printf("  (640x360 clip: %d of %d packets are superframes)\n", superframes(&c), c.n);
        CHECK(superframes(&c) > 0);
        compare("640x360 2 tiles + alt-ref, guest fb", &c, &r, 8);
        clip_free(&c);
    }
    {
        // size change mid-stream: a keyframe at another size (frame buffers reallocated by the title's callback)
        Clip a = {0}, b = {0};
        ok = encode(&a, 64, 48, 8, 0, 30, 0, 0, 4) && encode(&b, 136, 72, 8, 0, 30, 0, 0, 5);
        CHECK(ok);
        for (int i = 0; i < b.n; i++)
            clip_add(&a, b.p[i].d, b.p[i].n);
        Run r = {.game_fb = 1};
        compare("64x48 -> 136x72 size change", &a, &r, 8);
        Run r2 = {.game_fb = 0};
        compare("64x48 -> 136x72 size change, own fb", &a, &r2, 8);
        clip_free(&a);
        clip_free(&b);
    }
    {
        Run r = {.game_fb = 1};
        ok = encode(&c, 96, 64, 12, 1, 6, 0, 0, 6);
        CHECK(ok);
        compare("96x64 I444 (profile 1)", &c, &r, 8);
        clip_free(&c);
    }
    if (vpx_codec_get_caps(vpx_codec_vp9_cx()) & VPX_CODEC_CAP_HIGHBITDEPTH) {
        Run r = {.game_fb = 1};
        ok = encode(&c, 80, 48, 12, 2, 6, 0, 0, 7);
        CHECK(ok);
        compare("80x48 I42016 10-bit (profile 2)", &c, &r, 8);
        clip_free(&c);
    } else {
        printf("  (host libvpx has no high bit depth: 10-bit case skipped)\n");
    }
    // strides are libvpx 1.11's (border 32): what the title's copy sizes are computed from
    {
        ok = encode(&c, 65, 33, 2, 0, 30, 0, 0, 8);
        CHECK(ok);
        static Sig s[256];
        Run r = {.game_fb = 1};
        shim_decode(&c, s, &r);
        CHECK(s[0].has && s[0].v.stride[0] == stride_111(65, 0) && s[0].v.stride[1] == stride_111(65, 0) / 2 &&
              s[0].v.stride[2] == s[0].v.stride[1]);
        // vpx_image_t.w / h as 1.11 sets them (the title divides d_w by w): 65x33 -> y_stride 160, (40 + 327) & ~7 = 360
        CHECK(s[0].v.w == 160 && s[0].v.h == 360 && s[0].v.r_w == 65 && s[0].v.r_h == 33 && s[0].v.stride[3] == 160 &&
              s[0].v.bps == 12);
        clip_free(&c);
    }

    // 6. error paths, compared with direct libvpx: garbage before the first keyframe, a truncated inter frame
    printf("error paths:\n");
    {
        ok = encode(&c, 64, 64, 20, 0, 10, 0, 0, 9);
        CHECK(ok);
        Clip e = {0};
        uint8_t junk[200];
        for (int i = 0; i < 200; i++)
            junk[i] = (uint8_t)rnd();
        clip_add(&e, junk, sizeof junk);
        for (int i = 0; i < c.n; i++) {
            if (i == 4)
                clip_add(&e, c.p[i].d, c.p[i].n / 2);
            else if (i == 12)
                clip_add(&e, junk, 37);
            else
                clip_add(&e, c.p[i].d, c.p[i].n);
        }
        static Sig ref[256], got[256];
        ref_decode(&e, ref, 8, 1);
        Run r = {.game_fb = 1};
        shim_decode(&e, got, &r);
        int same = 1, errs = 0;
        for (int i = 0; i < e.n; i++) {
            same &= sig_eq(&ref[i], &got[i]);
            errs += ref[i].rc != 0;
        }
        printf("  junk + truncated + junk: %d packets, %d errors in libvpx, shim %s\n", e.n, errs,
               same ? "identical" : "DIFFERENT");
        CHECK(same && errs >= 2 && got[0].rc != 0 && !got[0].has);
        CHECK(list_in_use(r.lst) == 0);
        clip_free(&e);
        // the title's frame-buffer callback refuses (pool exhausted): the decode fails with MEM_ERROR, as in libvpx
        const uint64_t gctx = galloc(0x38, 16), lst = game_list();
        CHECK(g_dec_init(gctx) == 0);
        const uint64_t priv = priv_of(gctx);
        CHECK(g_set_fb(priv, FAKE_GET, FAKE_REL, lst) == 0);
        const uint64_t gd = galloc(c.p[0].n, 16);
        memcpy(H(gd), c.p[0].d, c.p[0].n);
        g_get_fail = 1;
        CHECK(g_decode(priv, gd, (uint32_t)c.p[0].n, 0) == VH_CODEC_MEM_ERROR);
        g_get_fail = 0;
        CHECK(g_decode(priv, gd, (uint32_t)c.p[0].n, 0) == 0); // recovers on the next keyframe
        CHECK(g_get_frame(priv, galloc(8, 8)) == priv + 0x148);
        CHECK(g_destroy(priv) == 0 && list_in_use(lst) == 0);
        clip_free(&c);
    }
    // 8. VideoToolbox backend (NPS5_RY_VP9_HOST=vt): the same pictures and image fields as libvpx, frame buffers asked for
    // with libvpx's size, one guest buffer held; streams it does not take go to libvpx (same results)
    if (vh_vt_supported()) {
        printf("VideoToolbox backend (NPS5_RY_VP9_HOST=vt):\n");
        static const struct {
            const char *name;
            int w, h, n, prof, kf, tiles, alt, seed, cs, range, want;
        } V[] = {
            {"vt 64x64 I420", 64, 64, 30, 0, 10, 0, 0, 1, 0, 0, 2},
            {"vt 640x360 2 tiles + alt-ref", 640, 360, 20, 0, 30, 1, 1, 3, 0, 0, 2},
            {"vt 128x72 BT.709 full range", 128, 72, 12, 0, 6, 0, 0, 11, 2, 1, 2},
            {"vt 1280x720", 1280, 720, 8, 0, 30, 2, 0, 12, 1, 0, 2},
            {"vt 1920x898 (height not a multiple of 8)", 1920, 898, 6, 0, 30, 2, 0, 13, 1, 0, 2},
            {"vt 65x33 odd (refused -> libvpx)", 65, 33, 12, 0, 6, 0, 0, 2, 0, 0, 1},
            {"vt 96x64 I444 (-> libvpx)", 96, 64, 8, 1, 6, 0, 0, 6, 0, 0, 1},
        };
        for (unsigned t = 0; t < sizeof V / sizeof V[0]; t++) {
            g_enc_cs = V[t].cs;
            g_enc_range = V[t].range;
            ok = encode(&c, V[t].w, V[t].h, V[t].n, V[t].prof, V[t].kf, V[t].tiles, V[t].alt, V[t].seed);
            CHECK(ok);
            g_vh.vt = 0;
            Run rl = {.game_fb = 1};
            static Sig tmp[256];
            shim_decode(&c, tmp, &rl); // the libvpx path's frame-buffer requests
            g_vh.vt = 1;
            Run r = {.game_fb = 1};
            compare(V[t].name, &c, &r, 8);
            CHECK(r.backend == V[t].want);
            CHECK(r.req_min == rl.req_min && r.req_max == rl.req_max); // asked for exactly what libvpx asks for
            if (V[t].want == 2) CHECK(r.max_in_use == 1); // VideoToolbox keeps its references itself
            CHECK(list_in_use(r.lst) == 0);
            clip_free(&c);
        }
        g_enc_cs = g_enc_range = 0;
        // size change: a keyframe of another size makes a new session
        Clip a = {0}, b = {0};
        // (VideoToolbox refuses frames under 64 pixels in either direction: 64x48 and 65x33 go to libvpx, tested above)
        ok = encode(&a, 128, 72, 8, 0, 30, 0, 0, 4) && encode(&b, 256, 144, 8, 0, 30, 0, 0, 5);
        CHECK(ok);
        for (int i = 0; i < b.n; i++)
            clip_add(&a, b.p[i].d, b.p[i].n);
        Run r = {.game_fb = 1};
        compare("vt 128x72 -> 256x144 size change", &a, &r, 8);
        CHECK(r.backend == 2);
        Run ro = {.game_fb = 0};
        compare("vt 128x72 -> 256x144, own fb", &a, &ro, 8);
        clip_free(&a);
        clip_free(&b);
        // junk first (libvpx's answer: no keyframe yet), a truncated inter frame and junk later: no crash, an error for each,
        // the frames before the damage and the next keyframe's frame equal libvpx's
        ok = encode(&c, 64, 64, 20, 0, 10, 0, 0, 9);
        CHECK(ok);
        Clip e = {0};
        uint8_t junk[200];
        for (int i = 0; i < 200; i++)
            junk[i] = (uint8_t)rnd();
        clip_add(&e, junk, sizeof junk);
        for (int i = 0; i < c.n; i++) {
            if (i == 4)
                clip_add(&e, c.p[i].d, c.p[i].n / 2);
            else if (i == 12)
                clip_add(&e, junk, 37);
            else
                clip_add(&e, c.p[i].d, c.p[i].n);
        }
        static Sig ref[256], got[256];
        ref_decode(&e, ref, 8, 1);
        Run rj = {.game_fb = 1};
        shim_decode(&e, got, &rj);
        // libvpx's frame for the keyframe after the damage carries history (it differs from a clean decode that starts at that
        // keyframe); VideoToolbox (a fresh session there) gives the clean picture. So: every return code and every "frame or
        // no frame" as libvpx, the frames before the damage equal, the frames from the keyframe on equal to a clean decode.
        Clip t = {0};
        for (int i = 11; i < e.n; i++)
            clip_add(&t, e.p[i].d, e.p[i].n);
        static Sig clean[256];
        ref_decode(&t, clean, 8, 1);
        int codes = 1, before = 1, after = 1;
        for (int i = 0; i < e.n; i++)
            codes &= ref[i].rc == got[i].rc && ref[i].has == got[i].has;
        for (int i = 0; i <= 4; i++)
            before &= sig_eq(&ref[i], &got[i]);
        for (int i = 11; i < e.n; i++)
            after &= !got[i].has || (sig_eq(&clean[i - 11], &got[i]) && clean[i - 11].has);
        printf("  vt junk + truncated + junk: return codes and frame presence %s, frames before the damage %s, from "
               "the next keyframe "
               "%s a clean decode (libvpx's own: %s)\n",
               codes ? "as libvpx" : "DIFFERENT", before ? "equal" : "DIFFERENT", after ? "equal to" : "DIFFERENT from",
               sig_eq(&clean[0], &ref[11]) ? "equal" : "history-dependent");
        CHECK(codes && before && after && got[11].has && rj.backend == 2 && list_in_use(rj.lst) == 0);
        clip_free(&t);
        clip_free(&e);
        clip_free(&c);
        g_vh.vt = 0;
    } else {
        printf("VideoToolbox: no hardware VP9 decoder on this Mac: vt cases skipped\n");
    }
    // 7. a frame-buffer request from a thread other than the guest's decoding thread is refused (no guest call)
    {
        static VhDec d;
        memset(&d, 0, sizeof d);
        d.cur = C;
        d.cur_thread = g_main;
        d.gpriv = galloc(0x240, 16);
        memset(H(d.gpriv), 0, 0x240);
        const uint64_t calls = g_get_calls;
        pthread_t t;
        CHECK(pthread_create(&t, NULL, other_thread_get, &d) == 0);
        void *res = NULL;
        pthread_join(t, &res);
        CHECK((intptr_t)res == -1 && g_get_calls == calls && d.warned_thread == 1);
        VhHostFb fb = {0};
        CHECK(vh_get_fb(&d, 4096, &fb) == 0 && fb.data &&
              fb.size == 4096); // on the thread: own buffer (no callbacks set)
        CHECK(!memcmp(fb.data, (uint8_t[64]){0}, 64)); // zeroed like libvpx's own buffers
        CHECK(vh_release_fb(&d, &fb) == 0 &&
              vh_release_fb(&d, &fb) == -1); // a second release of the same buffer is refused
        VhHostFb again = {0};
        CHECK(vh_get_fb(&d, 1024, &again) == 0 && again.data == fb.data); // cached buffer reused
        vh_release_fb(&d, &again);
        for (int i = 0; i < VH_MAX_FB; i++)
            if (d.fb[i].gdata) nps5_libc_free(C, d.fb[i].gdata);
    }
    // 9. movie state for the GPU back end (NPS5_MOVIE_STATE, nps5_host_movie_state): the word over scripted sequences
    movie_state_tests();
    printf("vp9host_unit: %d checks, %d failures\n", checks, fails);
    return fails ? 1 : 0;
}
