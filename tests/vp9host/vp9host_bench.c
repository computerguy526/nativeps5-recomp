// Offline cost of [vp9host] (tools/vp9host_bench.sh): synthetic 1080p and 4K VP9 clips (encoded here with the host
// libvpx, good quality, 4 tile columns at 4K, a target bitrate typical of game movies) decoded by the host libvpx
// directly with 1..8 threads, and through the nps5_vp9host shims (guest frame-buffer callbacks, image fill) with the
// default thread cap, and through the shims on VideoToolbox (NPS5_RY_VP9_HOST=vt, decode + copy into the guest frame
// buffer). Prints wall ms/frame and CPU ms/frame (all threads of this process; VideoToolbox's decoder runs in a system
// service and its time is not in the CPU column). No game data.
//   vp9host_bench [frames]
#include "nps5_vp9host.c"

#include <sys/mman.h>
#include <sys/resource.h>
#include <vpx/vp8cx.h>
#include <vpx/vp8dx.h>
#include <vpx/vpx_decoder.h>
#include <vpx/vpx_encoder.h>

// ---- minimal stand-ins (as in vp9host_unit.c): guest heap in an arena, the title's frame-buffer callbacks ----
#define ARENA (4ULL << 30)
static GuestContext *C;
#define H(g) ((uint8_t *)C->mem_base + (g))
static uint64_t bump = 0x200000;
static uint64_t galloc(uint64_t n, uint64_t a) {
    bump = (bump + a - 1) & ~(a - 1);
    const uint64_t r = bump;
    bump += (n + 63) & ~63ULL;
    return r;
}
uint64_t nps5_libc_memalign(GuestContext *ctx, uint64_t align, uint64_t size) {
    (void)ctx;
    return galloc(size ? size : 1, align < 16 ? 16 : align);
}
void nps5_libc_free(GuestContext *ctx, uint64_t p) {
    (void)ctx;
    (void)p;
}
#define FAKE_GET 0x5000010ULL
#define FAKE_REL 0x5000020ULL
uint64_t nps5_libc_call_guest(GuestContext *ctx, uint64_t fn, uint64_t a0, uint64_t a1, uint64_t a2, uint64_t a3) {
    (void)ctx;
    (void)a3;
    if (fn == FAKE_GET) {
        const uint32_t count = *(uint32_t *)H(a0);
        const uint64_t ents = *(uint64_t *)H(a0 + 8);
        uint32_t i = 0;
        while (i < count && *(uint32_t *)H(ents + 24 * i + 16))
            i++;
        if (i == count) return 0xffffffffu;
        const uint64_t e = ents + 24 * i;
        if (*(uint64_t *)H(e + 8) < a1) {
            const uint64_t d = galloc(a1, 16);
            memset(H(d), 0, a1);
            *(uint64_t *)H(e) = d;
            *(uint64_t *)H(e + 8) = a1;
        }
        *(uint64_t *)H(a2) = *(uint64_t *)H(e);
        *(uint64_t *)H(a2 + 8) = *(uint64_t *)H(e + 8);
        *(uint64_t *)H(a2 + 16) = e;
        *(uint32_t *)H(e + 16) = 1;
        return 0;
    }
    if (fn == FAKE_REL) {
        const uint64_t e = *(uint64_t *)H(a1 + 16);
        if (e) *(uint32_t *)H(e + 16) = 0;
    }
    return 0;
}
void *nps5_repl_wrap_body(const char *shim, uint64_t *guest) {
    (void)shim;
    (void)guest;
    return NULL;
}
bool nps5_repl_param(const char *key, uint64_t *out) {
    if (!strcmp(key, "vp9host.libvpx")) {
        *out = 0x10b00;
        return true;
    }
    if (!strcmp(key, "vp9host.cfg_size")) {
        *out = 0x30;
        return true;
    }
    return false;
}

typedef struct {
    uint8_t *d;
    size_t n;
} Pkt;
static double now_ms(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1e3 + t.tv_nsec / 1e6;
}
static double cpu_ms(void) {
    struct rusage u;
    getrusage(RUSAGE_SELF, &u);
    return u.ru_utime.tv_sec * 1e3 + u.ru_utime.tv_usec / 1e3 + u.ru_stime.tv_sec * 1e3 + u.ru_stime.tv_usec / 1e3;
}

