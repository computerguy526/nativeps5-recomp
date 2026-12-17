// SPDX-License-Identifier: GPL-2.0-or-later
//
// Helper-process pool for package-backed files: see nps5_pkgref.h.
//
// Locks (review 2026-11-28): g_init_mu (pool setup, taken alone), Helper.mu (one per helper process: held
// for exactly one request/reply exchange on its pipes), g_tab_mu (the client file table: a leaf, held for a few
// instructions, also under Helper.mu), g_pool_mu (payload buffers: a leaf), g_spawn_mu (pipe creation + spawn: under
// Helper.mu only). No caller memory is ever touched while any of these is held: the payload is read into a pooled
// private buffer under Helper.mu, the mutex is released, and only then is it copied into the caller's buffer (which may
// be guest memory under the GPU write watch: those stores fault into the watch's resolver, which takes no runtime lock,
// docs/m3/writewatch.md). Nothing here runs from a signal handler.
#include "nps5_pkgref.h"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <spawn.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

extern char **environ;

#define PR_MAX_PROCS 8
#define PR_MAX_IMAGES 8 // extra images (add-ons): one helper each, g_h[PR_MAX_PROCS + k]
#define PR_ALL (PR_MAX_PROCS + PR_MAX_IMAGES)
#define PR_DEF_PROCS 2
#define PR_LINE_MAX 4096 // protocol: request lines are at most 4096 bytes, replies are short
#define PR_MAX_READ_CAP (4u << 20)
#define PR_ERR_LOG_MAX 20
#define PR_MAX_FILES 65536
#define PR_DEF_TIMEOUT_SEC 30
#define PR_POOL_KEEP 4
// Block cache per helper when NPS5_PKG_CACHE_MIB is not set (the helper's own default is 128). Measured on a 216 GB
// package: a helper is about 162 MiB before any read (its block index) + the cache + ~40 MiB;
// 32 MiB keeps the default pool of 2 under 512 MiB, and 128 gave no measurable hit-rate gain for random 4 KiB reads.
#define PR_DEF_CACHE_MIB "32"

typedef struct Buf {
    struct Buf *next;
    size_t cap;
    unsigned char data[];
} Buf;

typedef struct {
    pthread_mutex_t mu;
    const char *image; // NULL = NPS5_PKG; else the extra image this helper serves (g_img[k], never freed while running)
    pid_t pid; // 0 = not running
    int to_fd, from_fd; // our ends: requests out, replies in
    int restarts; // restart attempts used (one allowed after a death)
    int started; // ever started
    int dead; // permanently failed
    size_t max_read;
    int *hid; // client file id -> this process's file id (-1 = not opened here yet); reset on every start
    int hid_cap;
    char rb[PR_LINE_MAX + 64]; // reply read buffer
    size_t rpos, rlen;
} Helper;

static Helper g_h[PR_ALL];
static char *g_img[PR_MAX_IMAGES]; // extra image paths (g_tab_mu), slot k+1 = g_h[PR_MAX_PROCS + k]
static int g_nprocs;
static int g_timeout_ms; // 0 = wait forever
static pthread_mutex_t g_init_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t g_spawn_mu = PTHREAD_MUTEX_INITIALIZER;
static int g_inited;
static int g_atexit;
static _Atomic unsigned g_rr;
static _Atomic int g_err_logged;
static _Atomic int g_enabled = -1;

// The client file table: path and size per id, append-only while running (published by g_ntab).
static pthread_mutex_t g_tab_mu = PTHREAD_MUTEX_INITIALIZER;
static char *g_tab_path[PR_MAX_FILES];
static uint64_t g_tab_size[PR_MAX_FILES];
static unsigned char g_tab_img[PR_MAX_FILES]; // 0 = NPS5_PKG, k = g_img[k-1]
static _Atomic int g_ntab;

static pthread_mutex_t g_pool_mu = PTHREAD_MUTEX_INITIALIZER;
static Buf *g_pool;
static int g_pool_n;

