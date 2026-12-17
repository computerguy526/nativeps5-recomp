// SPDX-License-Identifier: GPL-2.0-or-later
//
// Host test of package-backed files (kernel/vfs/nps5_pkgref.h, manifest format "nps5pkgref/1" of the segfile layer):
// a stub <name>.nps5seg/manifest.json {format, total_size, pkg_path} must read exactly like the file the helper serves,
// through ps4_vfs open / read / pread / lseek / fstat / stat / mmap copy-in, the AMPR worker and directory listings.
// Synthetic data only. Modes:
//   pkgref_unit fake <fake_pkgfsd.py>        a script speaking protocol v1 (tests/pkgref/fake_pkgfsd.py); always runs
//   pkgref_unit real <nps5-pkgfsd> <dir>     the real helper on a package built by `nps5-pkgfsd make-fixture` (skipped
//                                            by the caller when the binary is not there)
#include <assert.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/uio.h>
#include <time.h>
#include <sys/wait.h>
#include <unistd.h>

#include "recomp_context.h"
#include "ps4_aio.h"
#include "ps4_vfs.h"
#include "nps5_segfile.h"
#include "nps5_pkgref.h"
#include "avplayer_segio.h"
#include "nps5_log.h"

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

ssize_t ps4_vfs_read(int fd, void *buf, size_t count);
ssize_t ps4_vfs_pread(int fd, void *buf, size_t count, off_t offset);
off_t ps4_vfs_lseek(int fd, off_t offset, int whence);
int ps4_vfs_fstat(int fd, struct stat *st);
int ps4_vfs_stat(const char *guest_path, struct stat *st);
int ps4_vfs_open(const char *guest_path, int host_flags, mode_t mode);
int ps4_vfs_close(int fd);
void *ps4_vfs_mmap(void *addr, size_t len, int prot, int flags, int fd, off_t offset);

#define SHIM(n) void shim_##n(GuestContext *)
SHIM(sceKernelOpen);
SHIM(sceKernelClose);
SHIM(sceKernelGetdents);
SHIM(sceKernelAprResolveFilepathsToIdsAndFileSizes);
SHIM(sceAmprAprCommandBufferConstructor);
SHIM(sceAmprCommandBufferSetBuffer);
SHIM(sceAmprAprCommandBufferReadFile);
SHIM(sceKernelAprSubmitCommandBufferAndGetResult);
SHIM(sceKernelAprWaitCommandBuffer);

#define ARENA (64ULL << 20)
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
        assert(C->rsp == rsp0 + 8);                                                                                    \
        C->rsp = rsp0;                                                                                                 \
    } while (0)
#define RAX32 ((uint32_t)C->rax)
static uint64_t bump = 0x100000;
static uint64_t galloc(size_t n) {
    uint64_t r = bump;
    bump += (n + 63) & ~63ULL;
    assert(bump < ARENA);
    return r;
}
static uint64_t gstr(const char *s) {
    uint64_t r = galloc(strlen(s) + 1);
    strcpy((char *)H(r), s);
    return r;
}
static void reset(void) {
    C->rdi = C->rsi = C->rdx = C->rcx = C->r8 = C->r9 = 0;
    C->rax = 0;
}

static uint64_t rng = 0x9E3779B97F4A7C15ull;
static uint64_t rnd(void) {
    rng ^= rng << 13;
    rng ^= rng >> 7;
    rng ^= rng << 17;
    return rng;
}

// ---- the files the helper serves --------------------------------------------------------------------------------
#define BIG 300007u
#define SMALL 10u
#define MAXRD 65536u
static const char *g_root;
static int g_real; // real helper on a make-fixture package

static uint8_t pat(unsigned seed, uint64_t i) {
    return (uint8_t)((((i * 2654435761ull) >> 13) ^ seed ^ (i >> 9)) & 255);
}
static uint8_t fixture_a(uint64_t i) { return (uint8_t)(((uint32_t)i * 2654435761u) >> 24); }
static uint8_t fixture_b(uint64_t i) { return (uint8_t)"synthetic fixture text. "[i % 24]; }

static void write_file(const char *p, const void *b, size_t n) {
    FILE *f = fopen(p, "wb");
    assert(f);
    if (n) assert(fwrite(b, 1, n, f) == n);
    fclose(f);
}

static void make_stub(const char *name, const char *format, uint64_t size, const char *json_path) {
    char sd[1024], p[1100];
    snprintf(sd, sizeof sd, "%s/Paks/%s.nps5seg", g_root, name);
    mkdir(sd, 0755);
    snprintf(p, sizeof p, "%s/manifest.json", sd);
    FILE *f = fopen(p, "w");
    assert(f);
    fprintf(f, "{\n  \"format\": \"%s\",\n  \"total_size\": %llu,\n  \"pkg_path\": \"%s\"\n}\n", format,
            (unsigned long long)size, json_path);
    fclose(f);
}

// a stub that names its own image ("pkg": a content add-on's package / .ffpkg)
static void make_stub_image(const char *name, uint64_t size, const char *json_path, const char *image) {
    char sd[1024], p[1100];
    snprintf(sd, sizeof sd, "%s/Paks/%s.nps5seg", g_root, name);
    mkdir(sd, 0755);
    snprintf(p, sizeof p, "%s/manifest.json", sd);
    FILE *f = fopen(p, "w");
    assert(f);
    fprintf(
        f,
        "{\n  \"format\": \"nps5pkgref/1\",\n  \"total_size\": %llu,\n  \"pkg_path\": \"%s\",\n  \"pkg\": \"%s\"\n}\n",
        (unsigned long long)size, json_path, image);
    fclose(f);
}

static int open_ro(const char *g) { return ps4_vfs_open(g, O_RDONLY, 0); }

// expected byte of the file called <name> at <i> (the same function the fake helper uses)
static unsigned seed_of(const char *name) {
    if (!strcmp(name, "big.bin")) return 1;
    if (!strcmp(name, "small.bin")) return 2;
    if (!strcmp(name, "real.bin")) return 3;
    return 9;
}
static uint8_t want_byte(const char *name, uint64_t i) {
    if (g_real) return !strcmp(name, "a.bin") ? fixture_a(i) : fixture_b(i);
    return pat(seed_of(name), i);
}
static int same(const char *name, const uint8_t *b, uint64_t off, size_t n) {
    for (size_t i = 0; i < n; i++)
        if (b[i] != want_byte(name, off + i)) return 0;
    return 1;
}

