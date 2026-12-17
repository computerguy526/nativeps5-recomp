// SPDX-License-Identifier: GPL-2.0-or-later
// Start guard of a translated title: before the guest image is loaded, check that
//   1. the game it is pointed at (NPS5_APP0_DIR / PS4_APP_DIR) holds the eboot.bin this binary was translated from
//      (nps5_input_sha256, whole-file SHA-256): two builds of one content version (a folder export and a re-packaged
//      package) have different code, patch sites and tier-1 input; one passes for the other only through an "accept"
//      record that `nps5 verify-app` writes after proving it is another form of the same build (canonical build ID);
//   2. the app is complete and intact: every file the seal (Contents/Resources/nps5-seal.txt, nativeps5
//      scripts/nps5lib/appseal.py and pkg/pack/seal.go) lists has its size and SHA-256 (a partial copy, a truncated or
//      corrupted file stops here, not as a crash later), and the game files it recorded (param, modules in full, the
//      largest data files sampled) are the ones the app was built against.
// Cost: hashes are remembered in the per-user verify cache ($NPS5_VERIFY_CACHE, else
// ~/Library/Caches/nativeps5/verify-cache.txt; format in appseal.py) by path + size + mtime + inode, so a start is a
// stat per file; a file is hashed again only when one of them changed. NPS5_VERIFY=full trusts no cached hash.
// NPS5_VERIFY=porting turns every refusal into a warning (porting a title to another build). A refusal exits 78 with
// the reason on stderr and, when the .app launcher started the title (NPS5_LAUNCHER=1), in a dialog.
#include "nps5_buildguard.h"

#include <CommonCrypto/CommonDigest.h>
#include <errno.h>
#include <fcntl.h>
#include <libgen.h>
#include <limits.h>
#include <mach-o/dyld.h>
#include <spawn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

extern char **environ;
extern const char nps5_input_sha256[]; // nps5_diag.c (weak ""), the translator's nps5_buildinfo.c

#define SAMPLE 65536

int nps5_bg_hashed; // files hashed (cache misses) since the process started: the tests read it
#define MAXMSG 8192

typedef struct {
    char *buf; // the cache file, read once
    size_t len;
    int full; // trust nothing cached
    const char *path;
    int hashed; // files hashed this start
} Cache;

static void hexify(const unsigned char *d, char out[65]) {
    static const char *h = "0123456789abcdef";
    for (int i = 0; i < 32; i++) {
        out[2 * i] = h[d[i] >> 4];
        out[2 * i + 1] = h[d[i] & 15];
    }
    out[64] = 0;
}

static int read_full(int fd, unsigned char *b, size_t n, off_t off) {
    size_t got = 0;
    while (got < n) {
        ssize_t r = pread(fd, b + got, n - got, off + (off_t)got);
        if (r <= 0) return -1;
        got += (size_t)r;
    }
    return 0;
}

// kind 'f': SHA-256 of the file; kind 's': the sampled hash of appseal.sample_sha.
int nps5_bg_digest_file(const char *path, char kind, char out[65]) {
    int fd = open(path, O_RDONLY);
    if (fd < 0) return -1;
    struct stat st;
    if (fstat(fd, &st)) {
        close(fd);
        return -1;
    }
    CC_SHA256_CTX c;
    CC_SHA256_Init(&c);
    size_t cap = 4u << 20;
    unsigned char *b = malloc(cap);
    int rc = 0;
    if (!b) {
        close(fd);
        return -1;
    }
    if (kind == 'f') {
        for (;;) {
            ssize_t r = read(fd, b, cap);
            if (r < 0) {
                rc = -1;
                break;
            }
            if (r == 0) break;
            CC_SHA256_Update(&c, b, (CC_LONG)r);
        }
    } else {
        static const char tag[] = "nps5sample/1\n";
        CC_SHA256_Update(&c, tag, (CC_LONG)strlen(tag));
        off_t sz = st.st_size, offs[3];
        size_t lens[3];
        int n;
        if (sz <= 3 * SAMPLE) {
            offs[0] = 0;
            lens[0] = (size_t)sz;
            n = 1;
        } else {
            offs[0] = 0;
            offs[1] = ((sz - SAMPLE) / 2) & ~(off_t)4095;
            offs[2] = sz - SAMPLE;
            lens[0] = lens[1] = lens[2] = SAMPLE;
            n = 3;
        }
        for (int i = 0; i < n && !rc; i++) {
            if (lens[i] && read_full(fd, b, lens[i], offs[i]))
                rc = -1;
            else
                CC_SHA256_Update(&c, b, (CC_LONG)lens[i]);
        }
    }
    free(b);
    close(fd);
    if (rc) return -1;
    unsigned char d[32];
    CC_SHA256_Final(d, &c);
    hexify(d, out);
    return 0;
}

