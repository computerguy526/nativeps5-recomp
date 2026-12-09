// SPDX-License-Identifier: GPL-2.0-or-later
//
// [vp9host] Host VP9 decoding for a title that links libvpx's VP9 decoder statically (the guest decodes its WebM
// movies on the CPU in translated code; at 4K that is far below real time).
//
// Bound by a -hle-replace table ("wrap": true, docs/m3/function-hle.md section 7) on four functions of the guest's VP9
// decoder interface (libvpx vp9/vp9_dx_iface.c: the functions vpx_codec_vp9_dx_algo points at):
//   nps5_vp9host_init       decoder_init(vpx_codec_ctx_t *ctx, vpx_codec_priv_enc_mr_cfg_t *)
//   nps5_vp9host_destroy    decoder_destroy(vpx_codec_alg_priv_t *)
//   nps5_vp9host_decode     decoder_decode(vpx_codec_alg_priv_t *, const uint8_t *data, unsigned data_sz, void *user_priv, long deadline)
//   nps5_vp9host_get_frame  decoder_get_frame(vpx_codec_alg_priv_t *, vpx_codec_iter_t *iter)
// The guest's generic layer (vpx_codec_dec_init_ver / _decode / _get_frame / _destroy / _control_ /
// _set_frame_buffer_functions) and the decoder's other interface functions (peek_si, get_si, set_fb_fn, the control
// setters) stay translated guest code: they only touch the decoder's private block, which this file allocates in guest
// memory with exactly the layout of the guest's libvpx (1.11: vpx_codec_alg_priv, its dec_cfg size is a table param), so
// a control such as VP9D_SET_ROW_MT or a vpx_codec_set_frame_buffer_functions call lands where the guest code would put
// it and is read from there. The block's VP9Decoder pointer (pbi) stays NULL, so a guest getter that would read decoder
// internals answers "not initialised" instead of reading host memory.
//
// Decoding runs in the host libvpx (BSD-3-Clause, NEON), loaded with dlopen on first use only when the switch is on:
//   NPS5_RY_VP9_HOST=1       on (default off: every shim runs the translated guest function, nothing else changes)
//   NPS5_RY_VP9_HOST=vt      on, decoding in the VideoToolbox hardware VP9 decoder (nps5_vp9host_vt.c) for 8-bit 4:2:0
//                            streams it accepts; every other stream (and any stream whose first keyframe it refuses)
//                            uses the host libvpx. Pictures are bit-identical to libvpx (VP9 decoding is exact); each
//                            shown frame is copied into a guest frame buffer laid out exactly as libvpx lays one out
//                            (same size request, plane offsets, strides, image fields); VideoToolbox keeps its own
//                            reference frames, so one guest buffer is held per decoder (the shown one) instead of
//                            libvpx's references. Corrupt data answers VPX_CODEC_CORRUPT_FRAME.
//   NPS5_RY_VP9_THREADS=n    host libvpx threads (default 4: 4K at 3.6 ms/frame on an M4 Pro, 8 threads save 1 ms for 1.7 ms
//                            more CPU; never more than the guest's dec_cfg.threads, at least 1)
//   NPS5_RY_VP9_OWNFB=1      ignore the guest's frame-buffer callbacks and decode into buffers of our own (diagnostic)
//   NPS5_RY_VP9_STATS=0      no periodic "[vp9host] dec" lines (default: one line per 300 frames and one at destroy)
//   NPS5_RY_VP9_STATS=1      with the switch off: the same lines for the guest's own decoder ("[vp9host] guest dec": the
//                            wrapped decoder_decode timed around the translated body), the A/B control. Without it the
//                            off path is the body call only.
//   NPS5_LIBVPX=path         libvpx to load (default: libvpx.12.dylib, then the Homebrew paths)
//   NPS5_MOVIE_STATE=1       export which stream plays as a movie (nps5_host_movie_state, below) for the GPU back end
//                            (Kyty KYTY_MOVIE_LEAN); default off: the function answers 0 and nothing is noted. Works with
//                            every NPS5_RY_VP9_HOST mode (the guest's own decoder too).
// Output is what the guest's libvpx would give: get_frame returns the vpx_image_t inside the private block (offset of
// `img`), planes/strides as libvpx computes them (same border/alignment rules), frame memory in guest memory. When the
// guest registered frame-buffer callbacks (vpx_codec_set_frame_buffer_functions), libvpx's requests for frame memory are
// forwarded to them (guest calls on the decoding thread), so the planes point into the buffers the game handed out, as
// with the guest decoder; otherwise frame buffers come from the guest heap (nps5_libc_memalign), zeroed like libvpx's
// internal ones. vpx_codec_get_frame's iterator is never written (the guest's VP9 decoder ignores it too).
//
// Table params (profiles/funcrepl/<title>-vp9.json): vp9host.libvpx = 0x10b00 (the private-block layout of libvpx 1.11),
// vp9host.cfg_size = sizeof(vpx_codec_dec_cfg_t) in the guest build. A missing or unknown layout keeps the guest path.
#include "nps5_funcrepl.h"
#include "nps5_libc.h"
#include "nps5_thunk.h"
#include "nps5_vp9host_vt.h"
#include "recomp_runtime.h"

#include <dlfcn.h>
#if defined(__ARM_NEON)
#include <arm_neon.h>
#endif
#include <pthread.h>
#include <stdatomic.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

// ---- libvpx ABI (VPX_DECODER_ABI_VERSION 12: libvpx 1.8 .. 1.17; identical for the x86-64 guest and the arm64 host) ----
#define VH_DECODER_ABI 12
#define VH_CODEC_OK 0
#define VH_CODEC_ERROR 1
#define VH_CODEC_MEM_ERROR 2
#define VH_CODEC_INCAPABLE 4
#define VH_CODEC_UNSUP_BITSTREAM 5
#define VH_CODEC_CORRUPT_FRAME 7
#define VH_CODEC_INVALID_PARAM 8
#define VH_CTRL_BYTE_ALIGNMENT 263
#define VH_CTRL_INVERT_TILE_ORDER 264
#define VH_CTRL_SKIP_LOOP_FILTER 265
#define VH_CTRL_SVC_SPATIAL_LAYER 266
#define VH_CTRL_ROW_MT 268
#define VH_CTRL_LPF_OPT 269

typedef struct VhHostCtx { // vpx_codec_ctx_t
    const char *name;
    const void *iface;
    int err;
    const char *err_detail;
    long init_flags;
    const void *config;
    void *priv;
} VhHostCtx;
typedef struct VhHostCfg {
    unsigned threads, w, h;
} VhHostCfg; // vpx_codec_dec_cfg_t (host libvpx: stock)
typedef struct VhHostSi {
    unsigned sz, w, h, is_kf;
} VhHostSi; // vpx_codec_stream_info_t
typedef struct VhHostFb {
    uint8_t *data;
    size_t size;
    void *priv;
} VhHostFb; // vpx_codec_frame_buffer_t
typedef struct VhHostImg { // vpx_image_t
    int fmt, cs, range;
    unsigned w, h, bit_depth, d_w, d_h, r_w, r_h, x_chroma_shift, y_chroma_shift;
    uint8_t *planes[4];
    int stride[4];
    int bps;
    void *user_priv;
    uint8_t *img_data;
    int img_data_owner, self_allocd;
    void *fb_priv;
} VhHostImg;
// The same image as the guest sees it: pointers are guest addresses.
typedef struct VhGuestImg {
    int32_t fmt, cs, range;
    uint32_t w, h, bit_depth, d_w, d_h, r_w, r_h, x_chroma_shift, y_chroma_shift;
    uint64_t planes[4];
    int32_t stride[4];
    int32_t bps;
    uint64_t user_priv;
    uint64_t img_data;
    int32_t img_data_owner, self_allocd;
    uint64_t fb_priv;
} VhGuestImg;
typedef struct VhGuestFb {
    uint64_t data, size, priv;
} VhGuestFb;
_Static_assert(sizeof(VhHostCtx) == 56 && offsetof(VhHostCtx, priv) == 48, "vpx_codec_ctx_t");
_Static_assert(sizeof(VhHostImg) == 136 && offsetof(VhHostImg, planes) == 48 && offsetof(VhHostImg, stride) == 80 &&
                   offsetof(VhHostImg, user_priv) == 104 && offsetof(VhHostImg, fb_priv) == 128,
               "vpx_image_t");