static int list_type(const char *gdir, const char *name, int *count_of_name) {
    reset();
    C->rdi = gstr(gdir);
    C->rsi = O_RDONLY | 0x20000 /* O_DIRECTORY */;
    CALL(shim_sceKernelOpen);
    const int fd = (int)C->rax;
    CHECK(fd >= 0);
    const uint64_t buf = galloc(65536);
    int type = -1, cnt = 0;
    for (;;) {
        reset();
        C->rdi = fd;
        C->rsi = buf;
        C->rdx = 65536;
        CALL(shim_sceKernelGetdents);
        const int n = (int)C->rax;
        if (n <= 0) break;
        for (int o = 0; o < n;) {
            const uint8_t *e = H(buf + o);
            const uint16_t reclen = *(const uint16_t *)(e + 4);
            char nm[256];
            memcpy(nm, e + 8, e[7]);
            nm[e[7]] = 0;
            if (!strcmp(nm, name)) {
                type = e[6];
                cnt++;
            }
            o += reclen;
        }
    }
    reset();
    C->rdi = fd;
    CALL(shim_sceKernelClose);
    if (count_of_name) *count_of_name = cnt;
    return type;
}

static void set_env(const char *k, const char *v) {
    if (v)
        setenv(k, v, 1);
    else
        unsetenv(k);
}

static const char *g_helper;
static char g_pidfile[1100], g_arglog[1100];

static void use_helper(int on, int procs) {
    nps5_segfile_reset(); // also ends the helpers
    set_env("NPS5_PKG", on ? "/nonexistent/synthetic.pkg" : NULL);
    set_env("NPS5_PKGFSD", on ? g_helper : NULL);
    char n[16];
    snprintf(n, sizeof n, "%d", procs);
    set_env("NPS5_PKGFSD_PROCS", n);
}

// ---- tests -------------------------------------------------------------------------------------------------------
static void test_gating_off(void) {
    struct stat st;
    use_helper(0, 2);
    CHECK(ps4_vfs_stat("/app0/Paks/big.bin", &st) == -1 && errno == ENOENT);
    CHECK(open_ro("/app0/Paks/big.bin") == -1);
    int cnt = 0;
    CHECK(list_type("/app0/Paks", "big.bin", &cnt) == -1); // not listed as a file
    CHECK(list_type("/app0/Paks", "big.bin.nps5seg", &cnt) != -1); // the directory shows as itself
    set_env("NPS5_PKG", "/nonexistent/synthetic.pkg"); // only one of the two is not enough
    nps5_segfile_reset();
    CHECK(ps4_vfs_stat("/app0/Paks/big.bin", &st) == -1);
    set_env("NPS5_PKG", NULL);
    set_env("NPS5_PKGFSD", g_helper);
    nps5_segfile_reset();
    CHECK(ps4_vfs_stat("/app0/Paks/big.bin", &st) == -1);
    printf("pkgref: gating off ok\n");
}

static void test_basic(const char *name, uint64_t size) {
    char g[300];
    snprintf(g, sizeof g, "/app0/Paks/%s", name);
    struct stat st;
    CHECK(ps4_vfs_stat(g, &st) == 0 && S_ISREG(st.st_mode) && (uint64_t)st.st_size == size);
    int fd = open_ro(g);
    CHECK(fd >= PS4_VFS_VIRTUAL_FD_BASE);
    CHECK(ps4_vfs_fstat(fd, &st) == 0 && (uint64_t)st.st_size == size);
    uint8_t *b = malloc(size + 4 * MAXRD + 1000);
    // sequential read in odd chunks, some across the helper's max_read
    size_t got = 0;
    for (;;) {
        const size_t want = 1 + rnd() % (3 * MAXRD);
        const ssize_t r = ps4_vfs_read(fd, b + got, want);
        CHECK(r >= 0);
        if (r <= 0) break;
        CHECK((size_t)r == want || got + (size_t)r == size);
        got += (size_t)r;
    }
    CHECK(got == size && same(name, b, 0, size));
    CHECK(ps4_vfs_read(fd, b, 10) == 0);
    // preads: at 0, mid, across the max_read boundary, at EOF, past EOF
    if (size > 2 * MAXRD + 100) {
        CHECK(ps4_vfs_pread(fd, b, 100, 0) == 100 && same(name, b, 0, 100));
        CHECK(ps4_vfs_pread(fd, b, 5000, size / 2) == 5000 && same(name, b, size / 2, 5000));
        CHECK(ps4_vfs_pread(fd, b, 10, MAXRD - 3) == 10 && same(name, b, MAXRD - 3, 10)); // across the boundary
        if (size > 4 * MAXRD + 100)
            CHECK(ps4_vfs_pread(fd, b, 3 * MAXRD + 7, MAXRD - 5) == (ssize_t)(3 * MAXRD + 7) &&
                  same(name, b, MAXRD - 5, 3 * MAXRD + 7)); // several round trips
        CHECK(ps4_vfs_pread(fd, b, 1, MAXRD) == 1 && same(name, b, MAXRD, 1));
    }
    if (size >= 10) CHECK(ps4_vfs_pread(fd, b, 100, size - 10) == 10 && same(name, b, size - 10, 10)); // clamped at EOF
    CHECK(ps4_vfs_pread(fd, b, 100, size) == 0);
    CHECK(ps4_vfs_pread(fd, b, 100, size + 5000) == 0);
    if (size >= 3) {
        CHECK(ps4_vfs_lseek(fd, -3, SEEK_END) == (off_t)size - 3);
        CHECK(ps4_vfs_read(fd, b, 100) == 3 && same(name, b, size - 3, 3));
    }
    // mmap copy-in, unaligned range, and one running past EOF (zero tail)
    if (size > 3 * 4096) {
        uint8_t *m = ps4_vfs_mmap(NULL, 2 * MAXRD, PROT_READ, MAP_PRIVATE, fd, 4096);
        CHECK(m != MAP_FAILED && same(name, m, 4096, 2 * MAXRD));
        if (m != MAP_FAILED) munmap(m, 2 * MAXRD);
        const size_t ml = 3 * 4096;
        m = ps4_vfs_mmap(NULL, ml, PROT_READ, MAP_PRIVATE, fd, (off_t)(size - 4096));
        CHECK(m != MAP_FAILED && same(name, m, size - 4096, 4096) && m[4096] == 0 && m[ml - 1] == 0);
        if (m != MAP_FAILED) munmap(m, ml);
    }
    CHECK(ps4_vfs_close(fd) == 0);
    free(b);
}