// ---- canonical build ID (nativeps5 scripts/nps5lib/buildid.py nps5canon/1; pkg/pack seal.go canonicalID) ----------------
// sha256("nps5canon/1\n" + u16 e_type + u16 e_machine + u64 e_entry + u16 phnum + every program header (56 bytes as stored)
// + the filesz bytes of every PT_LOAD / PT_SCE_DYNLIBDATA / PT_SCE_RELRO header with filesz > 0). For a SELF the ELF header
// is found where the translator's unwrapper finds it and each segment's bytes come from its data entry. Equal for every
// dump form of one build. Returns 0 (out filled) or -1 (no canonical ID: not an executable, compressed/encrypted, cut short).
static uint16_t le16(const unsigned char *p) { return (uint16_t)(p[0] | p[1] << 8); }
static uint32_t le32(const unsigned char *p) { return (uint32_t)le16(p) | (uint32_t)le16(p + 2) << 16; }
static uint64_t le64(const unsigned char *p) { return (uint64_t)le32(p) | (uint64_t)le32(p + 4) << 32; }

static long long find_elf_magic(int fd, off_t from, off_t size) {
    unsigned char b[65536 + 3];
    for (off_t pos = from; pos < size;) {
        size_t k = (size_t)((size - pos) < 65536 ? (size - pos) : 65536);
        if (read_full(fd, b, k, pos)) return -1;
        for (size_t i = 0; i + 4 <= k; i++)
            if (b[i] == 0x7f && b[i + 1] == 'E' && b[i + 2] == 'L' && b[i + 3] == 'F')
                return (long long)(pos + (off_t)i);
        if (pos + (off_t)k >= size) break;
        pos += (off_t)k - 3;
    }
    return -1;
}

static int hash_range(int fd, CC_SHA256_CTX *c, off_t off, uint64_t n, off_t size) {
    if (off < 0 || (uint64_t)off + n > (uint64_t)size) return -1;
    unsigned char *b = malloc(1 << 22);
    if (!b) return -1;
    while (n) {
        size_t k = n < (1u << 22) ? (size_t)n : (1u << 22);
        if (read_full(fd, b, k, off)) {
            free(b);
            return -1;
        }
        CC_SHA256_Update(c, b, (CC_LONG)k);
        off += (off_t)k;
        n -= k;
    }
    free(b);
    return 0;
}