static int env_set(const char *k) {
    const char *e = getenv(k);
    return e && *e;
}

int nps5_pkgref_enabled(void) {
    int e = atomic_load_explicit(&g_enabled, memory_order_acquire);
    if (e < 0) { // read once (getenv is not safe against a concurrent setenv); nps5_pkgref_shutdown reads it again
        e = env_set("NPS5_PKG") && env_set("NPS5_PKGFSD");
        atomic_store_explicit(&g_enabled, e, memory_order_release);
    }
    return e;
}

int nps5_pkgref_helper_set(void) { return env_set("NPS5_PKGFSD"); }

static void init_pool(void) { // g_init_mu held
    if (g_inited) return;
    const char *e = getenv("NPS5_PKGFSD_PROCS");
    int n = e ? atoi(e) : PR_DEF_PROCS;
    if (n < 1) n = PR_DEF_PROCS;
    if (n > PR_MAX_PROCS) n = PR_MAX_PROCS;
    g_nprocs = n;
    const char *t = getenv("NPS5_PKGFSD_TIMEOUT_SEC");
    int ts = (t && *t) ? atoi(t) : PR_DEF_TIMEOUT_SEC;
    if (ts < 0) ts = PR_DEF_TIMEOUT_SEC;
    if (ts > 3600) ts = 3600;
    g_timeout_ms = ts * 1000;
    for (int i = 0; i < PR_ALL; i++) {
        memset(&g_h[i], 0, sizeof g_h[i]);
        pthread_mutex_init(&g_h[i].mu, NULL);
        g_h[i].to_fd = g_h[i].from_fd = -1;
    }
    g_inited = 1;
}

// ---- payload buffers ----------------------------------------------------------------------------------------------

static Buf *buf_get(size_t cap) {
    pthread_mutex_lock(&g_pool_mu);
    Buf *b = g_pool;
    if (b && b->cap >= cap) {
        g_pool = b->next;
        g_pool_n--;
    } else {
        b = NULL;
    }
    pthread_mutex_unlock(&g_pool_mu);
    if (!b) {
        b = (Buf *)malloc(sizeof(Buf) + cap);
        if (b) b->cap = cap;
    }
    return b;
}

static void buf_put(Buf *b) {
    if (!b) return;
    pthread_mutex_lock(&g_pool_mu);
    if (g_pool_n < PR_POOL_KEEP) {
        b->next = g_pool;
        g_pool = b;
        g_pool_n++;
        b = NULL;
    }
    pthread_mutex_unlock(&g_pool_mu);
    free(b);
}

static void pool_free_all(void) {
    pthread_mutex_lock(&g_pool_mu);
    while (g_pool) {
        Buf *n = g_pool->next;
        free(g_pool);
        g_pool = n;
    }
    g_pool_n = 0;
    pthread_mutex_unlock(&g_pool_mu);
}

// ---- low-level pipe I/O -------------------------------------------------------------------------------------------

static int64_t now_ms(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (int64_t)t.tv_sec * 1000 + t.tv_nsec / 1000000;
}

// Failure kinds of one exchange: the request never reached a live helper (it was gone before we wrote: safe to repeat
// on a restarted one), the helper broke while answering (EOF, garbage), or it did not answer in time.
enum { PR_OK = 0, PR_GONE = 1, PR_BROKEN = 2, PR_TIMEOUT = 3 };

static int write_full(Helper *h, const char *p, size_t n) {
    while (n) {
#ifndef F_SETNOSIGPIPE
        sigset_t b, old;
        sigemptyset(&b);
        sigaddset(&b, SIGPIPE);
        pthread_sigmask(SIG_BLOCK, &b, &old);
#endif
        const ssize_t w = write(h->to_fd, p, n);
        const int e = errno;
#ifndef F_SETNOSIGPIPE
        if (w < 0 && e == EPIPE) { // swallow the SIGPIPE we caused (blocked, so pending on this thread)
            struct timespec z = {0, 0};
            sigtimedwait(&b, NULL, &z);
        }
        pthread_sigmask(SIG_SETMASK, &old, NULL);
#endif
        if (w < 0) {
            if (e == EINTR) continue;
            return e == EPIPE ? PR_GONE : PR_BROKEN;
        }
        p += w;
        n -= (size_t)w;
    }
    return PR_OK;
}