// AvPlayer's movie I/O (modules/libSceAvPlayer/avplayer_segio.h) over the same package-backed file: FFmpeg-style
// sequential reads, seeks (SET/CUR/END/size query) and the end of the file; a plain host file is not taken.
static void test_segio(const char *name, uint64_t size) {
    char h[1100];
    snprintf(h, sizeof h, "%s/Paks/%s", g_root, name);
    nps5_segio *s = nps5_segio_open(h);
    CHECK(s != NULL);
    if (!s) return;
    CHECK(nps5_segio_size(s) == size && nps5_segio_seek(s, 0, NPS5_SEGIO_SIZE) == (int64_t)size);
    uint8_t *b = malloc(size + 70000);
    uint64_t got = 0;
    for (;;) {
        const int r = nps5_segio_read(s, b + got, 1 + (int)(rnd() % 70000));
        CHECK(r >= 0);
        if (r <= 0) break;
        got += (uint64_t)r;
    }
    CHECK(got == size && same(name, b, 0, size));
    CHECK(nps5_segio_read(s, b, 10) == 0);
    if (size > 1000) {
        CHECK(nps5_segio_seek(s, (int64_t)size / 2, SEEK_SET) == (int64_t)size / 2);
        CHECK(nps5_segio_read(s, b, 100) == 100 && same(name, b, size / 2, 100));
        CHECK(nps5_segio_seek(s, -50, SEEK_CUR) == (int64_t)size / 2 + 50);
        CHECK(nps5_segio_read(s, b, 10) == 10 && same(name, b, size / 2 + 50, 10));
        CHECK(nps5_segio_seek(s, -7, SEEK_END) == (int64_t)size - 7);
        CHECK(nps5_segio_read(s, b, 100) == 7 && same(name, b, size - 7, 7));
    }
    CHECK(nps5_segio_seek(s, -1, SEEK_SET) == -1 && nps5_segio_seek(s, 0, 7) == -1);
    CHECK(nps5_segio_seek(s, (int64_t)size + 10, SEEK_SET) == (int64_t)size + 10 && nps5_segio_read(s, b, 5) == 0);
    nps5_segio_close(s);
    free(b);
    snprintf(h, sizeof h, "%s/Paks/real_plain_for_segio.bin", g_root);
    write_file(h, "plain", 5);
    CHECK(nps5_segio_open(h) == NULL); // a plain file is opened by path, not through the VFS
    unlink(h);
    snprintf(h, sizeof h, "%s/Paks/no_such_movie.mp4", g_root);
    CHECK(nps5_segio_open(h) == NULL);
}

static void test_apr(const char *name, uint64_t size) {
    char g[300];
    snprintf(g, sizeof g, "/app0/Paks/%s", name);
    uint64_t paths = galloc(16), ids = galloc(16), sizes = galloc(16), erridx = galloc(8);
    *(uint64_t *)H(paths) = gstr(g);
    reset();
    C->rdi = paths;
    C->rsi = 1;
    C->rdx = ids;
    C->rcx = sizes;
    C->r8 = erridx;
    CALL(shim_sceKernelAprResolveFilepathsToIdsAndFileSizes);
    CHECK(RAX32 == 0 && *(uint64_t *)H(sizes) == size);
    const uint32_t fid = *(uint32_t *)H(ids);
    uint64_t cb = galloc(0x18), gs = galloc(8), ss = galloc(8), mem = galloc(512);
    reset();
    C->rdi = cb;
    C->rsi = gs;
    C->rdx = ss;
    CALL(shim_sceAmprAprCommandBufferConstructor);
    reset();
    C->rdi = cb;
    C->rsi = mem;
    C->rdx = 512;
    CALL(shim_sceAmprCommandBufferSetBuffer);
    const uint64_t off = size > 200 ? MAXRD - 7 : 0, len = size > 200 ? 2 * MAXRD + 20 : size + 40;
    const uint64_t dst = galloc(len + 64);
    memset(H(dst), 0x55, len + 64);
    uint64_t stack = galloc(256);
    C->rsp = stack + 64;
    *(uint64_t *)H(C->rsp + 8) = off;
    C->rdi = cb;
    C->rsi = gs;
    C->rdx = ss;
    C->rcx = fid;
    C->r8 = dst;
    C->r9 = len;
    CALL(shim_sceAmprAprCommandBufferReadFile);
    uint64_t resp = galloc(8), idp = galloc(8);
    reset();
    C->rdi = cb;
    C->rsi = 0;
    C->rdx = resp;
    C->rcx = idp;
    CALL(shim_sceKernelAprSubmitCommandBufferAndGetResult);
    CHECK(RAX32 == 0);
    reset();
    C->rdi = *(uint32_t *)H(idp);
    CALL(shim_sceKernelAprWaitCommandBuffer);
    CHECK(RAX32 == 0);
    const uint64_t in = off + len > size ? size - off : len;
    CHECK(same(name, H(dst), off, in));
    int z = 1;
    for (uint64_t k = in; k < len; k++)
        if (H(dst)[k]) z = 0;
    CHECK(z && H(dst)[len] == 0x55);
}

typedef struct {
    int fd;
    int bad;
    unsigned seed;
} Th;
static void *reader(void *a) {
    Th *t = a;
    uint64_t r = 0x1234567ull * (t->seed + 1);
    uint8_t *b = malloc(260000);
    for (int i = 0; i < 150; i++) {
        r ^= r << 13, r ^= r >> 7, r ^= r << 17;
        const size_t n = 1 + r % 200000;
        const uint64_t off = (r >> 20) % BIG;
        const ssize_t got = ps4_vfs_pread(t->fd, b, n, (off_t)off);
        const size_t exp = off + n > BIG ? BIG - off : n;
        if (got != (ssize_t)exp || !same("big.bin", b, off, exp)) t->bad++;
    }
    free(b);
    return NULL;
}
static void test_threads(void) {
    use_helper(1, 3);
    const int fd = open_ro("/app0/Paks/big.bin");
    CHECK(fd >= 0);
    Th th[8];
    pthread_t id[8];
    for (int i = 0; i < 8; i++) {
        th[i] = (Th){fd, 0, (unsigned)i};
        pthread_create(&id[i], NULL, reader, &th[i]);
    }
    int bad = 0;
    for (int i = 0; i < 8; i++) {
        pthread_join(id[i], NULL);
        bad += th[i].bad;
    }
    CHECK(bad == 0);
    ps4_vfs_close(fd);
    printf("pkgref: 8 threads x 150 random preads over 3 helpers ok\n");
}