_Static_assert(sizeof(VhGuestImg) == sizeof(VhHostImg) &&
                   offsetof(VhGuestImg, fb_priv) == offsetof(VhHostImg, fb_priv) &&
                   offsetof(VhGuestImg, img_data) == offsetof(VhHostImg, img_data),
               "guest vpx_image_t");
typedef int (*VhGetFbFn)(void *, size_t, VhHostFb *);
typedef int (*VhRelFbFn)(void *, VhHostFb *);

typedef struct VhLib {
    const void *(*vp9_dx)(void);
    int (*init)(VhHostCtx *, const void *, const VhHostCfg *, long, int);
    int (*decode)(VhHostCtx *, const uint8_t *, unsigned int, void *, long);
    VhHostImg *(*get_frame)(VhHostCtx *, const void **);
    int (*destroy)(VhHostCtx *);
    int (*control)(VhHostCtx *, int, ...);
    int (*set_fb)(VhHostCtx *, VhGetFbFn, VhRelFbFn, void *);
    int (*get_si)(VhHostCtx *, VhHostSi *);
    const char *(*version)(void);
    const char *(*detail)(const VhHostCtx *);
} VhLib;

// ---- guest vpx_codec_ctx_t (public ABI) and the libvpx 1.11 private block (vpx_codec_alg_priv) ----
#define VH_CTX_INIT_FLAGS 0x20
#define VH_CTX_CONFIG 0x28
#define VH_CTX_PRIV 0x30
#define VH_PRIV_BASE_FLAGS 0x08 // vpx_codec_priv_t.init_flags (err_detail is at 0)
#define VH_PRIV_CFG 0xd8 // after vpx_codec_priv_t

typedef struct VhLayout { // offsets in the guest's private block
    uint32_t cfg_size, si, pbi, user_priv, decrypt_cb, img, flushed, invert_tile, last_show, byte_align, skip_lf,
        need_resync, ext_priv, get_cb, release_cb, svc_decoding, svc_layer, row_mt, lpf_opt, size;
} VhLayout;

// libvpx 1.11 vp9_dx_iface.h, members after `cfg`: si (16), pbi, user_priv, postproc_cfg_set, postproc_cfg (12),
// decrypt_cb, decrypt_state, img (136), img_avail, flushed, invert_tile_order, last_show_frame, byte_alignment,
// skip_loop_filter, need_resync, buffer_pool, ext_priv, get_ext_fb_cb, release_ext_fb_cb, svc_decoding,
// svc_spatial_layer, row_mt, lpf_opt. Returns 0 for a cfg size the struct cannot have.
static int vh_layout_111(uint32_t cfg_size, VhLayout *L) {
    if (cfg_size < 12 || cfg_size > 0x400 || (cfg_size & 3)) return 0;
    memset(L, 0, sizeof *L);
    L->cfg_size = cfg_size;
    L->si = VH_PRIV_CFG + cfg_size;
    const uint32_t b = (L->si + 16 + 7) & ~7u;
    L->pbi = b;
    L->user_priv = b + 0x08;
    L->decrypt_cb = b + 0x20;
    L->img = b + 0x30;
    L->flushed = b + 0xbc;
    L->invert_tile = b + 0xc0;
    L->last_show = b + 0xc4;
    L->byte_align = b + 0xc8;
    L->skip_lf = b + 0xcc;
    L->need_resync = b + 0xd0;
    L->ext_priv = b + 0xe0;
    L->get_cb = b + 0xe8;
    L->release_cb = b + 0xf0;
    L->svc_decoding = b + 0xf8;
    L->svc_layer = b + 0xfc;
    L->row_mt = b + 0x100;
    L->lpf_opt = b + 0x104;
    L->size = b + 0x108;
    return 1;
}

// ---- VP9 keyframe header (uncompressed header up to the render size) ----
typedef struct VhKf {
    int profile, bit_depth, cs, range, ss_x, ss_y;
    unsigned w, h, rw, rh;
} VhKf;
typedef struct VhBits {
    const uint8_t *p;
    size_t n, pos;
    int over;
} VhBits;
static unsigned vh_bits(VhBits *b, int k) {
    unsigned v = 0;
    for (int i = 0; i < k; i++, b->pos++) {
        if (b->pos >= b->n * 8) {
            b->over = 1;
            return 0;
        }
        v = (v << 1) | ((b->p[b->pos >> 3] >> (7 - (b->pos & 7))) & 1u);
    }
    return v;
}
// 1 when the packet's first frame is a keyframe; fills *k (colour config, frame and render size) as libvpx reads them.
static int vh_parse_kf(const uint8_t *d, size_t n, VhKf *k) {
    VhBits b = {d, n, 0, 0};
    if (vh_bits(&b, 2) != 2) return 0; // frame_marker
    const unsigned lo = vh_bits(&b, 1), hi = vh_bits(&b, 1);
    memset(k, 0, sizeof *k);
    k->profile = (int)((hi << 1) | lo);
    if (k->profile == 3 && vh_bits(&b, 1)) return 0; // reserved_zero
    if (vh_bits(&b, 1)) return 0; // show_existing_frame
    if (vh_bits(&b, 1) != 0) return 0; // frame_type: 0 = KEY_FRAME
    vh_bits(&b, 2); // show_frame, error_resilient_mode
    if (vh_bits(&b, 8) != 0x49 || vh_bits(&b, 8) != 0x83 || vh_bits(&b, 8) != 0x42) return 0;
    k->bit_depth = k->profile >= 2 ? (vh_bits(&b, 1) ? 12 : 10) : 8;
    k->cs = (int)vh_bits(&b, 3);
    if (k->cs != 7) { // not sRGB
        k->range = (int)vh_bits(&b, 1);
        if (k->profile == 1 || k->profile == 3) {
            k->ss_x = (int)vh_bits(&b, 1);
            k->ss_y = (int)vh_bits(&b, 1);
            if (vh_bits(&b, 1)) return 0;
        } else {
            k->ss_x = k->ss_y = 1;
        }
    } else {
        k->range = 1;
        if (k->profile == 0 || k->profile == 2) return 0; // 4:4:4 needs profile 1 or 3
        if (vh_bits(&b, 1)) return 0;
    }
    k->w = vh_bits(&b, 16) + 1;
    k->h = vh_bits(&b, 16) + 1;
    if (vh_bits(&b, 1)) {
        k->rw = vh_bits(&b, 16) + 1;
        k->rh = vh_bits(&b, 16) + 1;
    } else {
        k->rw = k->w;
        k->rh = k->h;
    }
    return !b.over;
}

// vpx_image_t.w / .h as the guest's libvpx 1.11 sets them (yuvconfig2image: w = y_stride in samples, h = (aligned height +
// 2 * VP9_ENC_BORDER_IN_PIXELS + 7) & ~7). Later libvpx (1.17) puts the aligned width and height there instead; the guest
// image must carry 1.11's values (a title may divide d_w by w to crop the stride-wide texture it uploads).
static void vh_img_wh_111(int stride0, int hbd, unsigned d_h, unsigned *w, unsigned *h) {
    *w = (unsigned)stride0 >> (hbd ? 1 : 0);
    *h = ((((d_h + 7) & ~7u) + 2 * 160) + 7) & ~7u;
}

// A libvpx VP9 frame buffer (vpx_realloc_frame_buffer, border VP9_DEC_BORDER_IN_PIXELS = 32, no byte alignment):
// what it asks the frame-buffer callback for and where it puts the planes (offsets from the 32-aligned buffer start).
typedef struct VhFrameGeom {
    uint64_t request; // frame size + 31 (room to align the start to 32)
    uint64_t off[3]; // Y, U, V
    int y_stride, uv_stride;
    unsigned img_w, img_h; // vpx_image_t w / h as yuvconfig2image sets them (stride, aligned height + 2 * 160)
} VhFrameGeom;
static void vh_frame_geom(unsigned w, unsigned h, int ss_x, int ss_y, VhFrameGeom *g) {
    const uint64_t border = 32, aw = (w + 7) & ~7u, ah = (h + 7) & ~7u;
    const uint64_t y_stride = (aw + 2 * border + 31) & ~31ull, uv_stride = y_stride >> ss_x;
    const uint64_t uv_h = ah >> ss_y, uv_bw = border >> ss_x, uv_bh = border >> ss_y;
    const uint64_t yplane = (ah + 2 * border) * y_stride, uvplane = (uv_h + 2 * uv_bh) * uv_stride;
    g->request = yplane + 2 * uvplane + 31;
    g->off[0] = border * y_stride + border;
    g->off[1] = yplane + uv_bh * uv_stride + uv_bw;
    g->off[2] = yplane + uvplane + uv_bh * uv_stride + uv_bw;
    g->y_stride = (int)y_stride;
    g->uv_stride = (int)uv_stride;
    vh_img_wh_111((int)y_stride, 0, h, &g->img_w, &g->img_h);
}