int nps5_bg_canon_file(const char *path, char out[65]) {
    int fd = open(path, O_RDONLY);
    if (fd < 0) return -1;
    struct stat st;
    int rc = -1;
    unsigned char h[64], *ph = NULL, *ents = NULL;
    if (fstat(fd, &st) || st.st_size < 64 || read_full(fd, h, 64, 0)) goto out;
    off_t size = st.st_size, eoff = 0;
    int self = (h[0] == 0x4f && h[1] == 0x15 && h[2] == 0x3d && h[3] == 0x1d) ||
               (h[0] == 0x54 && h[1] == 0x14 && h[2] == 0xf5 && h[3] == 0xee);
    unsigned n = 0;
    if (self) {
        n = le16(h + 0x18);
        if (!n || n > 4096 || 0x20 + (off_t)n * 0x20 > size) goto out;
        ents = malloc((size_t)n * 0x20);
        if (!ents || read_full(fd, ents, (size_t)n * 0x20, 0x20)) goto out;
        eoff = (0x20 + (off_t)n * 0x20 + 0xF) & ~(off_t)0xF;
        unsigned char m[4];
        if (!(eoff + 64 <= size && !read_full(fd, m, 4, eoff) && m[0] == 0x7f && m[1] == 'E' && m[2] == 'L' &&
              m[3] == 'F')) {
            long long i = eoff < size ? find_elf_magic(fd, eoff, size) : -1;
            if (i < 0) {
                i = find_elf_magic(fd, 0, size);
                if (i <= 0) goto out;
            }
            eoff = (off_t)i;
        }
    } else if (!(h[0] == 0x7f && h[1] == 'E' && h[2] == 'L' && h[3] == 'F'))
        goto out;
    unsigned char e[64];
    if (eoff + 64 > size || read_full(fd, e, 64, eoff) || e[4] != 2) goto out;
    uint16_t etype = le16(e + 16), emach = le16(e + 18), phes = le16(e + 54), phnum = le16(e + 56);
    uint64_t entry = le64(e + 24), phoff = le64(e + 32);
    if (!phnum || phes < 56 || (self && emach != 62)) goto out;
    if ((uint64_t)eoff + phoff + (uint64_t)phes * phnum > (uint64_t)size) goto out;
    ph = malloc((size_t)phes * phnum);
    if (!ph || read_full(fd, ph, (size_t)phes * phnum, eoff + (off_t)phoff)) goto out;
    CC_SHA256_CTX c;
    CC_SHA256_Init(&c);
    static const char tag[] = "nps5canon/1\n";
    CC_SHA256_Update(&c, tag, (CC_LONG)strlen(tag));
    unsigned char hd[14];
    hd[0] = (unsigned char)etype;
    hd[1] = (unsigned char)(etype >> 8);
    hd[2] = (unsigned char)emach;
    hd[3] = (unsigned char)(emach >> 8);
    for (int i = 0; i < 8; i++)
        hd[4 + i] = (unsigned char)(entry >> (8 * i));
    hd[12] = (unsigned char)phnum;
    hd[13] = (unsigned char)(phnum >> 8);
    CC_SHA256_Update(&c, hd, 14);
    for (unsigned i = 0; i < phnum; i++)
        CC_SHA256_Update(&c, ph + (size_t)i * phes, 56);
    for (unsigned i = 0; i < phnum; i++) {
        const unsigned char *p = ph + (size_t)i * phes;
        uint32_t typ = le32(p);
        uint64_t poff = le64(p + 8), filesz = le64(p + 32);
        if (!((typ == 1 || typ == 0x61000000 || typ == 0x61000010) && filesz)) continue;
        if (!self) {
            if (hash_range(fd, &c, (off_t)poff, filesz, size)) goto out;
            continue;
        }
        int found = 0;
        for (unsigned k = 0; k < n; k++) {
            const unsigned char *en = ents + (size_t)k * 0x20;
            uint64_t props = le64(en), off = le64(en + 8), fsz = le64(en + 16);
            if (!((props & (1ull << 11)) && ((props >> 20) & 0xFFFF) == i && off < (uint64_t)size && fsz)) continue;
            if (props & ((1ull << 1) | (1ull << 3))) goto out; // still encrypted / compressed
            if (fsz < filesz || hash_range(fd, &c, (off_t)off, filesz, size)) goto out;
            found = 1;
            break;
        }
        if (!found) goto out;
    }
    unsigned char d[32];
    CC_SHA256_Final(d, &c);
    hexify(d, out);
    rc = 0;
out:
    free(ph);
    free(ents);
    close(fd);
    return rc;
}

static void cache_load(Cache *c, const char *path, int full) {
    memset(c, 0, sizeof *c);
    c->path = path;
    c->full = full;
    if (!path) return;
    int fd = open(path, O_RDONLY);
    if (fd < 0) return;
    struct stat st;
    if (!fstat(fd, &st) && st.st_size > 0 && st.st_size < (64 << 20)) {
        c->buf = malloc((size_t)st.st_size + 1);
        if (c->buf && !read_full(fd, (unsigned char *)c->buf, (size_t)st.st_size, 0)) {
            c->len = (size_t)st.st_size;
            c->buf[c->len] = 0;
        } else {
            free(c->buf);
            c->buf = NULL;
        }
    }
    close(fd);
}

static void mkdir_parent(const char *path) {
    char tmp[PATH_MAX];
    snprintf(tmp, sizeof tmp, "%s", path);
    for (char *p = tmp + 1; *p; p++)
        if (*p == '/') {
            *p = 0;
            mkdir(tmp, 0755);
            *p = '/';
        }
}