static pid_t last_pid(void) {
    FILE *f = fopen(g_pidfile, "r");
    long p = 0, x;
    while (f && fscanf(f, "%ld", &x) == 1)
        p = x;
    if (f) fclose(f);
    return (pid_t)p;
}
static int count_pids(void) {
    FILE *f = fopen(g_pidfile, "r");
    int n = 0;
    long x;
    while (f && fscanf(f, "%ld", &x) == 1)
        n++;
    if (f) fclose(f);
    return n;
}

static void test_failures(void) {
    uint8_t b[4096];
    // an err reply is EIO and the helper stays up
    use_helper(1, 1);
    int fd = open_ro("/app0/Paks/err.bin");
    CHECK(fd >= 0);
    errno = 0;
    CHECK(ps4_vfs_pread(fd, b, 100, 0) == -1 && errno == EIO);
    CHECK(ps4_vfs_pread(fd, b, 100, 0) == -1 && errno == EIO);
    ps4_vfs_close(fd);
    fd = open_ro("/app0/Paks/small.bin");
    CHECK(fd >= 0 && ps4_vfs_pread(fd, b, 100, 0) == (ssize_t)SMALL && same("small.bin", b, 0, SMALL));
    ps4_vfs_close(fd);
    // size mismatch, unknown file: refused
    struct stat st;
    CHECK(ps4_vfs_stat("/app0/Paks/lie.bin", &st) == -1);
    CHECK(ps4_vfs_stat("/app0/Paks/missing.bin", &st) == -1);
    // a count beyond what was asked is EIO, not a buffer overrun
    use_helper(1, 1);
    fd = open_ro("/app0/Paks/endless.bin");
    CHECK(fd >= 0);
    CHECK(ps4_vfs_pread(fd, b, 100, 0) == -1 && errno == EIO);
    CHECK(ps4_vfs_pread(fd, b, 100, 0) == -1 && errno == EIO); // restarted once, same lie, EIO again
    ps4_vfs_close(fd);
    printf("pkgref: err reply / size mismatch / unknown file / oversized count ok\n");

    // helper killed while idle: the request never reached it, so it is repeated once on the restarted helper (which
    // learns the file id again with `open`: FAKE_SHUFFLE gives every process other ids); killed again: permanent EIO
    unlink(g_pidfile);
    set_env("FAKE_SHUFFLE", "1");
    use_helper(1, 1);
    fd = open_ro("/app0/Paks/big.bin");
    CHECK(fd >= 0 && ps4_vfs_pread(fd, b, 100, 5) == 100 && same("big.bin", b, 5, 100));
    CHECK(count_pids() == 1);
    kill(last_pid(), SIGKILL);
    usleep(150000);
    CHECK(ps4_vfs_pread(fd, b, 100, 5) == 100 && same("big.bin", b, 5, 100)); // transparent restart, ids re-learned
    CHECK(count_pids() == 2);
    kill(last_pid(), SIGKILL);
    usleep(150000);
    CHECK(ps4_vfs_pread(fd, b, 100, 5) == -1 && errno == EIO);
    CHECK(ps4_vfs_pread(fd, b, 100, 5) == -1 && errno == EIO); // no second restart
    CHECK(count_pids() == 2);
    ps4_vfs_close(fd);
    set_env("FAKE_SHUFFLE", NULL);
    printf("pkgref: helper killed -> repeated on one restart (ids re-opened), then permanent EIO ok\n");

    // with a pool of 2, one dead helper does not stop the other one
    unlink(g_pidfile);
    use_helper(1, 2);
    fd = open_ro("/app0/Paks/big.bin");
    CHECK(fd >= 0 && ps4_vfs_pread(fd, b, 100, 5) == 100);
    kill(last_pid(), SIGKILL);
    usleep(150000);
    int okc = 0;
    for (int i = 0; i < 6; i++)
        okc += ps4_vfs_pread(fd, b, 100, 5) == 100;
    CHECK(okc >= 4);
    ps4_vfs_close(fd);
    // the helper process gets the package, cache arguments
    CHECK(access(g_arglog, F_OK) == 0);
}

// A hung helper: the read is EIO after NPS5_PKGFSD_TIMEOUT_SEC, the helper is killed and restarted for the next read.
// A helper that dies in the middle of a reply: EIO for that read (not repeated: the request may be what kills it).
static void test_hang_and_die(void) {
    uint8_t b[4096];
    unlink(g_pidfile);
    set_env("NPS5_PKGFSD_TIMEOUT_SEC", "1");
    use_helper(1, 1);
    int fd = open_ro("/app0/Paks/hang.bin");
    CHECK(fd >= 0);
    struct timespec t0, t1;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    errno = 0;
    CHECK(ps4_vfs_pread(fd, b, 100, 0) == -1 && errno == EIO);
    clock_gettime(CLOCK_MONOTONIC, &t1);
    const double dt = (double)(t1.tv_sec - t0.tv_sec) + (double)(t1.tv_nsec - t0.tv_nsec) * 1e-9;
    CHECK(dt > 0.8 && dt < 5.0);
    const pid_t hung = last_pid();
    CHECK(hung > 0 && kill(hung, 0) == -1 && errno == ESRCH); // killed and reaped
    ps4_vfs_close(fd);
    fd = open_ro("/app0/Paks/small.bin"); // the restarted helper serves the other files
    CHECK(fd >= 0 && ps4_vfs_pread(fd, b, 100, 0) == (ssize_t)SMALL && same("small.bin", b, 0, SMALL));
    CHECK(count_pids() == 2);
    ps4_vfs_close(fd);
    set_env("NPS5_PKGFSD_TIMEOUT_SEC", NULL);

    unlink(g_pidfile);
    use_helper(1, 1);
    fd = open_ro("/app0/Paks/die.bin");
    CHECK(fd >= 0);
    CHECK(ps4_vfs_pread(fd, b, 1000, 0) == -1 && errno == EIO);
    CHECK(count_pids() == 1); // not repeated within the call
    ps4_vfs_close(fd);
    fd = open_ro("/app0/Paks/small.bin");
    CHECK(fd >= 0 && ps4_vfs_pread(fd, b, 100, 0) == (ssize_t)SMALL && same("small.bin", b, 0, SMALL));
    CHECK(count_pids() == 2);
    ps4_vfs_close(fd);
    printf("pkgref: hung helper -> EIO after the timeout, killed, restarted; death mid-reply -> EIO ok\n");
}