// ---- state ----
#define VH_MAX_FB 64
typedef struct VhFb { // one frame buffer handed to the host libvpx
    int used;
    uint64_t gdata, gsize; // guest memory
    uint64_t gfb_priv; // the guest callback's fb->priv (guest-FB mode)
    int own; // allocated by us (own mode) rather than by the guest callback
} VhFb;

typedef struct VhDec {
    uint64_t gpriv; // guest private block (also the registry key)
    uint64_t gscratch; // guest vpx_codec_frame_buffer_t for the guest callbacks (after the block)
    VhHostCtx hctx;
    int hinit;
    GuestContext *cur; // guest thread inside decode/destroy (guest callbacks run on it)
    pthread_t cur_thread;
    VhFb fb[VH_MAX_FB];
    int fb_errors, warned_thread, err_logs;
    uint64_t frames, decodes, out_frames, guest_get_calls, guest_rel_calls;
    uint64_t ns_total, ns_max, ns_window, frames_window;
    unsigned w, h;
    // backend: 0 = not decided (no keyframe yet), 1 = host libvpx, 2 = VideoToolbox
    int backend;
    VhVt *vt;
    VhKf kf; // the keyframe the VideoToolbox session was made for
    VhHostFb vt_fb; // the guest frame buffer holding the shown frame (VideoToolbox backend)
    int vt_held, vt_avail; // vt_fb in use / a frame for get_frame
    int vt_resync, pkt_kf; // after an error only a keyframe decodes (libvpx's need_resync) / this packet is a keyframe
    VhGuestImg vt_img; // the image get_frame hands out for it
    uint64_t vt_frames, vt_errors;
    struct VhDec *next;
} VhDec;

static struct {
    pthread_once_t once;
    int on, vt, ownfb, stats, guest_stats;
    unsigned threads_cap;
    int layout_ok;
    VhLayout L;
    int lib_state; // 0 not tried, 1 loaded, -1 failed
    VhLib lib;
    char lib_path[256];
    pthread_mutex_t mu;
    VhDec *decs;
    _Atomic(void *) body_init, body_destroy, body_decode, body_get_frame;
    uint64_t g_init, g_destroy, g_decode, g_get_frame;
} g_vh = {.once = PTHREAD_ONCE_INIT, .stats = 1, .threads_cap = 4, .mu = PTHREAD_MUTEX_INITIALIZER};

// Hooks the unit test replaces (tests/vp9host): guest heap and guest calls.
static uint64_t (*vh_gmemalign)(GuestContext *, uint64_t, uint64_t) = nps5_libc_memalign;
static void (*vh_gfree)(GuestContext *, uint64_t) = nps5_libc_free;
static uint64_t (*vh_gcall)(GuestContext *, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t) = nps5_libc_call_guest;

static uint64_t vh_now_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

// ---- movie state for the GPU back end (NPS5_MOVIE_STATE=1) ----
// uint64_t nps5_host_movie_state(void), resolved by the Kyty back end with dlsym (KYTY_MOVIE_LEAN, movie lean mode):
// whether a stream is playing as a movie right now. Every frame get_frame hands the guest is noted for its decoder (the
// private block address), destroy forgets the decoder at once. The word:
//   bit 0       a decoder delivered >= 3 frames within the last 250 ms (the title's probes, one frame and destroy, never)
//   bits 8..23  that decoder's frame width, bits 24..39 its height (16 bits each)
//   bits 40..63 its delivered-frame count (wraps)
// Several qualifying decoders: the largest frame, then the most recent frame. 0 when none qualifies or the switch is off.
#define VH_MOVIE_SLOTS 16
#define VH_MOVIE_FRAMES 3
#define VH_MOVIE_WINDOW_NS 250000000ull
typedef struct VhMovie {
    uint64_t priv;
    unsigned w, h;
    uint64_t t[VH_MOVIE_FRAMES]; // the newest frame times, t[0] newest
    uint64_t frames;
} VhMovie;
static struct {
    pthread_once_t once;
    int on;
    pthread_mutex_t mu;
    VhMovie s[VH_MOVIE_SLOTS];
} g_mv = {.once = PTHREAD_ONCE_INIT, .mu = PTHREAD_MUTEX_INITIALIZER};
static uint64_t (*vh_mv_now)(void) = vh_now_ns; // the unit test replaces the clock

static void vh_movie_config(void) {
    const char *e = getenv("NPS5_MOVIE_STATE");
    g_mv.on = e && e[0] == '1' && e[1] == 0;
    if (g_mv.on)
        fprintf(stderr, "[vp9host] movie state on (nps5_host_movie_state: a decoder with >= 3 frames in 250 ms)\n");
}
static int vh_movie_on(void) {
    pthread_once(&g_mv.once, vh_movie_config);
    return g_mv.on;
}

// A frame of decoder `priv` (w x h) reached the guest.
static void vh_movie_note(uint64_t priv, unsigned w, unsigned h) {
    if (!priv || !vh_movie_on()) return;
    const uint64_t now = vh_mv_now();
    pthread_mutex_lock(&g_mv.mu);
    VhMovie *m = NULL, *free_slot = NULL, *oldest = NULL;
    for (int i = 0; i < VH_MOVIE_SLOTS; i++) {
        VhMovie *c = &g_mv.s[i];
        if (c->priv == priv) {
            m = c;
            break;
        }
        if (!c->priv) {
            if (!free_slot) free_slot = c;
        } else if (!oldest || c->t[0] < oldest->t[0])
            oldest = c;
    }
    if (!m) { // a new decoder; a full table gives up the one whose last frame is oldest
        m = free_slot ? free_slot : oldest;
        memset(m, 0, sizeof *m);
        m->priv = priv;
    }
    m->w = w;
    m->h = h;
    for (int i = VH_MOVIE_FRAMES - 1; i > 0; i--)
        m->t[i] = m->t[i - 1];
    m->t[0] = now;
    m->frames++;
    pthread_mutex_unlock(&g_mv.mu);
}

// Decoder `priv` is destroyed: it stops counting at once.
static void vh_movie_forget(uint64_t priv) {
    if (!priv || !vh_movie_on()) return;
    pthread_mutex_lock(&g_mv.mu);
    for (int i = 0; i < VH_MOVIE_SLOTS; i++)
        if (g_mv.s[i].priv == priv) memset(&g_mv.s[i], 0, sizeof g_mv.s[i]);
    pthread_mutex_unlock(&g_mv.mu);
}

uint64_t nps5_host_movie_state(void) {
    if (!vh_movie_on()) return 0;
    const uint64_t now = vh_mv_now();
    pthread_mutex_lock(&g_mv.mu);
    const VhMovie *best = NULL;
    for (int i = 0; i < VH_MOVIE_SLOTS; i++) {
        const VhMovie *c = &g_mv.s[i];
        if (!c->priv || c->frames < VH_MOVIE_FRAMES || now - c->t[VH_MOVIE_FRAMES - 1] > VH_MOVIE_WINDOW_NS) continue;
        const uint64_t area = (uint64_t)c->w * c->h, best_area = best ? (uint64_t)best->w * best->h : 0;
        if (!best || area > best_area || (area == best_area && c->t[0] > best->t[0])) best = c;
    }
    uint64_t word = 0;
    if (best)
        word = 1u | ((uint64_t)(best->w & 0xffffu) << 8) | ((uint64_t)(best->h & 0xffffu) << 24) |
               ((best->frames & 0xffffffu) << 40);
    pthread_mutex_unlock(&g_mv.mu);
    return word;
}