// Waits until the reply pipe has data or the deadline passes. PR_OK or PR_TIMEOUT.
static int wait_readable(Helper *h, int64_t deadline) {
    if (!g_timeout_ms) return PR_OK;
    for (;;) {
        const int64_t left = deadline - now_ms();
        if (left <= 0) return PR_TIMEOUT;
        struct pollfd p = {h->from_fd, POLLIN, 0};
        const int r = poll(&p, 1, left > 0x7fffffff ? 0x7fffffff : (int)left);
        if (r > 0) return PR_OK; // readable, hang-up or error: the read() tells which
        if (r == 0) return PR_TIMEOUT;
        if (errno != EINTR) return PR_BROKEN;
    }
}

// Fills the reply buffer with at least one more byte.
static int fill(Helper *h, int64_t deadline) {
    for (;;) {
        const int w = wait_readable(h, deadline);
        if (w != PR_OK) return w;
        const ssize_t r = read(h->from_fd, h->rb, sizeof h->rb);
        if (r < 0 && errno == EINTR) continue;
        if (r <= 0) return PR_BROKEN;
        h->rpos = 0;
        h->rlen = (size_t)r;
        return PR_OK;
    }
}

// One reply line (without the newline) into <out>.
static int read_line(Helper *h, char *out, size_t cap, int64_t deadline) {
    size_t n = 0;
    for (;;) {
        if (h->rpos == h->rlen) {
            const int f = fill(h, deadline);
            if (f != PR_OK) return f;
        }
        const char c = h->rb[h->rpos++];
        if (c == '\n') {
            out[n] = 0;
            return PR_OK;
        }
        if (n + 1 >= cap) return PR_BROKEN;
        out[n++] = c;
    }
}

// Exactly <n> payload bytes into private memory <dst>.
static int read_exact(Helper *h, unsigned char *dst, size_t n, int64_t deadline) {
    while (n) {
        if (h->rpos < h->rlen) {
            size_t k = h->rlen - h->rpos;
            if (k > n) k = n;
            memcpy(dst, h->rb + h->rpos, k);
            h->rpos += k;
            dst += k;
            n -= k;
            continue;
        }
        const int w = wait_readable(h, deadline);
        if (w != PR_OK) return w;
        const ssize_t r = read(h->from_fd, dst, n); // straight into the private buffer
        if (r < 0 && errno == EINTR) continue;
        if (r <= 0) return PR_BROKEN;
        dst += r;
        n -= (size_t)r;
    }
    return PR_OK;
}

// One request line (newline appended here), then its reply line.
static int exchange(Helper *h, const char *req, char *line, size_t cap) {
    char b[PR_LINE_MAX + 2];
    const size_t n = strlen(req);
    if (n > PR_LINE_MAX - 1) return PR_BROKEN;
    memcpy(b, req, n);
    b[n] = '\n';
    line[0] = 0;
    const int w = write_full(h, b, n + 1);
    if (w != PR_OK) return w;
    return read_line(h, line, cap, now_ms() + g_timeout_ms);
}

// ---- process management -------------------------------------------------------------------------------------------