// pread(2) semantics: an error after some bytes is a short count, an error at the first byte is -1/EIO; zero length,
// offsets at/after the end, offsets beyond 2^63 and lengths that overflow.
static void test_partial_and_edges(void) {
    uint8_t *b = malloc(4 * MAXRD);
    set_env("FAKE_ERR_AFTER", "200000");
    use_helper(1, 1);
    char host[1200];
    snprintf(host, sizeof host, "%s/Paks/big.bin", g_root);
    nps5_segfile *f = nps5_segfile_lookup(host);
    CHECK(f != NULL);
    // round trips of MAXRD at 200000-MAXRD-10 and 199990 succeed, the third (at >= 200000) fails: a short count
    CHECK(nps5_segfile_pread(f, b, 3 * MAXRD, 200000 - MAXRD - 10, NULL) == (ssize_t)(2 * MAXRD) &&
          same("big.bin", b, 200000 - MAXRD - 10, 2 * MAXRD));
    errno = 0;
    CHECK(nps5_segfile_pread(f, b, 100, 200000, NULL) == -1 && errno == EIO);
    int fd = open_ro("/app0/Paks/big.bin");
    CHECK(fd >= 0 && ps4_vfs_pread(fd, b, 3 * MAXRD, 199000) == (ssize_t)MAXRD && same("big.bin", b, 199000, MAXRD));
    CHECK(ps4_vfs_pread(fd, b, 1000, 200001) == -1 && errno == EIO);
    // an mmap copy-in that fails before the end is refused (no silent zeros)
    errno = 0;
    CHECK(ps4_vfs_mmap(NULL, 3 * MAXRD, PROT_READ, MAP_PRIVATE, fd, 150000) == MAP_FAILED && errno == EIO);
    ps4_vfs_close(fd);
    set_env("FAKE_ERR_AFTER", NULL);
    use_helper(1, 1);
    f = nps5_segfile_lookup(host);
    CHECK(f != NULL);
    CHECK(nps5_segfile_pread(f, b, 0, 5, NULL) == 0);
    CHECK(nps5_segfile_pread(f, b, 100, BIG, NULL) == 0);
    CHECK(nps5_segfile_pread(f, b, 100, (uint64_t)1 << 63, NULL) == 0);
    CHECK(nps5_segfile_pread(f, b, 100, UINT64_MAX, NULL) == 0);
    CHECK(nps5_segfile_pread(f, b, SIZE_MAX, BIG - 7, NULL) == 7 && same("big.bin", b, BIG - 7, 7)); // no overflow
    fd = open_ro("/app0/Paks/big.bin");
    CHECK(fd >= 0);
    errno = 0;
    CHECK(ps4_vfs_pread(fd, b, 10, (off_t)-1) == -1 && errno == EINVAL);
    CHECK(ps4_vfs_pread(fd, b, 0, 5) == 0);
    CHECK(ps4_vfs_pread(fd, b, SIZE_MAX / 2, BIG - 3) == 3 && same("big.bin", b, BIG - 3, 3));
    ps4_vfs_close(fd);
    CHECK(nps5_pkgref_read(0, b, 0, 0) == 0);
    CHECK(nps5_pkgref_read(-1, b, 10, 0) == -1 && errno == EIO);
    CHECK(nps5_pkgref_read(100000, b, 10, 0) == -1 && errno == EIO);
    // protocol v1 is line-based and the helper trims blanks: such paths are refused before any request
    CHECK(nps5_pkgref_open("small.bin\n", SMALL) == -1);
    CHECK(nps5_pkgref_open("a\nread 0 0 10", SMALL) == -1);
    CHECK(nps5_pkgref_open(" small.bin", SMALL) == -1);
    CHECK(nps5_pkgref_open("small.bin ", SMALL) == -1);
    CHECK(nps5_pkgref_open("", SMALL) == -1);
    const int a1 = nps5_pkgref_open("small.bin", SMALL), a2 = nps5_pkgref_open("small.bin", SMALL);
    CHECK(a1 >= 0 && a1 == a2 && nps5_pkgref_open("small.bin", SMALL + 1) == -1);
    free(b);
    printf("pkgref: short read on a failure midway, EIO at the first byte, zero/EOF/2^63/overflow, path rules ok\n");
}

// The copy into the caller's buffer runs with no pkgref lock held: a store that faults into a (write-watch-like)
// handler which waits for another reader must not deadlock with a pool of one helper. The handler here waits until a
// second thread has finished a read through the same, only helper (2 s limit = the old code, which copied under the
// helper's mutex), then opens the page.
static uint8_t *g_prot_page;
static _Atomic int g_in_handler, g_other_done, g_handler_timed_out;
static void segv_wait(int sig, siginfo_t *si, void *uc) {
    (void)sig;
    (void)uc;
    uint8_t *a = (uint8_t *)si->si_addr;
    if (!g_prot_page || a < g_prot_page || a >= g_prot_page + 4096) _exit(99);
    atomic_store(&g_in_handler, 1);
    int i = 0;
    for (; i < 200 && !atomic_load(&g_other_done); i++) {
        struct timespec ts = {0, 10 * 1000 * 1000};
        nanosleep(&ts, NULL);
    }
    if (i == 200) atomic_store(&g_handler_timed_out, 1);
    mprotect(g_prot_page, 4096, PROT_READ | PROT_WRITE);
}
static void *other_reader(void *a) {
    (void)a;
    while (!atomic_load(&g_in_handler))
        usleep(1000);
    uint8_t b[64];
    const int fd = open_ro("/app0/Paks/small.bin");
    const ssize_t r = fd >= 0 ? ps4_vfs_pread(fd, b, 10, 0) : -1;
    if (fd >= 0) ps4_vfs_close(fd);
    if (r == (ssize_t)SMALL) atomic_store(&g_other_done, 1);
    return NULL;
}
static void test_copy_outside_lock(void) {
    use_helper(1, 1);
    const int fd = open_ro("/app0/Paks/big.bin");
    CHECK(fd >= 0);
    { // open small.bin once so the second reader needs no lookup work
        const int f2 = open_ro("/app0/Paks/small.bin");
        if (f2 >= 0) ps4_vfs_close(f2);
    }
    g_prot_page = mmap(NULL, 4096, PROT_READ, MAP_ANON | MAP_PRIVATE, -1, 0);
    CHECK(g_prot_page != MAP_FAILED);
    struct sigaction sa, old;
    memset(&sa, 0, sizeof sa);
    sa.sa_sigaction = segv_wait;
    sa.sa_flags = SA_SIGINFO;
    sigaction(SIGBUS, &sa, &old);
    struct sigaction old2;
    sigaction(SIGSEGV, &sa, &old2);
    pthread_t t;
    pthread_create(&t, NULL, other_reader, NULL);
    const ssize_t r = ps4_vfs_pread(fd, g_prot_page, 4096, 1000);
    pthread_join(t, NULL);
    sigaction(SIGBUS, &old, NULL);
    sigaction(SIGSEGV, &old2, NULL);
    CHECK(r == 4096 && same("big.bin", g_prot_page, 1000, 4096));
    CHECK(atomic_load(&g_other_done) && !atomic_load(&g_handler_timed_out));
    munmap(g_prot_page, 4096);
    g_prot_page = NULL;
    ps4_vfs_close(fd);
    printf("pkgref: the copy into a faulting destination runs without the helper lock ok\n");
}