// Guest range -> host pointer, NULL when [g, g+n) is not inside the guest window.
static void *vh_g2h(GuestContext *ctx, uint64_t g, uint64_t n) {
    if (!g) return NULL;
#if NPS5_ADDR_MODE_IDENTITY
    (void)ctx;
    (void)n;
    return (void *)(uintptr_t)g;
#else
    if (g >= ctx->mem_size || n > ctx->mem_size - g) return NULL;
    return ctx->mem_base + g;
#endif
}
// Host pointer -> guest address, 0 when it is not guest memory.
static uint64_t vh_h2g(GuestContext *ctx, const void *h) {
    if (!h) return 0;
#if NPS5_ADDR_MODE_IDENTITY
    (void)ctx;
    return (uint64_t)(uintptr_t)h;
#else
    const uint8_t *p = (const uint8_t *)h;
    if (p < ctx->mem_base || (uint64_t)(p - ctx->mem_base) >= ctx->mem_size) return 0;
    return (uint64_t)(p - ctx->mem_base);
#endif
}
static inline uint32_t vh_rd32(GuestContext *ctx, uint64_t g) {
    uint32_t v;
    memcpy(&v, NPS5_G2H(ctx, g), 4);
    return v;
}
static inline uint64_t vh_rd64(GuestContext *ctx, uint64_t g) {
    uint64_t v;
    memcpy(&v, NPS5_G2H(ctx, g), 8);
    return v;
}
static inline void vh_wr32(GuestContext *ctx, uint64_t g, uint32_t v) { memcpy(NPS5_G2H(ctx, g), &v, 4); }
static inline void vh_wr64(GuestContext *ctx, uint64_t g, uint64_t v) { memcpy(NPS5_G2H(ctx, g), &v, 8); }

static void vh_config(void) {
    const char *e = getenv("NPS5_RY_VP9_HOST");
    g_vh.on = e && (*e == '1' || !strcmp(e, "vt"));
    g_vh.vt = e && !strcmp(e, "vt");
    if ((e = getenv("NPS5_RY_VP9_THREADS")) && atoi(e) > 0) g_vh.threads_cap = (unsigned)atoi(e);
    if (g_vh.threads_cap > 64) g_vh.threads_cap = 64;
    g_vh.ownfb = (e = getenv("NPS5_RY_VP9_OWNFB")) && *e == '1';
    if ((e = getenv("NPS5_RY_VP9_STATS")) && *e == '0') g_vh.stats = 0;
    g_vh.guest_stats = e && *e == '1';
    uint64_t abi = 0, cfg = 0;
    if (nps5_repl_param("vp9host.libvpx", &abi) && nps5_repl_param("vp9host.cfg_size", &cfg) && abi == 0x10b00)
        g_vh.layout_ok = vh_layout_111((uint32_t)cfg, &g_vh.L);
    if (g_vh.on && !g_vh.layout_ok)
        fprintf(stderr,
                "[vp9host] NPS5_RY_VP9_HOST is on but the translation carries no known libvpx layout "
                "(vp9host.libvpx=0x%llx "
                "cfg_size=0x%llx): guest decoder kept\n",
                (unsigned long long)abi, (unsigned long long)cfg);
    if (g_vh.on && g_vh.layout_ok)
        fprintf(
            stderr,
            "[vp9host] on: guest libvpx 1.11 layout (dec_cfg %u bytes, private block %u), %s, host threads <= %u%s\n",
            g_vh.L.cfg_size, g_vh.L.size,
            g_vh.vt ? (vh_vt_supported() ? "VideoToolbox (libvpx fallback)"
                                         : "VideoToolbox requested but this Mac has no VP9 hardware decoder: libvpx")
                    : "host libvpx",
            g_vh.threads_cap, g_vh.ownfb ? ", own frame buffers" : "");
}

static int vh_enabled(void) {
    pthread_once(&g_vh.once, vh_config);
    return g_vh.on && g_vh.layout_ok;
}

// dlopen libvpx (once). Called with g_vh.mu held.
static int vh_load_lib(void) {
    if (g_vh.lib_state) return g_vh.lib_state > 0;
    const char *names[6] = {getenv("NPS5_LIBVPX"),
                            "libvpx.12.dylib",
                            "/opt/homebrew/opt/libvpx/lib/libvpx.12.dylib",
                            "/opt/homebrew/lib/libvpx.dylib",
                            "/usr/local/lib/libvpx.dylib",
                            "libvpx.dylib"};
    for (int i = 0; i < 6 && g_vh.lib_state == 0; i++) {
        if (!names[i] || !*names[i]) continue;
        void *h = dlopen(names[i], RTLD_NOW | RTLD_LOCAL);
        if (!h) continue;
        VhLib l;
        *(void **)&l.vp9_dx = dlsym(h, "vpx_codec_vp9_dx");
        *(void **)&l.init = dlsym(h, "vpx_codec_dec_init_ver");
        *(void **)&l.decode = dlsym(h, "vpx_codec_decode");
        *(void **)&l.get_frame = dlsym(h, "vpx_codec_get_frame");
        *(void **)&l.destroy = dlsym(h, "vpx_codec_destroy");
        *(void **)&l.control = dlsym(h, "vpx_codec_control_");
        *(void **)&l.set_fb = dlsym(h, "vpx_codec_set_frame_buffer_functions");
        *(void **)&l.get_si = dlsym(h, "vpx_codec_get_stream_info");
        *(void **)&l.version = dlsym(h, "vpx_codec_version_str");
        *(void **)&l.detail = dlsym(h, "vpx_codec_error_detail");
        if (l.vp9_dx && l.init && l.decode && l.get_frame && l.destroy && l.control && l.set_fb && l.get_si &&
            l.version) {
            g_vh.lib = l;
            g_vh.lib_state = 1;
            snprintf(g_vh.lib_path, sizeof g_vh.lib_path, "%s", names[i]);
            fprintf(stderr, "[vp9host] host libvpx %s (%s)\n", l.version(), names[i]);
        } else {
            dlclose(h);
        }
    }
    if (g_vh.lib_state == 0) {
        g_vh.lib_state = -1;
        fprintf(stderr, "[vp9host] NPS5_RY_VP9_HOST is on but libvpx could not be loaded (set NPS5_LIBVPX=<path>): "
                        "guest decoder kept\n");
    }
    return g_vh.lib_state > 0;
}

static VhDec *vh_find(uint64_t gpriv) {
    if (!gpriv) return NULL;
    pthread_mutex_lock(&g_vh.mu);
    VhDec *d = g_vh.decs;
    while (d && d->gpriv != gpriv)
        d = d->next;
    pthread_mutex_unlock(&g_vh.mu);
    return d;
}

// Runs the translated guest function the shim wraps, with the arguments it was called with.
static void vh_call_body(GuestContext *ctx, const char *shim, _Atomic(void *) *slot, uint64_t *guest) {
    void *body = atomic_load_explicit(slot, memory_order_acquire);
    if (!body) {
        uint64_t g = 0;
        body = nps5_repl_wrap_body(shim, &g);
        if (!body) {
            fprintf(stderr,
                    "[vp9host] FATAL: %s is bound but the translation kept no guest body for it (the table entry needs "
                    "\"wrap\": true)\n",
                    shim);
            abort();
        }
        *guest = g;
        atomic_store_explicit(slot, body, memory_order_release);
    }
    const uint64_t rsp0 = ctx->rsp;
    const uint64_t sp = ((rsp0 - 128) & ~15ULL) - 8;
    *(uint64_t *)NPS5_G2H(ctx, sp) = 0;
    ctx->rsp = sp;
    ctx->rip = *guest;
    recomp_call_entry(ctx, (recomp_fn_t)body);
    ctx->rsp = rsp0;
}

// ---- frame buffers (libvpx callbacks, run on the decoding thread) ----
static int vh_on_thread(VhDec *d) {
    if (d->cur && pthread_equal(pthread_self(), d->cur_thread)) return 1;
    if (!d->warned_thread++)
        fprintf(stderr, "[vp9host] frame buffer callback outside the guest's decode call (thread %p): refused\n",
                (void *)pthread_self());
    return 0;
}