// Closes our ends, ends and reaps the child. mu held. Only our own child is waited for (never waitpid(-1)); a child
// that someone else reaped already (a SIGCHLD handler elsewhere) is not signalled: its pid may belong to another process.
static void reap(Helper *h, int hard) {
    if (h->to_fd >= 0) close(h->to_fd);
    if (h->from_fd >= 0) close(h->from_fd);
    h->to_fd = h->from_fd = -1;
    if (h->pid > 0) {
        int st;
        pid_t w = 0;
        for (int i = 0; i < (hard ? 1 : 40); i++) { // it exits on stdin EOF: give it a moment (not when hard)
            w = waitpid(h->pid, &st, WNOHANG);
            if (w != 0) break;
            if (!hard) {
                struct timespec ts = {0, 5 * 1000 * 1000};
                nanosleep(&ts, NULL);
            }
        }
        if (w == 0) { // still ours and still running
            kill(h->pid, SIGKILL);
            while (waitpid(h->pid, &st, 0) < 0 && errno == EINTR) {
            }
        }
        h->pid = 0;
    }
    h->rpos = h->rlen = 0;
}

static int keepfd(int fd) { // above 2 and close-on-exec
    const int n = fcntl(fd, F_DUPFD_CLOEXEC, 3);
    close(fd);
    return n;
}

static int spawn_helper(Helper *h) {
    const char *bin = getenv("NPS5_PKGFSD");
    const char *pkg = h->image ? h->image : getenv("NPS5_PKG");
    const char *cdir = getenv("NPS5_PKG_CACHE_DIR");
    const char *cmib = getenv("NPS5_PKG_CACHE_MIB");
    if (!bin || !*bin || !pkg || !*pkg) return -1;
    char *argv[10];
    int ac = 0;
    argv[ac++] = (char *)bin;
    argv[ac++] = "serve";
    argv[ac++] = (char *)pkg;
    if (cdir && *cdir) {
        argv[ac++] = "--cache-dir";
        argv[ac++] = (char *)cdir;
    }
    argv[ac++] = "--cache-mib";
    argv[ac++] = (char *)((cmib && *cmib) ? cmib : PR_DEF_CACHE_MIB);
    argv[ac] = NULL;
    // Serialized: between pipe() and keepfd() the new fds are inheritable; a second helper spawned in that window
    // would get them (a leaked write end keeps a dead helper's stdin open). posix_spawn: no fork of this heavily
    // threaded process, nothing runs in the child before exec.
    pthread_mutex_lock(&g_spawn_mu);
    int in[2], out[2];
    if (pipe(in) != 0) {
        pthread_mutex_unlock(&g_spawn_mu);
        return -1;
    }
    if (pipe(out) != 0) {
        close(in[0]);
        close(in[1]);
        pthread_mutex_unlock(&g_spawn_mu);
        return -1;
    }
    in[0] = keepfd(in[0]);
    in[1] = keepfd(in[1]);
    out[0] = keepfd(out[0]);
    out[1] = keepfd(out[1]);
    if (in[0] < 0 || in[1] < 0 || out[0] < 0 || out[1] < 0) {
        if (in[0] >= 0) close(in[0]);
        if (in[1] >= 0) close(in[1]);
        if (out[0] >= 0) close(out[0]);
        if (out[1] >= 0) close(out[1]);
        pthread_mutex_unlock(&g_spawn_mu);
        return -1;
    }
    posix_spawn_file_actions_t fa;
    posix_spawn_file_actions_init(&fa);
    posix_spawn_file_actions_adddup2(&fa, in[0], 0);
    posix_spawn_file_actions_adddup2(&fa, out[1], 1);
    posix_spawnattr_t at;
    posix_spawnattr_init(&at);
    sigset_t none, all;
    sigemptyset(&none);
    sigfillset(&all);
    posix_spawnattr_setsigmask(&at, &none); // not the spawning guest thread's mask
    posix_spawnattr_setsigdefault(&at, &all); // not the game's ignored signals (SIGPIPE ...)
    short flags = POSIX_SPAWN_SETSIGMASK | POSIX_SPAWN_SETSIGDEF;
#ifdef POSIX_SPAWN_CLOEXEC_DEFAULT
    // only 0, 1 and 2 reach the helper: not the game's own descriptors, not other helpers' pipe ends
    flags |= POSIX_SPAWN_CLOEXEC_DEFAULT;
    posix_spawn_file_actions_addinherit_np(&fa, 2);
#endif
    posix_spawnattr_setflags(&at, flags);
    pid_t pid = 0;
    const int rc = posix_spawn(&pid, bin, &fa, &at, argv, environ);
    posix_spawn_file_actions_destroy(&fa);
    posix_spawnattr_destroy(&at);
    close(in[0]);
    close(out[1]);
    pthread_mutex_unlock(&g_spawn_mu);
    if (rc != 0) {
        close(in[1]);
        close(out[0]);
        fprintf(stderr, "[vfs] pkgref: cannot start the helper (%s)\n", strerror(rc));
        return -1;
    }
#ifdef F_SETNOSIGPIPE
    fcntl(in[1], F_SETNOSIGPIPE, 1);
#endif
    h->pid = pid;
    h->to_fd = in[1];
    h->from_fd = out[0];
    h->rpos = h->rlen = 0;
    return 0;
}