static void cache_append(Cache *c, const char *line) {
    if (!c->path) return;
    mkdir_parent(c->path);
    int fd = open(c->path, O_WRONLY | O_CREAT | O_APPEND, 0644);
    if (fd < 0) return;
    size_t n = strlen(line);
    if (write(fd, line, n) != (ssize_t)n) { /* a cache that cannot be written only costs time */
    }
    close(fd);
}

// The last record of (kind, path) whose size/mtime/inode match, copied to out. 1 = hit.
static int cache_find(const Cache *c, const char *kind, const char *path, const struct stat *st, char out[65]) {
    if (!c->buf || c->full) return 0;
    long long mt = (long long)st->st_mtimespec.tv_sec * 1000000000LL + st->st_mtimespec.tv_nsec;
    int hit = 0;
    const char *p = c->buf;
    size_t kl = strlen(kind), pl = strlen(path);
    while (p && *p) {
        const char *e = strchr(p, '\n');
        size_t ll = e ? (size_t)(e - p) : strlen(p);
        char sha[65];
        long long sz, m, ino;
        int used = 0;
        if (ll > kl + 1 && !strncmp(p, kind, kl) && p[kl] == ' ' &&
            sscanf(p + kl + 1, "%64s %lld %lld %lld %n", sha, &sz, &m, &ino, &used) == 4 && used > 0 &&
            ll - (kl + 1 + (size_t)used) == pl && !strncmp(p + kl + 1 + used, path, pl)) {
            if (sz == (long long)st->st_size && m == mt && ino == (long long)st->st_ino) {
                memcpy(out, sha, 65);
                hit = 1;
            } else
                hit = 0;
        }
        p = e ? e + 1 : NULL;
    }
    return hit;
}

static int cache_accepted(const Cache *c, const char *built, const char *have) {
    if (!c->buf) return 0;
    char pat[200];
    snprintf(pat, sizeof pat, "accept %s %s", built, have);
    for (const char *p = c->buf; (p = strstr(p, pat)); p += strlen(pat))
        if (p == c->buf || p[-1] == '\n') return 1;
    return 0;
}

// Digest with the cache. 0 = ok (out filled), -1 = unreadable.
static int cached_digest(Cache *c, const char *path, char kind, char out[65]) {
    char ap[PATH_MAX];
    if (!realpath(path, ap)) snprintf(ap, sizeof ap, "%s", path);
    struct stat st;
    if (stat(ap, &st)) return -1;
    const char *kn = kind == 'f' ? "full" : kind == 'c' ? "canon" : "sample";
    if (cache_find(c, kn, ap, &st, out)) return 0;
    if (kind == 'c' ? nps5_bg_canon_file(ap, out) : nps5_bg_digest_file(ap, kind, out)) return -1;
    c->hashed++;
    nps5_bg_hashed++;
    char line[PATH_MAX + 200];
    long long mt = (long long)st.st_mtimespec.tv_sec * 1000000000LL + st.st_mtimespec.tv_nsec;
    snprintf(line, sizeof line, "%s %s %lld %lld %lld %s\n", kn, out, (long long)st.st_size, mt, (long long)st.st_ino,
             ap);
    cache_append(c, line);
    return 0;
}

static void addmsg(char *msg, size_t cap, int *n, const char *fmt, const char *a, const char *b, const char *d) {
    size_t l = strlen(msg);
    if (*n >= 6 || l + 4 >= cap) {
        (*n)++;
        return;
    }
    snprintf(msg + l, cap - l, "%s", *n ? "; " : "");
    l = strlen(msg);
    snprintf(msg + l, cap - l, fmt, a ? a : "", b ? b : "", d ? d : "");
    (*n)++;
}