static int encode(int w, int h, int frames, unsigned kbps, int tiles_log2, Pkt *out) {
    vpx_codec_enc_cfg_t cfg;
    vpx_codec_enc_config_default(vpx_codec_vp9_cx(), &cfg, 0);
    cfg.g_w = (unsigned)w;
    cfg.g_h = (unsigned)h;
    cfg.g_timebase.num = 1;
    cfg.g_timebase.den = 30;
    cfg.rc_target_bitrate = kbps;
    cfg.g_lag_in_frames = 0;
    cfg.kf_max_dist = 120;
    cfg.g_threads = 8;
    vpx_codec_ctx_t e;
    if (vpx_codec_enc_init(&e, vpx_codec_vp9_cx(), &cfg, 0)) return 0;
    vpx_codec_control(&e, VP8E_SET_CPUUSED, 5);
    vpx_codec_control(&e, VP9E_SET_TILE_COLUMNS, tiles_log2);
    vpx_codec_control(&e, VP9E_SET_ROW_MT, 1);
    vpx_image_t *img = vpx_img_alloc(NULL, VPX_IMG_FMT_I420, (unsigned)w, (unsigned)h, 32);
    uint32_t r = 1;
    int n = 0;
    for (int f = 0; f <= frames; f++) {
        if (f < frames)
            for (int p = 0; p < 3; p++) {
                const int pw = p ? w / 2 : w, ph = p ? h / 2 : h, s = p ? 2 : 1;
                for (int y = 0; y < ph; y++) {
                    uint8_t *row = img->planes[p] + (size_t)y * (size_t)img->stride[p];
                    for (int x = 0; x < pw; x++) {
                        r = r * 1664525u + 1013904223u;
                        // smooth panning gradients, a moving textured disc, fine grain: film-like enough to keep every tool busy
                        const int X = x * s + f * 6, Y = y * s + f * 2;
                        const int dx = x * s - (w / 3 + f * 9), dy = y * s - h / 2;
                        const int disc = dx * dx + dy * dy < (h / 4) * (h / 4) ? (((X / 7) ^ (Y / 5)) & 31) * 3 : 0;
                        row[x] = (uint8_t)((((X * 3 + Y * 2) >> 3) + disc + (int)(r >> 29) + p * 40) & 255);
                    }
                }
            }
        if (vpx_codec_encode(&e, f < frames ? img : NULL, f, 1, 0, VPX_DL_GOOD_QUALITY)) return 0;
        const vpx_codec_cx_pkt_t *pk;
        vpx_codec_iter_t it = NULL;
        while ((pk = vpx_codec_get_cx_data(&e, &it)))
            if (pk->kind == VPX_CODEC_CX_FRAME_PKT && n < 512) {
                out[n].d = malloc(pk->data.frame.sz);
                memcpy(out[n].d, pk->data.frame.buf, pk->data.frame.sz);
                out[n].n = pk->data.frame.sz;
                n++;
            }
    }
    vpx_img_free(img);
    vpx_codec_destroy(&e);
    return n;
}

static void direct(const Pkt *p, int n, unsigned threads, double *wall, double *cpu) {
    vpx_codec_ctx_t d;
    vpx_codec_dec_cfg_t cfg = {threads, 0, 0};
    vpx_codec_dec_init(&d, vpx_codec_vp9_dx(), &cfg, 0);
    vpx_codec_control(&d, VP9D_SET_ROW_MT, 1);
    vpx_codec_control(&d, VP9D_SET_LOOP_FILTER_OPT, 1);
    const double t0 = now_ms(), c0 = cpu_ms();
    for (int i = 0; i < n; i++) {
        vpx_codec_decode(&d, p[i].d, (unsigned)p[i].n, NULL, 0);
        vpx_codec_iter_t it = NULL;
        vpx_codec_get_frame(&d, &it);
    }
    *wall = (now_ms() - t0) / n;
    *cpu = (cpu_ms() - c0) / n;
    vpx_codec_destroy(&d);
}