// At exit: never block and never free (other threads may still be inside a read). Closing our write end is enough:
// the helper exits on stdin EOF; the kernel does the same for us at process end, also after SIGKILL or a crash.
static void at_exit_shutdown(void) {
    for (int i = 0; i < PR_ALL && g_inited; i++) {
        Helper *h = &g_h[i];
        if (pthread_mutex_trylock(&h->mu) != 0) continue;
        if (h->to_fd >= 0) {
            close(h->to_fd);
            h->to_fd = -1;
        }
        h->dead = 1;
        pthread_mutex_unlock(&h->mu);
    }
}

static const char *find_kv(const char *s, const char *key) { // " key=" in a reply
    const size_t kl = strlen(key);
    for (const char *p = s; (p = strstr(p, key)) != NULL; p += kl)
        if ((p == s || p[-1] == ' ') && p[kl] == '=') return p + kl + 1;
    return NULL;
}

// Starts the child and does the hello. mu held. 0 ok.
static int start_locked(Helper *h) {
    if (spawn_helper(h) != 0) return -1;
    char line[PR_LINE_MAX];
    const int x = exchange(h, "hello", line, sizeof line);
    if (x != PR_OK || strncmp(line, "ok ", 3) != 0) {
        fprintf(stderr, "[vfs] pkgref: helper did not answer hello%s%s%.200s\n", x == PR_TIMEOUT ? " (timeout)" : "",
                line[0] ? ": " : "", line[0] ? line : "");
        reap(h, 1);
        return -1;
    }
    const char *pv = find_kv(line, "proto");
    const char *mr = find_kv(line, "max_read");
    if (!pv || atoi(pv) != 1 || !mr) {
        fprintf(stderr, "[vfs] pkgref: helper speaks another protocol: not used\n");
        reap(h, 1);
        return -1;
    }
    unsigned long long m = strtoull(mr, NULL, 10);
    if (m < 1) m = 1;
    if (m > PR_MAX_READ_CAP) m = PR_MAX_READ_CAP;
    h->max_read = (size_t)m;
    for (int i = 0; i < h->hid_cap; i++) // a new process: its ids are learned again by `open` (never assumed)
        h->hid[i] = -1;
    h->started = 1;
    if (!g_atexit) {
        g_atexit = 1;
        atexit(at_exit_shutdown);
    }
    return 0;
}

// Makes sure the helper runs (lazy start, one restart after a death). mu held. 0 ok.
static int ensure_locked(Helper *h) {
    if (h->dead) return -1;
    if (h->pid > 0) return 0;
    if (h->started) {
        if (h->restarts >= 1) {
            h->dead = 1;
            return -1;
        }
        h->restarts++;
    }
    if (start_locked(h) != 0) {
        h->dead = 1;
        return -1;
    }
    return 0;
}

static int can_restart(const Helper *h) { return !h->dead && h->restarts < 1; }

static void fail_locked(Helper *h, const char *why) { // the helper is gone, confused or hung: drop it
    fprintf(stderr, "[vfs] pkgref: helper failed (%s)%s\n", why,
            h->restarts < 1 ? ", restarting on the next request" : ": no more restarts");
    reap(h, 1);
}