static int vh_guest_fb_mode(VhDec *d) {
    GuestContext *ctx = d->cur;
    return !g_vh.ownfb && vh_rd64(ctx, d->gpriv + g_vh.L.get_cb) && vh_rd64(ctx, d->gpriv + g_vh.L.release_cb);
}

static int vh_get_fb(void *cb_priv, size_t min_size, VhHostFb *fb) {
    VhDec *d = (VhDec *)cb_priv;
    if (!fb || !vh_on_thread(d)) return -1;
    GuestContext *ctx = d->cur;
    const int guest_mode = vh_guest_fb_mode(d);
    int slot = -1;
    for (int i = 0; i < VH_MAX_FB; i++) {
        const VhFb *c = &d->fb[i];
        if (c->used) continue;
        if (!guest_mode && c->own && c->gsize >= min_size) {
            slot = i;
            break;
        } // a cached buffer that fits
        if (slot < 0 || (!c->own && d->fb[slot].own)) slot = i; // else an empty slot before a cached one
    }
    if (slot < 0) return -1;
    VhFb *f = &d->fb[slot];
    if (guest_mode) {
        // The guest's own callback, as its libvpx would call it: get(cb_priv, min_size, fb).
        if (f->own && f->gdata) {
            vh_gfree(ctx, f->gdata);
            f->gdata = f->gsize = 0;
            f->own = 0;
        }
        VhGuestFb *gfb = (VhGuestFb *)NPS5_G2H(ctx, d->gscratch);
        memset(gfb, 0, sizeof *gfb);
        const uint64_t cb = vh_rd64(ctx, d->gpriv + g_vh.L.get_cb), cbp = vh_rd64(ctx, d->gpriv + g_vh.L.ext_priv);
        d->guest_get_calls++;
        const int r = (int)(int32_t)vh_gcall(ctx, cb, cbp, (uint64_t)min_size, d->gscratch, 0);
        gfb = (VhGuestFb *)NPS5_G2H(ctx, d->gscratch);
        if (r != 0) return -1;
        if (!gfb->data || gfb->size < min_size || !vh_g2h(ctx, gfb->data, gfb->size)) {
            if (d->fb_errors++ < 4)
                fprintf(stderr,
                        "[vp9host] guest frame buffer callback gave data 0x%llx size %llu for %zu bytes: refused\n",
                        (unsigned long long)gfb->data, (unsigned long long)gfb->size, min_size);
            // hand it back so the guest's pool stays consistent
            if (gfb->data) {
                d->guest_rel_calls++;
                vh_gcall(ctx, vh_rd64(ctx, d->gpriv + g_vh.L.release_cb), cbp, d->gscratch, 0, 0);
            }
            return -1;
        }
        f->used = 1;
        f->own = 0;
        f->gdata = gfb->data;
        f->gsize = gfb->size;
        f->gfb_priv = gfb->priv;
    } else {
        if (!f->own || f->gsize < min_size) {
            if (f->own && f->gdata) vh_gfree(ctx, f->gdata);
            f->gdata = vh_gmemalign(ctx, 64, (uint64_t)min_size);
            f->gsize = f->gdata ? (uint64_t)min_size : 0;
            f->own = f->gdata != 0;
            if (!f->gdata) return -1;
            // libvpx's internal frame buffers are zeroed when (re)allocated (vpx/internal frame_buffers.c)
            memset(NPS5_G2H(ctx, f->gdata), 0, (size_t)f->gsize);
        }
        f->used = 1;
        f->gfb_priv = 0;
    }
    fb->data = (uint8_t *)NPS5_G2H(ctx, f->gdata);
    fb->size = (size_t)f->gsize;
    fb->priv = f;
    return 0;
}

static int vh_release_fb(void *cb_priv, VhHostFb *fb) {
    VhDec *d = (VhDec *)cb_priv;
    VhFb *f = fb ? (VhFb *)fb->priv : NULL;
    if (!f || f < d->fb || f >= d->fb + VH_MAX_FB || !f->used) return -1;
    if (!vh_on_thread(d)) return -1;
    f->used = 0;
    if (!f->own) {
        GuestContext *ctx = d->cur;
        VhGuestFb *gfb = (VhGuestFb *)NPS5_G2H(ctx, d->gscratch);
        gfb->data = f->gdata;
        gfb->size = f->gsize;
        gfb->priv = f->gfb_priv;
        d->guest_rel_calls++;
        vh_gcall(ctx, vh_rd64(ctx, d->gpriv + g_vh.L.release_cb), vh_rd64(ctx, d->gpriv + g_vh.L.ext_priv), d->gscratch,
                 0, 0);
        f->gdata = f->gsize = f->gfb_priv = 0;
    }
    return 0;
}

// ---- the host decoder ----
static int vh_host_create(GuestContext *ctx, VhDec *d) {
    const VhLayout *L = &g_vh.L;
    const uint64_t p = d->gpriv;
    // dec_cfg.threads as the guest's init copied it (0 when the guest passed no cfg: one thread, as in libvpx)
    const unsigned gthreads = vh_rd32(ctx, p + VH_PRIV_CFG);
    VhHostCfg cfg = {gthreads < 1 ? 1 : (gthreads > g_vh.threads_cap ? g_vh.threads_cap : gthreads), 0, 0};
    memset(&d->hctx, 0, sizeof d->hctx);
    int r = g_vh.lib.init(&d->hctx, g_vh.lib.vp9_dx(), &cfg, 0, VH_DECODER_ABI);
    if (r != VH_CODEC_OK) return r;
    const int row_mt = (int)vh_rd32(ctx, p + L->row_mt), lpf = (int)vh_rd32(ctx, p + L->lpf_opt);
    const int ba = (int)vh_rd32(ctx, p + L->byte_align), skip = (int)vh_rd32(ctx, p + L->skip_lf);
    const int inv = (int)vh_rd32(ctx, p + L->invert_tile);
    g_vh.lib.control(&d->hctx, VH_CTRL_ROW_MT, row_mt);
    g_vh.lib.control(&d->hctx, VH_CTRL_LPF_OPT, lpf);
    if (ba) g_vh.lib.control(&d->hctx, VH_CTRL_BYTE_ALIGNMENT, ba);
    if (skip) g_vh.lib.control(&d->hctx, VH_CTRL_SKIP_LOOP_FILTER, skip);
    if (inv) g_vh.lib.control(&d->hctx, VH_CTRL_INVERT_TILE_ORDER, inv);
    if (vh_rd32(ctx, p + L->svc_decoding))
        g_vh.lib.control(&d->hctx, VH_CTRL_SVC_SPATIAL_LAYER, (int)vh_rd32(ctx, p + L->svc_layer));
    r = g_vh.lib.set_fb(&d->hctx, vh_get_fb, vh_release_fb, d);
    if (r != VH_CODEC_OK) {
        g_vh.lib.destroy(&d->hctx);
        return r;
    }
    d->hinit = 1;
    // what the guest's init_decoder sets
    vh_wr32(ctx, p + L->last_show, 0xffffffffu);
    vh_wr32(ctx, p + L->need_resync, 1);
    fprintf(stderr,
            "[vp9host] decoder 0x%llx: host libvpx, %u thread(s) (guest asked %u), row_mt %d, lpf_opt %d, %s frame "
            "buffers\n",
            (unsigned long long)p, cfg.threads, gthreads, row_mt, lpf,
            (!g_vh.ownfb && vh_rd64(ctx, p + L->get_cb)) ? "guest" : "own");
    return VH_CODEC_OK;
}

// ---- VideoToolbox backend (NPS5_RY_VP9_HOST=vt) ----
static void vh_copy_plane(uint8_t *dst, int dstride, const uint8_t *src, size_t sstride, unsigned w, unsigned h) {
    for (unsigned y = 0; y < h; y++)
        memcpy(dst + (size_t)y * (size_t)dstride, src + (size_t)y * sstride, w);
}
static void vh_split_uv(uint8_t *u, uint8_t *v, int dstride, const uint8_t *src, size_t sstride, unsigned w,
                        unsigned h) {
    for (unsigned y = 0; y < h; y++) {
        const uint8_t *s = src + (size_t)y * sstride;
        uint8_t *uu = u + (size_t)y * (size_t)dstride, *vv = v + (size_t)y * (size_t)dstride;
        unsigned x = 0;
#if defined(__ARM_NEON)
        for (; x + 16 <= w; x += 16) {
            const uint8x16x2_t t = vld2q_u8(s + 2 * x);
            vst1q_u8(uu + x, t.val[0]);
            vst1q_u8(vv + x, t.val[1]);
        }
#endif
        for (; x < w; x++) {
            uu[x] = s[2 * x];
            vv[x] = s[2 * x + 1];
        }
    }
}