// The helper inherits only stdin, stdout and stderr (not the game's descriptors), and an empty signal mask.
static void test_spawn_hygiene(void) {
    char fdlog[1100], masklog[1100], v[1200];
    snprintf(fdlog, sizeof fdlog, "%s/fd.txt", g_root);
    snprintf(masklog, sizeof masklog, "%s/mask.txt", g_root);
    const int leak = open("/dev/null", O_RDONLY); // not close-on-exec, like the game's own files
    const int lfd = dup2(leak, 200);
    close(leak);
    CHECK(lfd == 200);
    snprintf(v, sizeof v, "200:%s", fdlog);
    set_env("FAKE_FDCHECK", v);
    set_env("FAKE_MASKLOG", masklog);
    sigset_t blk, old;
    sigemptyset(&blk);
    sigaddset(&blk, SIGTERM);
    sigaddset(&blk, SIGUSR1);
    pthread_sigmask(SIG_BLOCK, &blk, &old);
    use_helper(1, 1);
    uint8_t b[64];
    const int fd = open_ro("/app0/Paks/small.bin");
    CHECK(fd >= 0 && ps4_vfs_pread(fd, b, 10, 0) == (ssize_t)SMALL);
    ps4_vfs_close(fd);
    pthread_sigmask(SIG_SETMASK, &old, NULL);
    close(200);
    set_env("FAKE_FDCHECK", NULL);
    set_env("FAKE_MASKLOG", NULL);
    char line[256] = "";
    FILE *f = fopen(fdlog, "r");
    CHECK(f && fgets(line, sizeof line, f) && !strcmp(line, "closed\n"));
    if (f) fclose(f);
    line[0] = 0;
    f = fopen(masklog, "r");
    CHECK(f && fgets(line, sizeof line, f) && !strcmp(line, "\n"));
    if (f) fclose(f);
    printf("pkgref: helper gets no inherited fds and an empty signal mask ok\n");
}

// The game is SIGKILLed: its helpers must not survive (they see EOF on stdin).
static void test_parent_killed(void) {
    unlink(g_pidfile);
    nps5_segfile_reset();
    const pid_t c = fork();
    if (c == 0) {
        use_helper(1, 2);
        uint8_t b[64];
        const int fd = open_ro("/app0/Paks/small.bin");
        if (fd < 0 || ps4_vfs_pread(fd, b, 10, 0) != (ssize_t)SMALL) _exit(3);
        for (;;)
            pause();
    }
    for (int i = 0; i < 100 && count_pids() < 1; i++)
        usleep(20000);
    usleep(100000);
    const pid_t hp = last_pid();
    CHECK(hp > 0);
    kill(c, SIGKILL);
    int st;
    waitpid(c, &st, 0);
    int gone = 0;
    for (int i = 0; i < 100 && !gone; i++) { // reparented to init/launchd, which reaps it once it exits
        if (kill(hp, 0) != 0 && errno == ESRCH)
            gone = 1;
        else
            usleep(20000);
    }
    CHECK(gone);
    printf("pkgref: game SIGKILLed -> helper exits ok\n");
}

// Run with NPS5_VFS_READLOG + NPS5_VFS_RANGELOG set (tools/pkgref_unit.sh checks the log afterwards): known reads of a
// package-backed file through read/pread/readv/mmap/AMPR and of an nps5seg/1 file through pread.
static void test_rangelog_reads(void) {
    use_helper(1, 2);
    uint8_t *b = malloc(4 * MAXRD);
    int fd = open_ro("/app0/Paks/big.bin");
    CHECK(fd >= PS4_VFS_VIRTUAL_FD_BASE);
    CHECK(ps4_vfs_read(fd, b, 1000) == 1000); // 0 +1000
    CHECK(ps4_vfs_read(fd, b, 500) == 500); // 1000 +500
    CHECK(ps4_vfs_pread(fd, b, 4096, 70000) == 4096); // 70000 +4096
    CHECK(ps4_vfs_pread(fd, b, 100, BIG - 10) == 10); // clamped: BIG-10 +10
    uint8_t *m = ps4_vfs_mmap(NULL, 8192, PROT_READ, MAP_PRIVATE, fd, 131072); // 131072 +8192
    CHECK(m != MAP_FAILED);
    if (m != MAP_FAILED) munmap(m, 8192);
    ps4_vfs_close(fd);
    fd = open_ro("/app0/Paks/segd.bin");
    CHECK(fd >= PS4_VFS_VIRTUAL_FD_BASE && ps4_vfs_pread(fd, b, 300, 39900) == 300); // 39900 +300 across segments
    ps4_vfs_close(fd);
    test_apr("big.bin", BIG); // MAXRD-7 + 2*MAXRD+20, logged by host path
    free(b);
}

static void test_args(void) {
    unlink(g_arglog);
    set_env("NPS5_PKG_CACHE_DIR", "/cachedir");
    set_env("NPS5_PKG_CACHE_MIB", "64");
    use_helper(1, 1);
    int fd = open_ro("/app0/Paks/small.bin");
    CHECK(fd >= 0);
    ps4_vfs_close(fd);
    char line[512] = "";
    FILE *f = fopen(g_arglog, "r");
    CHECK(f && fgets(line, sizeof line, f));
    if (f) fclose(f);
    CHECK(!strcmp(line, "serve /nonexistent/synthetic.pkg --cache-dir /cachedir --cache-mib 64\n"));
    set_env("NPS5_PKG_CACHE_DIR", NULL);
    set_env("NPS5_PKG_CACHE_MIB", NULL);
    unlink(g_arglog); // the default block cache keeps a pool of 2 helpers under 512 MiB
    use_helper(1, 1);
    fd = open_ro("/app0/Paks/small.bin");
    CHECK(fd >= 0);
    ps4_vfs_close(fd);
    f = fopen(g_arglog, "r");
    line[0] = 0;
    CHECK(f && fgets(line, sizeof line, f));
    if (f) fclose(f);
    CHECK(!strcmp(line, "serve /nonexistent/synthetic.pkg --cache-mib 32\n"));
}