static const char *fail_name(int x) { return x == PR_TIMEOUT ? "timeout" : x == PR_GONE ? "gone" : "no reply"; }

static void note_err(const char *line) {
    if (atomic_fetch_add(&g_err_logged, 1) < PR_ERR_LOG_MAX)
        fprintf(stderr, "[vfs] pkgref: helper replied: %.200s\n", line);
}

static Helper *acquire_helper(int img) {
    pthread_mutex_lock(&g_init_mu);
    init_pool();
    const int np = g_nprocs;
    if (img > 0 && img <= PR_MAX_IMAGES) { // an extra image: its own single helper (started lazily by ensure_locked)
        Helper *h = &g_h[PR_MAX_PROCS + img - 1];
        if (!h->image) h->image = g_img[img - 1]; // set before the first start; never changes while running
        pthread_mutex_unlock(&g_init_mu);
        pthread_mutex_lock(&h->mu);
        if (!h->dead) return h;
        pthread_mutex_unlock(&h->mu);
        return NULL;
    }
    pthread_mutex_unlock(&g_init_mu);
    for (int i = 0; i < np; i++) { // a free one first (the next ones start only when the first ones are busy)
        Helper *h = &g_h[i];
        if (pthread_mutex_trylock(&h->mu) != 0) continue;
        if (h->dead) {
            pthread_mutex_unlock(&h->mu);
            continue;
        }
        return h;
    }
    for (int tries = 0; tries < np; tries++) { // all busy or dead: wait on one that is alive
        Helper *h = &g_h[atomic_fetch_add(&g_rr, 1) % (unsigned)np];
        pthread_mutex_lock(&h->mu);
        if (!h->dead) return h;
        pthread_mutex_unlock(&h->mu);
    }
    return NULL;
}

// Path rules of protocol v1: one line, and the helper trims blanks around the path (so a path with leading or trailing
// blanks would name another file): refused.
static int path_ok(const char *p) {
    if (!p || !*p) return 0;
    const size_t n = strlen(p);
    if (n > PR_LINE_MAX - 16) return 0;
    if (p[0] == ' ' || p[n - 1] == ' ') return 0;
    for (const char *q = p; *q; q++)
        if ((unsigned char)*q < 0x20 || *q == 0x7f) return 0;
    return 1;
}

// `open <path>` on helper h: its id for the path, size checked. PR_OK with *hid >= 0; PR_OK with *hid = -1 = refused
// (err reply, size mismatch: logged); else a transport failure.
static int helper_open(Helper *h, const char *path, uint64_t want_size, int *hid) {
    char req[PR_LINE_MAX + 8], line[PR_LINE_MAX];
    *hid = -1;
    snprintf(req, sizeof req, "open %s", path);
    const int x = exchange(h, req, line, sizeof line);
    if (x != PR_OK) return x;
    if (strncmp(line, "ok ", 3) != 0) {
        note_err(line);
        return PR_OK;
    }
    char *e1;
    errno = 0;
    const unsigned long long fid = strtoull(line + 3, &e1, 10);
    const unsigned long long sz = (*e1 == ' ') ? strtoull(e1 + 1, NULL, 10) : ~0ull;
    if (e1 == line + 3 || errno || fid > 0x7fffffffull) {
        note_err("malformed open reply");
    } else if (sz != want_size) {
        fprintf(stderr, "[vfs] pkgref: size in the package (%llu) differs from the manifest (%llu): not used\n", sz,
                (unsigned long long)want_size);
    } else {
        *hid = (int)fid;
    }
    return PR_OK;
}