// Gives back the guest buffer of the frame VideoToolbox showed last (on the guest's thread).
static void vh_vt_drop_frame(GuestContext *ctx, VhDec *d) {
    d->vt_avail = 0;
    if (!d->vt_held) return;
    d->cur = ctx;
    d->cur_thread = pthread_self();
    vh_release_fb(d, &d->vt_fb);
    d->cur = NULL;
    d->vt_held = 0;
}

// On a keyframe: VideoToolbox for an 8-bit 4:2:0 stream it accepts (a new session when the size or range changes), the
// host libvpx from this keyframe on otherwise. Other packets keep the backend.
static void vh_vt_choose(GuestContext *ctx, VhDec *d, const uint8_t *data, uint32_t size) {
    VhKf k;
    d->pkt_kf = vh_parse_kf(data, size, &k);
    if (!d->pkt_kf) return;
    const int fits = k.profile == 0 && k.bit_depth == 8;
    // a keyframe of the session's size keeps it; a new size or range, or a session dropped after an error, makes a new one
    if (d->backend == 2 && d->vt && fits && k.w == d->kf.w && k.h == d->kf.h && k.range == d->kf.range) {
        d->kf = k;
        return;
    }
    const VhLayout *L = &g_vh.L;
    const uint64_t p = d->gpriv;
    const char *why = NULL;
    int32_t st = 0;
    VhVt *vt = NULL;
    if (!fits)
        why = "not 8-bit 4:2:0";
    else if (vh_rd32(ctx, p + L->byte_align) || vh_rd32(ctx, p + L->skip_lf) || vh_rd32(ctx, p + L->svc_decoding))
        why = "byte alignment, skipped loop filter or SVC layer set";
    else if (!vh_vt_supported())
        why = "no hardware VP9 decoder";
    else if (!(vt = vh_vt_create(k.w, k.h, k.range, &st)))
        why = "VideoToolbox refused the session";
    if (d->vt) vh_vt_destroy(d->vt);
    d->vt = vt;
    if (why) {
        fprintf(stderr,
                "[vp9host] decoder 0x%llx: %ux%u profile %d %d-bit keyframe: %s (status %d): host libvpx from here\n",
                (unsigned long long)p, k.w, k.h, k.profile, k.bit_depth, why, (int)st);
        vh_vt_drop_frame(ctx, d);
        d->backend = 1;
        return;
    }
    if (d->backend != 2)
        fprintf(stderr, "[vp9host] decoder 0x%llx: VideoToolbox, %ux%u keyframe, colour space %d range %d\n",
                (unsigned long long)p, k.w, k.h, k.cs, k.range);
    d->kf = k;
    d->backend = 2;
}

// One packet through VideoToolbox. Returns a vpx_codec_err_t, or -1 when the stream must go to libvpx instead (its first
// keyframe failed in VideoToolbox).
static int vh_vt_packet(GuestContext *ctx, VhDec *d, const uint8_t *data, uint32_t size, uint64_t user_priv) {
    VhVtFrame f;
    d->vt_avail = 0;
    // what libvpx answers without decoding: a packet that is no VP9 frame ("Invalid frame marker"), and after a damaged
    // frame every frame up to the next keyframe ("Keyframe / intra-only frame required to reset decoder state")
    if ((data[0] >> 6) != 2) {
        d->vt_resync = 1;
        return VH_CODEC_UNSUP_BITSTREAM;
    }
    if (!d->vt || (d->vt_resync && !d->pkt_kf)) return VH_CODEC_CORRUPT_FRAME;
    const int32_t st = vh_vt_decode(d->vt, data, size, &f);
    if (st == 0) d->vt_resync = 0;
    if (st != 0) {
        d->vt_errors++;
        d->vt_resync = 1;
        if (!d->vt_frames) {
            fprintf(stderr,
                    "[vp9host] decoder 0x%llx: VideoToolbox failed the first keyframe (status %d): host libvpx\n",
                    (unsigned long long)d->gpriv, (int)st);
            vh_vt_destroy(d->vt);
            d->vt = NULL;
            d->backend = 1;
            return -1;
        }
        if (d->err_logs++ < 8)
            fprintf(stderr,
                    "[vp9host] decoder 0x%llx: VideoToolbox decode of %u bytes -> status %d (new session at the next "
                    "keyframe)\n",
                    (unsigned long long)d->gpriv, size, (int)st);
        // a session that failed a frame does not decode the next keyframe right (measured): it is replaced at that keyframe
        vh_vt_destroy(d->vt);
        d->vt = NULL;
        return VH_CODEC_CORRUPT_FRAME;
    }
    if (!f.pb) return VH_CODEC_OK; // no shown frame in this packet
    VhFrameGeom g;
    vh_frame_geom(f.w, f.h, 1, 1, &g);
    d->cur = ctx;
    d->cur_thread = pthread_self();
    VhHostFb fb = {0};
    if (vh_get_fb(d, (size_t)g.request, &fb) != 0) {
        d->cur = NULL;
        vh_vt_frame_release(&f);
        return VH_CODEC_MEM_ERROR; // as libvpx when the frame-buffer callback refuses
    }
    uint8_t *base = (uint8_t *)(((uintptr_t)fb.data + 31) & ~(uintptr_t)31);
    const unsigned cw = (f.w + 1) >> 1, ch = (f.h + 1) >> 1;
    vh_copy_plane(base + g.off[0], g.y_stride, f.p[0], f.stride[0], f.w, f.h);
    if (f.planes == 2) {
        vh_split_uv(base + g.off[1], base + g.off[2], g.uv_stride, f.p[1], f.stride[1], cw, ch);
    } else {
        vh_copy_plane(base + g.off[1], g.uv_stride, f.p[1], f.stride[1], cw, ch);
        vh_copy_plane(base + g.off[2], g.uv_stride, f.p[2], f.stride[2], cw, ch);
    }
    vh_vt_frame_release(&f);
    // VideoToolbox keeps its own references: only the shown frame's buffer stays with us, until the next one is filled
    if (d->vt_held) vh_release_fb(d, &d->vt_fb);
    d->vt_fb = fb;
    d->vt_held = 1;
    d->cur = NULL;
    VhGuestImg *gi = &d->vt_img;
    memset(gi, 0, sizeof *gi);
    gi->fmt = 0x102; // VPX_IMG_FMT_I420
    gi->cs = d->kf.cs;
    gi->range = d->kf.range;
    gi->w = g.img_w;
    gi->h = g.img_h;
    gi->bit_depth = 8;
    gi->d_w = f.w;
    gi->d_h = f.h;
    gi->r_w = d->kf.rw;
    gi->r_h = d->kf.rh;
    gi->x_chroma_shift = gi->y_chroma_shift = 1;
    for (int i = 0; i < 3; i++)
        gi->planes[i] = vh_h2g(ctx, base + g.off[i]);
    gi->stride[0] = gi->stride[3] = g.y_stride; // 1.11 sets the alpha stride to the luma stride, plane or not
    gi->stride[1] = gi->stride[2] = g.uv_stride;
    gi->bps = 12;
    gi->user_priv = user_priv;
    gi->img_data = vh_h2g(ctx, base);
    gi->fb_priv = ((const VhFb *)fb.priv)->gfb_priv;
    d->vt_avail = 1;
    d->vt_frames++;
    return VH_CODEC_OK;
}