// Content add-on images: a stub with its own "pkg" is served by its own helper process (serve <image>), needs only
// NPS5_PKGFSD (no NPS5_PKG), and a relative image path is refused.
static void test_image_stubs(void) {
    struct stat st;
    use_helper(1, 2);
    unlink(g_arglog);
    make_stub_image("img.bin", 5000, "img.bin", "/nonexistent/addon-image.ffpkg");
    test_basic("img.bin", 5000);
    test_basic("big.bin", BIG); // the base package still works beside it
    char buf[4096] = "";
    FILE *f = fopen(g_arglog, "r");
    CHECK(f != NULL);
    if (f) {
        size_t n = fread(buf, 1, sizeof buf - 1, f);
        buf[n] = 0;
        fclose(f);
    }
    CHECK(strstr(buf, "serve /nonexistent/addon-image.ffpkg") != NULL &&
          strstr(buf, "serve /nonexistent/synthetic.pkg") != NULL);
    make_stub_image("rel.bin", 5000, "img.bin", "relative/image.ffpkg");
    nps5_segfile_reset();
    set_env("NPS5_PKG", NULL); // only the helper is set: image stubs work, the others are not used
    set_env("NPS5_PKGFSD", g_helper);
    CHECK(ps4_vfs_stat("/app0/Paks/big.bin", &st) == -1);
    CHECK(ps4_vfs_stat("/app0/Paks/rel.bin", &st) == -1);
    test_basic("img.bin", 5000);
    int cnt = 0;
    CHECK(list_type("/app0/Paks", "img.bin", &cnt) == 8 /* DT_REG */ && cnt == 1);
    nps5_segfile_reset();
    set_env("NPS5_PKGFSD", NULL); // no helper at all: nothing is served
    CHECK(ps4_vfs_stat("/app0/Paks/img.bin", &st) == -1);
    printf("pkgref: image stubs ok\n");
}

static void test_plain_wins_and_listing(void) {
    use_helper(1, 2);
    struct stat st;
    CHECK(ps4_vfs_stat("/app0/Paks/real.bin", &st) == 0 && st.st_size == 100);
    int fd = open_ro("/app0/Paks/real.bin");
    uint8_t b[200];
    CHECK(fd >= 0 && fd < PS4_VFS_VIRTUAL_FD_BASE && read(fd, b, 200) == 100 && b[0] == 'R'); // a plain file
    close(fd);
    int cnt = 0;
    CHECK(list_type("/app0/Paks", "real.bin", &cnt) == 8 && cnt == 1);
    CHECK(list_type("/app0/Paks", "real.bin.nps5seg", &cnt) == -1);
    CHECK(list_type("/app0/Paks", "big.bin", &cnt) == 8 /* DT_REG */ && cnt == 1);
    CHECK(list_type("/app0/Paks", "big.bin.nps5seg", &cnt) == -1);
    CHECK(list_type("/app0/Paks", "segd.bin", &cnt) == 8 && cnt == 1); // an nps5seg/1 file next to the stubs
    nps5_segfile *f = nps5_segfile_lookup(NULL);
    CHECK(f == NULL);
    char host[1200];
    snprintf(host, sizeof host, "%s/Paks/big.bin", g_root);
    f = nps5_segfile_lookup(host);
    CHECK(f && nps5_segfile_size(f) == BIG && nps5_segfile_count(f) == 0);
    printf("pkgref: plain file wins / listing ok\n");
}

#define SEGSZ 100003u
static void test_segfile_regression(void) {
    use_helper(1, 2);
    char host[1200];
    snprintf(host, sizeof host, "%s/Paks/segd.bin", g_root);
    nps5_segfile *f = nps5_segfile_lookup(host);
    CHECK(f && nps5_segfile_size(f) == SEGSZ && nps5_segfile_count(f) == 3);
    uint8_t *b = malloc(SEGSZ);
    CHECK(nps5_segfile_pread(f, b, SEGSZ, 0, NULL) == (ssize_t)SEGSZ);
    int ok = 1;
    for (unsigned i = 0; i < SEGSZ; i++)
        ok &= b[i] == (uint8_t)(i * 7 + 3);
    CHECK(ok);
    CHECK(nps5_segfile_pread_piece(f, b, 100000, 40000) == 1); // a piece stops at the segment end
    free(b);
    printf("pkgref: nps5seg/1 regression ok\n");
}