static int grow_map_locked(Helper *h, int cid) { // mu held. 0 ok
    if (cid < h->hid_cap) return 0;
    int nc = h->hid_cap ? h->hid_cap : 64;
    while (nc <= cid)
        nc *= 2;
    int *nh = (int *)realloc(h->hid, (size_t)nc * sizeof(int));
    if (!nh) return -1;
    for (int i = h->hid_cap; i < nc; i++)
        nh[i] = -1;
    h->hid = nh;
    h->hid_cap = nc;
    return 0;
}

// This helper's id for client file <cid> (opened here on first use). mu held. PR_OK with *hid (-1 = refused).
static int map_id_locked(Helper *h, int cid, int *hid) {
    *hid = -1;
    if (grow_map_locked(h, cid) != 0) return PR_OK;
    if (h->hid[cid] >= 0) {
        *hid = h->hid[cid];
        return PR_OK;
    }
    const int x = helper_open(h, g_tab_path[cid], g_tab_size[cid], hid);
    if (x == PR_OK && *hid >= 0) h->hid[cid] = *hid;
    return x;
}

// ---- API ----------------------------------------------------------------------------------------------------------

// The slot (1..PR_MAX_IMAGES) of an extra image path, registered on first use; 0 = none free / refused.
static int image_slot(const char *image) {
    int r = 0;
    pthread_mutex_lock(&g_tab_mu);
    for (int k = 0; k < PR_MAX_IMAGES && !r; k++)
        if (g_img[k] && !strcmp(g_img[k], image)) r = k + 1;
    for (int k = 0; k < PR_MAX_IMAGES && !r; k++)
        if (!g_img[k] && (g_img[k] = strdup(image)) != NULL) r = k + 1;
    pthread_mutex_unlock(&g_tab_mu);
    return r;
}

int nps5_pkgref_open(const char *pkg_path, uint64_t want_size) {
    return nps5_pkgref_open_image(NULL, pkg_path, want_size);
}

int nps5_pkgref_open_image(const char *image, const char *pkg_path, uint64_t want_size) {
    int img = 0; // 0 = NPS5_PKG
    if (image && *image) {
        if (!nps5_pkgref_helper_set() || image[0] != '/' || !path_ok(image) || !path_ok(pkg_path)) return -1;
        img = image_slot(image);
        if (!img) return -1;
    } else if (!nps5_pkgref_enabled() || !path_ok(pkg_path)) {
        return -1;
    }
    pthread_mutex_lock(&g_tab_mu); // the same (image, path) again: the same id (checked against the same size)
    const int nt = atomic_load_explicit(&g_ntab, memory_order_acquire);
    for (int i = 0; i < nt; i++)
        if (g_tab_img[i] == img && !strcmp(g_tab_path[i], pkg_path)) {
            pthread_mutex_unlock(&g_tab_mu);
            return g_tab_size[i] == want_size ? i : -1;
        }
    pthread_mutex_unlock(&g_tab_mu);
    for (int attempt = 0; attempt < 2; attempt++) {
        Helper *h = acquire_helper(img);
        if (!h) return -1;
        int hid = -1, retry = 0;
        if (ensure_locked(h) == 0) {
            const int x = helper_open(h, pkg_path, want_size, &hid);
            if (x != PR_OK) {
                retry = x == PR_GONE && can_restart(h);
                fail_locked(h, fail_name(x));
                hid = -1;
            }
        }
        int cid = -1;
        if (hid >= 0) {
            pthread_mutex_lock(&g_tab_mu);
            const int n = atomic_load_explicit(&g_ntab, memory_order_relaxed);
            for (int i = 0; i < n && cid < 0; i++) // raced with another opener of the same path
                if (g_tab_img[i] == img && !strcmp(g_tab_path[i], pkg_path)) cid = g_tab_size[i] == want_size ? i : -2;
            if (cid == -1 && n < PR_MAX_FILES && (g_tab_path[n] = strdup(pkg_path)) != NULL) {
                g_tab_size[n] = want_size;
                g_tab_img[n] = (unsigned char)img;
                atomic_store_explicit(&g_ntab, n + 1, memory_order_release);
                cid = n;
            }
            pthread_mutex_unlock(&g_tab_mu);
            if (cid >= 0 && grow_map_locked(h, cid) == 0) h->hid[cid] = hid;
        }
        pthread_mutex_unlock(&h->mu);
        if (hid >= 0) return cid >= 0 ? cid : -1;
        if (!retry) return -1;
    }
    return -1;
}