int nps5_buildguard_check(const char *built, const char *app0, const char *seal_path, const char *cache_path,
                          const char *mode, char *msg, size_t cap, int *checked) {
    msg[0] = 0;
    int n = 0, files = 0;
    int porting = mode && !strcmp(mode, "porting");
    Cache c;
    cache_load(&c, cache_path, mode && !strcmp(mode, "full"));
    char have[65] = {0}, seal_eboot[65] = {0}, seal_canon[65] = {0};
    // the seal's eboot line: the game file the app was built from (equal to `built`, or the SELF whose unwrapped ELF it was)
    FILE *sf = seal_path ? fopen(seal_path, "r") : NULL;
    if (sf) {
        char l[512];
        while (fgets(l, sizeof l, sf))
            if (!strncmp(l, "eboot ", 6))
                sscanf(l + 6, "%64s", seal_eboot);
            else if (!strncmp(l, "canon ", 6))
                sscanf(l + 6, "%64s", seal_canon);
        fclose(sf);
    }
    // 1. identity
    if (built && built[0] && app0 && app0[0]) {
        char eb[PATH_MAX];
        snprintf(eb, sizeof eb, "%s/eboot.bin", app0);
        struct stat ls;
        char canon[65] = {0}; // another dump form of the seal's build: the canonical build ID agrees
        if (stat(eb, &ls)) {
            char tgt[PATH_MAX] = {0};
            if (!lstat(eb, &ls) && S_ISLNK(ls.st_mode)) {
                ssize_t r = readlink(eb, tgt, sizeof tgt - 1);
                if (r > 0) tgt[r] = 0;
                addmsg(msg, cap, &n,
                       "the game's eboot %s is a dead link (to %s): the drive or folder it points at is gone", eb, tgt,
                       NULL);
            } else {
                addmsg(msg, cap, &n, "the game's eboot %s is missing (%s)", eb, strerror(errno), NULL);
            }
        } else if (cached_digest(&c, eb, 'f', have)) {
            addmsg(msg, cap, &n, "the game's eboot %s cannot be read", eb, NULL, NULL);
        } else if (strcmp(have, built) && strcmp(have, seal_eboot) && !cache_accepted(&c, built, have) &&
                   !(seal_canon[0] && !cached_digest(&c, eb, 'c', canon) && !strcmp(canon, seal_canon))) {
            char b16[17], h16[17];
            snprintf(b16, sizeof b16, "%s", built);
            snprintf(h16, sizeof h16, "%s", have);
            addmsg(msg, cap, &n,
                   "another build of the game: this app was translated from eboot %s but the game holds eboot %s (its "
                   "code, patch "
                   "sites and tier-1 input differ). Use an app built from this game, or point the app at the game it "
                   "was built from "
                   "(`nps5 verify-app` says which; it also accepts another form of the same build)",
                   b16, h16, NULL);
        }
        files++;
    }
    // 2. the seal
    FILE *f = seal_path ? fopen(seal_path, "r") : NULL;
    if (f) {
        char contents[PATH_MAX], tmp[PATH_MAX];
        snprintf(tmp, sizeof tmp, "%s", seal_path);
        snprintf(contents, sizeof contents, "%s",
                 dirname(dirname(tmp))); // Contents/Resources/nps5-seal.txt -> Contents
        char line[PATH_MAX + 256];
        int first = 1;
        while (fgets(line, sizeof line, f)) {
            size_t l = strlen(line);
            while (l && (line[l - 1] == '\n' || line[l - 1] == '\r'))
                line[--l] = 0;
            if (first) {
                first = 0;
                if (strcmp(line, "nps5-seal 1")) {
                    addmsg(msg, cap, &n, "the app's seal %s is not readable (format)", seal_path, NULL, NULL);
                    break;
                }
                continue;
            }
            char sha[65], rel[PATH_MAX], kind[16];
            long long size;
            int used = 0;
            const char *base = NULL;
            char k = 'f';
            int sample = 0;
            if (!strncmp(line, "eboot ", 6)) {
                continue;
            } else if (!strncmp(line, "app ", 4) && sscanf(line + 4, "%64s %lld %n", sha, &size, &used) == 2 && used) {
                base = contents;
                snprintf(rel, sizeof rel, "%s", line + 4 + used);
            } else if (!strncmp(line, "game ", 5) &&
                       sscanf(line + 5, "%15s %64s %lld %n", kind, sha, &size, &used) == 3 && used) {
                if (!app0 || !app0[0]) continue;
                base = app0;
                snprintf(rel, sizeof rel, "%s", line + 5 + used);
                sample = !strcmp(kind, "sample");
                k = sample ? 's' : 'f';
            } else
                continue;
            char p[PATH_MAX * 2];
            snprintf(p, sizeof p, "%s/%s", base, rel);
            struct stat st;
            files++;
            if (stat(p, &st)) {
                if (sample) continue; // a package's game folder keeps data files in the package
                addmsg(msg, cap, &n,
                       base == contents ? "app file %s is missing (partial copy?)" : "game file %s is missing", rel,
                       NULL, NULL);
                continue;
            }
            if ((long long)st.st_size != size) {
                addmsg(msg, cap, &n,
                       base == contents
                           ? "app file %s has another size than the build wrote (truncated or partial copy)"
                           : "game file %s has another size than the app was built against",
                       rel, NULL, NULL);
                continue;
            }
            char got[65];
            if (cached_digest(&c, p, k, got)) {
                addmsg(msg, cap, &n, "file %s cannot be read", p, NULL, NULL);
                continue;
            }
            if (strcmp(got, sha))
                addmsg(msg, cap, &n,
                       base == contents ? "app file %s is corrupted (its SHA-256 is not the one the build wrote)"
                                        : "game file %s differs from the one the app was built against",
                       rel, NULL, NULL);
        }
        fclose(f);
    }
    free(c.buf);
    if (checked) *checked = files;
    if (n > 6) {
        size_t l = strlen(msg);
        snprintf(msg + l, cap - l, " (+%d more)", n - 6);
    }
    if (!n) return 0;
    return porting ? 1 : 78;
}