static void shim(const Pkt *p, int n, int vt, double *wall, double *cpu) {
    g_vh.vt = vt;
    const uint64_t gctx = galloc(0x38, 16), cfg = galloc(48, 16), lst = galloc(16, 16), ents = galloc(16 * 24, 16),
                   iter = galloc(8, 8);
    memset(H(gctx), 0, 0x38);
    memset(H(cfg), 0, 48);
    memset(H(ents), 0, 16 * 24);
    *(uint32_t *)H(cfg) = 16;
    *(uint32_t *)H(lst) = 16;
    *(uint64_t *)H(lst + 8) = ents;
    *(uint64_t *)H(gctx + 0x20) = 0x80000;
    *(uint64_t *)H(gctx + 0x28) = cfg;
    uint64_t rsp0 = C->rsp;
    C->rdi = gctx;
    nps5_vp9host_init(C);
    C->rsp = rsp0;
    const uint64_t priv = *(uint64_t *)H(gctx + 0x30);
    *(uint32_t *)H(priv + 0x218) = 1;
    *(uint32_t *)H(priv + 0x21c) = 1;
    *(uint64_t *)H(priv + 0x200) = FAKE_GET;
    *(uint64_t *)H(priv + 0x208) = FAKE_REL;
    *(uint64_t *)H(priv + 0x1f8) = lst;
    uint64_t *gd = malloc(sizeof(uint64_t) * (size_t)n);
    for (int i = 0; i < n; i++) {
        gd[i] = galloc(p[i].n, 16);
        memcpy(H(gd[i]), p[i].d, p[i].n);
    }
    const double t0 = now_ms(), c0 = cpu_ms();
    for (int i = 0; i < n; i++) {
        C->rdi = priv;
        C->rsi = gd[i];
        C->rdx = p[i].n;
        C->rcx = 0;
        C->r8 = 0;
        nps5_vp9host_decode(C);
        C->rsp = rsp0;
        C->rdi = priv;
        C->rsi = iter;
        nps5_vp9host_get_frame(C);
        C->rsp = rsp0;
    }
    *wall = (now_ms() - t0) / n;
    *cpu = (cpu_ms() - c0) / n;
    C->rdi = priv;
    nps5_vp9host_destroy(C);
    C->rsp = rsp0;
    free(gd);
}

int main(int argc, char **argv) {
    const int frames = argc > 1 ? atoi(argv[1]) : 60;
    void *arena = mmap(NULL, ARENA, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    C = calloc(1, sizeof(GuestContext));
    C->mem_base = arena;
    C->mem_size = ARENA;
    C->rsp = 0x100000 - 8;
    setenv("NPS5_RY_VP9_HOST", "1", 1);
    setenv("NPS5_RY_VP9_STATS", "0", 1);
    static const struct {
        const char *name;
        int w, h;
        unsigned kbps;
        int tiles;
    } R[] = {{"1080p", 1920, 1080, 8000, 2}, {"4K", 3840, 2160, 25000, 2}};
    static Pkt pk[512];
    printf("%-6s %8s | %-58s | %-16s | %s\n", "clip", "Mbit/s", "direct libvpx ms/frame wall (cpu) by threads 1 2 4 8",
           "shim, libvpx", "shim, VideoToolbox");
    for (int r = 0; r < 2; r++) {
        const int n = encode(R[r].w, R[r].h, frames, R[r].kbps, R[r].tiles, pk);
        size_t bytes = 0;
        for (int i = 0; i < n; i++)
            bytes += pk[i].n;
        printf("%-6s %8.1f |", R[r].name, (double)bytes * 8.0 / ((double)n / 30.0) / 1e6);
        const unsigned th[4] = {1, 2, 4, 8};
        for (int t = 0; t < 4; t++) {
            double w, c;
            direct(pk, n, th[t], &w, &c);
            printf(" %6.2f (%5.2f)", w, c);
        }
        double w, c;
        shim(pk, n, 0, &w, &c);
        printf(" | %6.2f (%5.2f)", w, c);
        if (vh_vt_supported()) {
            shim(pk, n, 1, &w, &c);
            printf(" | %6.2f (%5.2f)\n", w, c);
        } else {
            printf(" | no VP9 hardware decoder\n");
        }
        for (int i = 0; i < n; i++)
            free(pk[i].d);
    }
    return 0;
}