ssize_t nps5_pkgref_read(int id, void *buf, size_t n, uint64_t off) {
    if (n == 0) return 0;
    if (id < 0 || id >= atomic_load_explicit(&g_ntab, memory_order_acquire) || !nps5_pkgref_helper_set()) {
        errno = EIO;
        return -1;
    }
    for (int attempt = 0; attempt < 2; attempt++) {
        Helper *h = acquire_helper(g_tab_img[id]); // append-only table, published by g_ntab: id is below it
        if (!h) break;
        ssize_t res = -1;
        int retry = 0;
        Buf *b = NULL;
        if (ensure_locked(h) == 0) {
            int hid = -1;
            int x = map_id_locked(h, id, &hid);
            const char *why = NULL; // set: the helper is dropped
            if (x != PR_OK) {
                why = fail_name(x);
            } else if (hid >= 0 && (b = buf_get(h->max_read)) != NULL) {
                const size_t want = n < h->max_read ? n : h->max_read;
                char req[96], line[PR_LINE_MAX];
                snprintf(req, sizeof req, "read %d %llu %zu", hid, (unsigned long long)off, want);
                x = exchange(h, req, line, sizeof line);
                if (x != PR_OK) {
                    why = fail_name(x);
                } else if (strncmp(line, "ok ", 3) != 0) {
                    note_err(line); // an err reply: EIO for this read, the helper stays up
                } else {
                    char *e1;
                    errno = 0;
                    const unsigned long long got = strtoull(line + 3, &e1, 10);
                    if (e1 == line + 3 || *e1 || errno || got > want) { // never trust a count beyond the ask
                        why = "bad read count";
                    } else if ((x = read_exact(h, b->data, (size_t)got, now_ms() + g_timeout_ms)) != PR_OK) {
                        why = x == PR_TIMEOUT ? "timeout in payload" : "short payload";
                    } else {
                        res = (ssize_t)got;
                    }
                }
            }
            if (why) {
                retry = x == PR_GONE && can_restart(h); // it was gone before it saw the request: repeat once
                fail_locked(h, why);
            }
        }
        pthread_mutex_unlock(&h->mu);
        if (res >= 0) {
            memcpy(buf, b->data, (size_t)res); // no lock held: a write-watched guest page faults into the watch here
            buf_put(b);
            return res;
        }
        buf_put(b);
        if (!retry) break;
    }
    errno = EIO;
    return -1;
}

void nps5_pkgref_shutdown(void) {
    pthread_mutex_lock(&g_init_mu);
    if (g_inited) {
        for (int i = 0; i < PR_ALL; i++) {
            Helper *h = &g_h[i];
            pthread_mutex_lock(&h->mu); // the caller guarantees no read is in flight; this only orders memory
            if (h->pid > 0 || h->to_fd >= 0) reap(h, 0);
            free(h->hid);
            h->hid = NULL;
            h->hid_cap = 0;
            pthread_mutex_unlock(&h->mu);
        }
        g_inited = 0;
        atomic_store(&g_err_logged, 0);
    }
    pthread_mutex_lock(&g_tab_mu);
    const int nt = atomic_load(&g_ntab);
    for (int i = 0; i < nt; i++) {
        free(g_tab_path[i]);
        g_tab_path[i] = NULL;
    }
    atomic_store(&g_ntab, 0);
    for (int k = 0; k < PR_MAX_IMAGES; k++) {
        free(g_img[k]);
        g_img[k] = NULL;
    }
    pthread_mutex_unlock(&g_tab_mu);
    pool_free_all();
    atomic_store(&g_enabled, -1);
    pthread_mutex_unlock(&g_init_mu);
}