static void vh_stats_line(VhDec *d, const char *why) {
    if (!d->frames_window && strcmp(why, "destroy")) return;
    fprintf(
        stderr,
        "[vp9host] dec 0x%llx %s: %s, %ux%u, %llu frames (%llu shown), decode avg %.2f ms (window %.2f) max %.2f ms, "
        "guest fb get/release %llu/%llu\n",
        (unsigned long long)d->gpriv, why, d->backend == 2 ? "VideoToolbox" : "libvpx", d->w, d->h,
        (unsigned long long)d->decodes, (unsigned long long)d->out_frames,
        d->decodes ? (double)d->ns_total / (double)d->decodes / 1e6 : 0.0,
        d->frames_window ? (double)d->ns_window / (double)d->frames_window / 1e6 : 0.0, (double)d->ns_max / 1e6,
        (unsigned long long)d->guest_get_calls, (unsigned long long)d->guest_rel_calls);
    d->ns_window = d->frames_window = 0;
}

// ---- the guest decoder's cost (switch off, NPS5_RY_VP9_STATS=1) ----
#define VH_GUEST_SLOTS 16
typedef struct VhGuestStat {
    uint64_t priv, decodes, shown, ns_total, ns_max, ns_window, n_window;
    unsigned w, h;
} VhGuestStat;
static VhGuestStat g_gstat[VH_GUEST_SLOTS];
static pthread_mutex_t g_gstat_mu = PTHREAD_MUTEX_INITIALIZER;
static VhGuestStat *vh_gstat(uint64_t priv, int create) {
    VhGuestStat *free_slot = NULL;
    for (int i = 0; i < VH_GUEST_SLOTS; i++) {
        if (g_gstat[i].priv == priv) return &g_gstat[i];
        if (!g_gstat[i].priv && !free_slot) free_slot = &g_gstat[i];
    }
    if (!create || !free_slot) return NULL;
    memset(free_slot, 0, sizeof *free_slot);
    free_slot->priv = priv;
    return free_slot;
}
static void vh_gstat_line(const VhGuestStat *g, const char *why) {
    fprintf(stderr,
            "[vp9host] guest dec 0x%llx %s: %ux%u, %llu frames (%llu shown), decode avg %.2f ms (window %.2f) max %.2f "
            "ms\n",
            (unsigned long long)g->priv, why, g->w, g->h, (unsigned long long)g->decodes, (unsigned long long)g->shown,
            g->decodes ? (double)g->ns_total / (double)g->decodes / 1e6 : 0.0,
            g->n_window ? (double)g->ns_window / (double)g->n_window / 1e6 : 0.0, (double)g->ns_max / 1e6);
}

// ---- shims ----
void nps5_vp9host_init(GuestContext *ctx) {
    if (!vh_enabled()) {
        vh_call_body(ctx, "nps5_vp9host_init", &g_vh.body_init, &g_vh.g_init);
        SHIM_RETURN();
    }
    pthread_mutex_lock(&g_vh.mu);
    const int lib = vh_load_lib();
    pthread_mutex_unlock(&g_vh.mu);
    const uint64_t gctx = ctx->rdi;
    if (!lib || !vh_g2h(ctx, gctx, 0x38)) {
        vh_call_body(ctx, "nps5_vp9host_init", &g_vh.body_init, &g_vh.g_init);
        SHIM_RETURN();
    }
    const VhLayout *L = &g_vh.L;
    if (vh_rd64(ctx, gctx + VH_CTX_PRIV)) { // already initialised: the guest's decoder_init does nothing either
        ctx->rax = VH_CODEC_OK;
        SHIM_RETURN();
    }
    VhDec *d = (VhDec *)calloc(1, sizeof *d);
    const uint64_t p = d ? vh_gmemalign(ctx, 16, L->size + 64) : 0;
    if (!p) {
        free(d);
        ctx->rax = VH_CODEC_MEM_ERROR;
        SHIM_RETURN();
    }
    memset(NPS5_G2H(ctx, p), 0, L->size + 64);
    d->gpriv = p;
    d->gscratch = (p + L->size + 15) & ~15ULL;
    vh_wr64(ctx, gctx + VH_CTX_PRIV, p);
    vh_wr64(ctx, p + VH_PRIV_BASE_FLAGS, vh_rd64(ctx, gctx + VH_CTX_INIT_FLAGS));
    vh_wr32(ctx, p + L->si, 16); // si.sz
    vh_wr32(ctx, p + L->flushed, 0);
    const uint64_t gcfg = vh_rd64(ctx, gctx + VH_CTX_CONFIG);
    const void *src = gcfg ? vh_g2h(ctx, gcfg, L->cfg_size) : NULL;
    if (src) {
        memcpy(NPS5_G2H(ctx, p + VH_PRIV_CFG), src, L->cfg_size);
        vh_wr64(ctx, gctx + VH_CTX_CONFIG, p + VH_PRIV_CFG);
    }
    pthread_mutex_lock(&g_vh.mu);
    d->next = g_vh.decs;
    g_vh.decs = d;
    pthread_mutex_unlock(&g_vh.mu);
    ctx->rax = VH_CODEC_OK;
    SHIM_RETURN();
}

void nps5_vp9host_destroy(GuestContext *ctx) {
    VhDec *d = vh_enabled() ? vh_find(ctx->rdi) : NULL;
    vh_movie_forget(ctx->rdi);
    if (!d) {
        if (g_vh.guest_stats && !g_vh.on) {
            pthread_mutex_lock(&g_gstat_mu);
            VhGuestStat *g = vh_gstat(ctx->rdi, 0);
            if (g) {
                vh_gstat_line(g, "destroy");
                g->priv = 0;
            }
            pthread_mutex_unlock(&g_gstat_mu);
        }
        vh_call_body(ctx, "nps5_vp9host_destroy", &g_vh.body_destroy, &g_vh.g_destroy);
        SHIM_RETURN();
    }
    pthread_mutex_lock(&g_vh.mu);
    for (VhDec **pp = &g_vh.decs; *pp; pp = &(*pp)->next)
        if (*pp == d) {
            *pp = d->next;
            break;
        }
    pthread_mutex_unlock(&g_vh.mu);
    if (d->hinit) {
        d->cur = ctx;
        d->cur_thread = pthread_self();
        g_vh.lib.destroy(&d->hctx); // releases every frame buffer it still holds (guest callbacks included)
        d->cur = NULL;
    }
    vh_vt_drop_frame(ctx, d);
    if (d->vt) vh_vt_destroy(d->vt);
    if (g_vh.stats && d->decodes) vh_stats_line(d, "destroy");
    for (int i = 0; i < VH_MAX_FB; i++)
        if (d->fb[i].own && d->fb[i].gdata) vh_gfree(ctx, d->fb[i].gdata);
    vh_gfree(ctx, d->gpriv);
    free(d);
    ctx->rax = VH_CODEC_OK;
    SHIM_RETURN();
}