int main(int argc, char **argv) {
    if (argc < 3) return 2;
    if (!strcmp(argv[1], "hole") &&
        argc == 7) { // hole <app0 root> <guest path> <off> <len> <off2>: read, then read off2
        // (run with NPS5_VFS_HOLE_CHECK=1 by tests/pkgref/pkgref_bootset_test.py on a sparse boot set file)
        setenv("NPS5_TITLE_ID", "TESTPKG00", 1);
        ps4_vfs_init(argv[2]);
        const int fd = open_ro(argv[3]);
        if (fd < 0) return 4;
        const size_t n = (size_t)strtoull(argv[5], NULL, 0);
        uint8_t *b = malloc(n ? n : 1);
        if (ps4_vfs_pread(fd, b, n, (off_t)strtoull(argv[4], NULL, 0)) != (ssize_t)n) return 5;
        printf("hole: first read ok\n");
        fflush(stdout);
        ps4_vfs_pread(fd, b, n, (off_t)strtoull(argv[6], NULL, 0)); // a hole: the check ends the process here
        printf("hole: second read returned\n");
        return 0;
    }
    g_real = !strcmp(argv[1], "real");
    const int rl_mode = !strcmp(argv[1], "rl");
    C = calloc(1, sizeof(GuestContext));
    C->mem_size = ARENA;
    C->mem_base = calloc(1, ARENA);
    C->fs_base = 0x2000;
    C->rsp = 0x6000;
    char root[600];
    snprintf(root, sizeof root, "%s/pkgref_unit.XXXXXX", getenv("PKGREF_TMP") ? getenv("PKGREF_TMP") : "/tmp");
    if (!mkdtemp(root)) return 2;
    g_root = root;
    char d[700];
    snprintf(d, sizeof d, "%s/Paks", root);
    mkdir(d, 0755);
    snprintf(g_pidfile, sizeof g_pidfile, "%s/pids.txt", root);
    snprintf(g_arglog, sizeof g_arglog, "%s/args.txt", root);
    setenv("NPS5_VFS_SEGFILES_FDS", "3", 1);
    char ud[700];
    snprintf(ud, sizeof ud, "%s.ud0", root);
    setenv("NPS5_USERDATA_DIR", ud, 1);
    setenv("NPS5_TITLE_ID", "TESTPKG00", 1);
    if (g_real) {
        // argv[2] = helper, argv[3] = package built by make-fixture
        g_helper = argv[2];
        setenv("NPS5_PKG", argv[3], 1);
        make_stub("a.bin", "nps5pkgref/1", 262144, "a.bin");
        make_stub("b.txt", "nps5pkgref/1", 300, "d/b.txt");
        make_stub("badsize.bin", "nps5pkgref/1", 299, "d/b.txt");
        ps4_vfs_init(root);
        setenv("NPS5_PKGFSD", g_helper, 1);
        setenv("NPS5_PKGFSD_PROCS", "2", 1);
        struct stat st;
        CHECK(ps4_vfs_stat("/app0/Paks/badsize.bin", &st) == -1);
        test_basic("a.bin", 262144);
        test_segio("a.bin", 262144);
        test_basic("b.txt", 300);
        test_apr("a.bin", 262144);
        // the helper must end when we close its pipe: no child is left behind
        nps5_pkgref_shutdown();
        printf(fails ? "pkgref_unit(real): %d FAILURES\n" : "pkgref_unit(real): all passed\n", fails);
    } else {
        g_helper = argv[2];
        char files[2048];
        snprintf(files, sizeof files,
                 "sub dir/b\xc3\xaf"
                 "g.bin:%u:1,small.bin:%u:2,empty.bin:0:4,lie.bin:1000:5,err.bin:5000:6,"
                 "endless.bin:5000:7,real.bin:5000:3,hang.bin:5000:8,die.bin:300000:9,img.bin:5000:9",
                 BIG, SMALL);
        setenv("FAKE_FILES", files, 1);
        setenv("FAKE_LIE", "lie", 1);
        setenv("FAKE_ERR", "err", 1);
        setenv("FAKE_ENDLESS", "endless", 1);
        setenv("FAKE_HANG", "hang", 1);
        setenv("FAKE_DIE", "die", 1);
        setenv("FAKE_MAX_READ", "65536", 1);
        setenv("FAKE_PIDFILE", g_pidfile, 1);
        setenv("FAKE_ARGLOG", g_arglog, 1);
        // note: the JSON path below uses ï for the i-diaeresis, the helper lists the UTF-8 bytes
        make_stub("big.bin", "nps5pkgref/1", BIG, "sub dir/b\\u00efg.bin");
        make_stub("small.bin", "nps5pkgref/1", SMALL, "small.bin");
        make_stub("empty.bin", "nps5pkgref/1", 0, "empty.bin");
        make_stub("lie.bin", "nps5pkgref/1", 1000, "lie.bin");
        make_stub("err.bin", "nps5pkgref/1", 5000, "err.bin");
        make_stub("endless.bin", "nps5pkgref/1", 5000, "endless.bin");
        make_stub("missing.bin", "nps5pkgref/1", 77, "missing.bin");
        make_stub("hang.bin", "nps5pkgref/1", 5000, "hang.bin");
        make_stub("die.bin", "nps5pkgref/1", 300000, "die.bin");
        make_stub("real.bin", "nps5pkgref/1", 5000, "real.bin");
        make_stub("junk.bin", "nps5pkgref/1", 5000, ""); // empty pkg_path: invalid
        { // a plain file with a stub next to it
            char p[800];
            snprintf(p, sizeof p, "%s/real.bin", d);
            uint8_t r[100];
            memset(r, 'R', sizeof r);
            write_file(p, r, sizeof r);
        }
        { // an nps5seg/1 file: 3 segments of 100003... (total 100003 bytes in segments of 40001)
            char sd[800], p[900];
            snprintf(sd, sizeof sd, "%s/segd.bin.nps5seg", d);
            mkdir(sd, 0755);
            const unsigned seg = 40001, cnt = 3;
            uint8_t *all = malloc(SEGSZ);
            for (unsigned i = 0; i < SEGSZ; i++)
                all[i] = (uint8_t)(i * 7 + 3);
            for (unsigned i = 0; i < cnt; i++) {
                snprintf(p, sizeof p, "%s/%04u", sd, i);
                write_file(p, all + i * seg, i + 1 < cnt ? seg : SEGSZ - seg * (cnt - 1));
            }
            snprintf(p, sizeof p, "%s/manifest.json", sd);
            FILE *f = fopen(p, "w");
            fprintf(f, "{\"format\": \"nps5seg/1\", \"total_size\": %u, \"seg_size\": %u, \"seg_count\": %u}\n", SEGSZ,
                    seg, cnt);
            fclose(f);
            free(all);
        }
        ps4_vfs_init(root);
        if (rl_mode) {
            test_rangelog_reads();
            nps5_pkgref_shutdown();
            printf(fails ? "pkgref_unit(rl): %d FAILURES\n" : "pkgref_unit(rl): reads done\n", fails);
            char cmd[1400];
            snprintf(cmd, sizeof cmd, "rm -rf '%s' '%s.ud0'", root, root);
            if (system(cmd)) {
            }
            return fails ? 1 : 0; // exit: the range log is flushed by the VFS's atexit hook
        }
        test_gating_off();
        use_helper(1, 2);
        test_basic("big.bin", BIG);
        test_segio("big.bin", BIG);
        test_segio("small.bin", SMALL);
        test_basic("small.bin", SMALL);
        test_basic("empty.bin", 0);
        test_apr("big.bin", BIG);
        test_apr("small.bin", SMALL);
        printf("pkgref: open/size/pread/EOF/mmap/apr ok\n");
        test_args();
        test_threads();
        test_failures();
        test_hang_and_die();
        test_partial_and_edges();
        test_spawn_hygiene();
        test_copy_outside_lock();
        test_parent_killed();
        test_plain_wins_and_listing();
        test_image_stubs();
        test_segfile_regression();
        nps5_pkgref_shutdown();
        printf(fails ? "pkgref_unit: %d FAILURES\n" : "pkgref_unit: all passed\n", fails);
    }
    char cmd[1400];
    snprintf(cmd, sizeof cmd, "rm -rf '%s' '%s.ud0'", root, root);
    if (system(cmd)) {
    }
    return fails ? 1 : 0;
}