static void alert(const char *msg) {
    const char *q = getenv("NPS5_STUB_NO_ALERT");
    const char *l = getenv("NPS5_LAUNCHER");
    if ((q && !strcmp(q, "1")) || !(l && !strcmp(l, "1"))) return;
    char *argv[] = {(char *)"/usr/bin/osascript",
                    (char *)"-e",
                    (char *)"on run argv",
                    (char *)"-e",
                    (char *)"display alert \"nps5\" message (item 1 of argv) as critical",
                    (char *)"-e",
                    (char *)"end run",
                    (char *)msg,
                    NULL};
    pid_t pid;
    if (!posix_spawn(&pid, argv[0], NULL, NULL, argv, environ)) waitpid(pid, NULL, 0);
}

void nps5_buildguard_start(void) {
    const char *mode = getenv("NPS5_VERIFY");
    const char *app0 = getenv("NPS5_APP0_DIR");
    if (!app0 || !*app0) app0 = getenv("PS4_APP_DIR");
    char exe[PATH_MAX], real[PATH_MAX], seal[PATH_MAX + 64], cache[PATH_MAX];
    uint32_t sz = sizeof exe;
    seal[0] = 0;
    if (!_NSGetExecutablePath(exe, &sz) && realpath(exe, real)) {
        char d[PATH_MAX];
        snprintf(d, sizeof d, "%s", real);
        snprintf(seal, sizeof seal, "%s/../Resources/nps5-seal.txt", dirname(d));
    }
    const char *cp = getenv("NPS5_VERIFY_CACHE");
    if (cp && *cp)
        snprintf(cache, sizeof cache, "%s", cp);
    else
        snprintf(cache, sizeof cache, "%s/Library/Caches/nativeps5/verify-cache.txt",
                 getenv("HOME") ? getenv("HOME") : "/tmp");
    struct timespec t0, t1;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    char msg[MAXMSG];
    int files = 0;
    int rc = nps5_buildguard_check(nps5_input_sha256, app0, seal[0] && !access(seal, R_OK) ? seal : NULL, cache, mode,
                                   msg, sizeof msg, &files);
    clock_gettime(CLOCK_MONOTONIC, &t1);
    double ms = (t1.tv_sec - t0.tv_sec) * 1e3 + (t1.tv_nsec - t0.tv_nsec) / 1e6;
    if (rc == 0) {
        fprintf(stderr, "[nps5] build guard: ok (eboot %.16s, %d file(s) checked, %.1f ms)\n",
                nps5_input_sha256[0] ? nps5_input_sha256 : "-", files, ms);
        return;
    }
    if (rc == 1) {
        fprintf(stderr, "[nps5] build guard: WARNING (NPS5_VERIFY=porting): %s\n", msg);
        return;
    }
    char full[MAXMSG + 200];
    snprintf(full, sizeof full, "This game cannot start: %s. NPS5_VERIFY=porting starts it anyway (porting work only).",
             msg);
    fprintf(stderr, "[nps5] build guard: REFUSED: %s\n", full);
    alert(full);
    exit(78);
}