void nps5_vp9host_decode(GuestContext *ctx) {
    VhDec *d = vh_enabled() ? vh_find(ctx->rdi) : NULL;
    if (!d) {
        if (!g_vh.guest_stats || g_vh.on) {
            vh_call_body(ctx, "nps5_vp9host_decode", &g_vh.body_decode, &g_vh.g_decode);
            SHIM_RETURN();
        }
        const uint64_t priv = ctx->rdi, t0 = vh_now_ns();
        vh_call_body(ctx, "nps5_vp9host_decode", &g_vh.body_decode, &g_vh.g_decode);
        const uint64_t dt = vh_now_ns() - t0;
        pthread_mutex_lock(&g_gstat_mu);
        VhGuestStat *g = vh_gstat(priv, 1);
        if (g) {
            g->decodes++;
            g->ns_total += dt;
            g->ns_window += dt;
            g->n_window++;
            if (dt > g->ns_max) g->ns_max = dt;
            if (g->n_window >= 300) {
                vh_gstat_line(g, "window");
                g->ns_window = g->n_window = 0;
            }
        }
        pthread_mutex_unlock(&g_gstat_mu);
        SHIM_RETURN();
    }
    const VhLayout *L = &g_vh.L;
    const uint64_t p = d->gpriv, data = ctx->rsi, user_priv = ctx->rcx;
    const uint32_t size = (uint32_t)ctx->rdx;
    const long deadline = (long)ctx->r8;
    if (!data && !size) { // flush: the guest decoder only notes it (VP9 has no delayed frames)
        vh_wr32(ctx, p + L->flushed, 1);
        ctx->rax = VH_CODEC_OK;
        SHIM_RETURN();
    }
    vh_wr32(ctx, p + L->flushed, 0);
    const uint8_t *hdata = vh_g2h(ctx, data, size);
    if (!hdata || !size) { // the guest's generic layer refuses these before the call; a bad range is ours to refuse
        ctx->rax = VH_CODEC_INVALID_PARAM;
        SHIM_RETURN();
    }
    if (vh_rd64(ctx, p + L->decrypt_cb)) { // VPXD_SET_DECRYPTOR: encrypted input is not supported on the host path
        static int warned;
        if (!warned++)
            fprintf(stderr, "[vp9host] decoder 0x%llx has a decryptor set: not supported, decode refused\n",
                    (unsigned long long)p);
        ctx->rax = VH_CODEC_INCAPABLE;
        SHIM_RETURN();
    }
    vh_wr64(ctx, p + L->user_priv, user_priv);
    const uint64_t t0 = vh_now_ns();
    int r = -1;
    if (g_vh.vt && d->backend != 1) {
        vh_vt_choose(ctx, d, hdata, size);
        if (d->backend == 2) r = vh_vt_packet(ctx, d, hdata, size, user_priv);
    }
    if (r < 0) { // host libvpx (also every packet before the first keyframe: its answer is libvpx's)
        if (!d->hinit) {
            r = vh_host_create(ctx, d);
            if (r != VH_CODEC_OK) {
                ctx->rax = (uint32_t)r;
                SHIM_RETURN();
            }
        }
        d->cur = ctx;
        d->cur_thread = pthread_self();
        r = g_vh.lib.decode(&d->hctx, hdata, size, (void *)(uintptr_t)user_priv, deadline);
        d->cur = NULL;
        VhHostSi si = {sizeof si, 0, 0, 0};
        if (g_vh.lib.get_si(&d->hctx, &si) == VH_CODEC_OK) { // ctx->si of the guest decoder (decoder_get_si reads it)
            vh_wr32(ctx, p + L->si + 4, si.w);
            vh_wr32(ctx, p + L->si + 8, si.h);
            vh_wr32(ctx, p + L->si + 12, si.is_kf);
        }
        if (r != VH_CODEC_OK && d->err_logs++ < 8)
            fprintf(stderr, "[vp9host] decoder 0x%llx: decode of %u bytes -> error %d (%s)\n", (unsigned long long)p,
                    size, r, g_vh.lib.detail ? (g_vh.lib.detail(&d->hctx) ? g_vh.lib.detail(&d->hctx) : "-") : "-");
    } else if (d->backend == 2 && !vh_rd32(ctx, p + L->si + 8)) { // libvpx fills si from the first keyframe only
        vh_wr32(ctx, p + L->si + 4, d->kf.w);
        vh_wr32(ctx, p + L->si + 8, d->kf.h);
        vh_wr32(ctx, p + L->si + 12, 1);
    }
    const uint64_t dt = vh_now_ns() - t0;
    d->decodes++;
    d->ns_total += dt;
    d->ns_window += dt;
    d->frames_window++;
    if (dt > d->ns_max) d->ns_max = dt;
    if (g_vh.stats && d->frames_window >= 300) vh_stats_line(d, "window");
    ctx->rax = (uint32_t)r;
    SHIM_RETURN();
}

void nps5_vp9host_get_frame(GuestContext *ctx) {
    VhDec *d = vh_enabled() ? vh_find(ctx->rdi) : NULL;
    if (!d) {
        const uint64_t priv = ctx->rdi;
        vh_call_body(ctx, "nps5_vp9host_get_frame", &g_vh.body_get_frame, &g_vh.g_get_frame);
        if (ctx->rax && vh_movie_on() && vh_g2h(ctx, ctx->rax, sizeof(VhGuestImg)))
            vh_movie_note(priv, vh_rd32(ctx, ctx->rax + offsetof(VhGuestImg, d_w)),
                          vh_rd32(ctx, ctx->rax + offsetof(VhGuestImg, d_h)));
        if (g_vh.guest_stats && !g_vh.on && ctx->rax && vh_g2h(ctx, ctx->rax, sizeof(VhGuestImg))) {
            pthread_mutex_lock(&g_gstat_mu);
            VhGuestStat *g = vh_gstat(priv, 0);
            if (g) {
                g->shown++;
                g->w = vh_rd32(ctx, ctx->rax + offsetof(VhGuestImg, d_w));
                g->h = vh_rd32(ctx, ctx->rax + offsetof(VhGuestImg, d_h));
            }
            pthread_mutex_unlock(&g_gstat_mu);
        }
        SHIM_RETURN();
    }
    ctx->rax = 0;
    if (d->backend == 2) { // VideoToolbox: the frame vh_vt_packet filled, once
        if (!d->vt_avail) SHIM_RETURN();
        d->vt_avail = 0;
        const uint64_t gi = d->gpriv + g_vh.L.img;
        memcpy(NPS5_G2H(ctx, gi), &d->vt_img, sizeof d->vt_img);
        if (!d->out_frames++ || d->vt_img.d_w != d->w || d->vt_img.d_h != d->h) {
            d->w = d->vt_img.d_w;
            d->h = d->vt_img.d_h;
            fprintf(stderr, "[vp9host] decoder 0x%llx: frame %ux%u fmt 0x102 strides %d/%d/%d (VideoToolbox)\n",
                    (unsigned long long)d->gpriv, d->w, d->h, d->vt_img.stride[0], d->vt_img.stride[1],
                    d->vt_img.stride[2]);
        }
        vh_movie_note(d->gpriv, d->vt_img.d_w, d->vt_img.d_h);
        ctx->rax = gi;
        SHIM_RETURN();
    }
    if (!d->hinit) SHIM_RETURN();
    const void *iter = NULL; // the guest's VP9 decoder ignores the caller's iterator and never writes it
    const VhHostImg *img = g_vh.lib.get_frame(&d->hctx, &iter);
    if (!img) SHIM_RETURN();
    const VhLayout *L = &g_vh.L;
    const uint64_t gimg = d->gpriv + L->img;
    VhGuestImg gi;
    memset(&gi, 0, sizeof gi);
    gi.fmt = img->fmt;
    gi.cs = img->cs;
    gi.range = img->range;
    vh_img_wh_111(img->stride[0], (img->fmt & 0x800) != 0, img->d_h, &gi.w, &gi.h);
    gi.bit_depth = img->bit_depth;
    gi.d_w = img->d_w;
    gi.d_h = img->d_h;
    gi.r_w = img->r_w;
    gi.r_h = img->r_h;
    gi.x_chroma_shift = img->x_chroma_shift;
    gi.y_chroma_shift = img->y_chroma_shift;
    for (int i = 0; i < 4; i++) {
        gi.stride[i] = img->stride[i];
        if (img->planes[i] && !(gi.planes[i] = vh_h2g(ctx, img->planes[i]))) {
            if (d->fb_errors++ < 4)
                fprintf(stderr, "[vp9host] decoder 0x%llx: plane %d is not in guest memory: frame dropped\n",
                        (unsigned long long)d->gpriv, i);
            SHIM_RETURN();
        }
    }
    gi.bps = img->bps;
    gi.user_priv = vh_rd64(ctx, d->gpriv + L->user_priv);
    gi.img_data = vh_h2g(ctx, img->img_data);
    gi.img_data_owner = img->img_data_owner;
    gi.self_allocd = img->self_allocd;
    const VhFb *f = (const VhFb *)img->fb_priv;
    gi.fb_priv =
        (f >= d->fb && f < d->fb + VH_MAX_FB) ? f->gfb_priv : 0; // the guest callback's fb->priv, as libvpx gives it
    memcpy(NPS5_G2H(ctx, gimg), &gi, sizeof gi);
    if (!d->out_frames++ || img->d_w != d->w || img->d_h != d->h) {
        d->w = img->d_w;
        d->h = img->d_h;
        fprintf(stderr, "[vp9host] decoder 0x%llx: frame %ux%u fmt 0x%x strides %d/%d/%d\n",
                (unsigned long long)d->gpriv, img->d_w, img->d_h, (unsigned)img->fmt, img->stride[0], img->stride[1],
                img->stride[2]);
    }
    vh_movie_note(d->gpriv, img->d_w, img->d_h);
    ctx->rax = gimg;
    SHIM_RETURN();
}
