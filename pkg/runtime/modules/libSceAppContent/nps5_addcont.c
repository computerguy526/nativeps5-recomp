// SPDX-License-Identifier: GPL-2.0-or-later
//
// Add-ons (downloadable content) the title is entitled to (nps5_addcont.h): the bundled manifest, and the
// libSceNpEntitlementAccess add-on queries a PS5 title makes at boot to see which of its add-ons the user owns.
//
// Layouts and error codes (SDK names; KytyPS5 libNpEntitlementAccess.cpp and AnyPS5 libSceNpEntitlementAccess, both
// GPL-2.0, read for the techniques only, no code copied):
//   SceNpUnifiedEntitlementLabel                  char data[17]; char padding[3];                       (20 bytes)
//   SceNpEntitlementAccessAddcontEntitlementInfo  label (20), uint32 packageType, uint32 downloadStatus  (28 bytes)
//   SceNpEntitlementAccessEntitlementKey          uint8 data[16]
//   errors: PARAMETER 0x817D0002, NO_ENTITLEMENT 0x817D0007
// An add-on of the manifest is reported with its package type and download status (nps5 build writes PSAL, INSTALLED:
// an entitlement whose package is on this machine); any other label is not entitled, as on a console without it.

#include "nps5_addcont.h"

#include "nps5_diag.h"
#include "nps5_thunk.h"
#include "recomp_runtime.h"

#include <ctype.h>
#include <libgen.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#if defined(__APPLE__)
#include <mach-o/dyld.h>
#endif

#define NP_ENT_ERROR_PARAMETER ((int32_t)0x817D0002u)
#define NP_ENT_ERROR_NO_ENTITLEMENT ((int32_t)0x817D0007u)
#define NP_LABEL_SIZE 17 // SceNpUnifiedEntitlementLabel data[] (16 characters and the NUL)
#define NP_LABEL_STRUCT 20 // with the padding
#define NP_INFO_SIZE 28 // SceNpEntitlementAccessAddcontEntitlementInfo
#define NP_KEY_SIZE 16
#define MANIFEST_MAX_BYTES (1u << 20)

#define RET32(ctx, v)                                                                                                  \
    do {                                                                                                               \
        (ctx)->rax = (uint64_t)(int64_t)(int32_t)(v);                                                                  \
        SHIM_RETURN();                                                                                                 \
    } while (0)

// ------------------------------------------------------------------------------------------------- manifest parsing

static int label_ok(const char *s, size_t n) {
    if (n == 0 || n > NPS5_ADDCONT_LABEL_MAX) return 0;
    for (size_t i = 0; i < n; i++) {
        unsigned char c = (unsigned char)s[i];
        if (!(isalnum(c) || c == '_' || c == '-' || c == '.')) return 0;
    }
    return 1;
}

static int content_id_ok(const char *s, size_t n) {
    if (n == 1 && s[0] == '-') return 1;
    if (n == 0 || n > NPS5_ADDCONT_CONTENT_ID_MAX) return 0;
    for (size_t i = 0; i < n; i++) {
        unsigned char c = (unsigned char)s[i];
        if (!(isalnum(c) || c == '_' || c == '-')) return 0;
    }
    return 1;
}

static int small_uint(const char *s, size_t n, uint32_t max, uint32_t *out) {
    if (n == 0 || n > 3) return 0;
    uint32_t v = 0;
    for (size_t i = 0; i < n; i++) {
        if (!isdigit((unsigned char)s[i])) return 0;
        v = v * 10 + (uint32_t)(s[i] - '0');
    }
    if (v > max) return 0;
    *out = v;
    return 1;
}

static int data_dir_ok(const char *s, size_t n) {
    if (n == 1 && s[0] == '-') return 1;
    if (n < 2 || n > NPS5_ADDCONT_DATA_MAX || s[0] != '/') return 0;
    for (size_t i = 0; i < n; i++)
        if ((unsigned char)s[i] < 0x20 || s[i] == 0x7f) return 0;
    return 1;
}

int nps5_addcont_parse(const char *text, Nps5Addcont *out, int max, int *bad) {
    int n = 0, nbad = 0, seen_format = 0, v2 = 0;
    const char *p = text ? text : "";
    while (*p) {
        const char *e = strchr(p, '\n');
        size_t len = e ? (size_t)(e - p) : strlen(p);
        const char *line = p;
        p = e ? e + 1 : p + len;
        while (len && (line[len - 1] == '\r' || line[len - 1] == ' '))
            len--;
        if (len == 0) continue;
        if (!seen_format) {
            // the first non-empty line names the format; anything else is not a manifest of ours
            static const char tag[] = "# " NPS5_ADDCONT_FORMAT;
            static const char tag2[] = "# " NPS5_ADDCONT_FORMAT2;
            v2 = len == sizeof(tag2) - 1 && memcmp(line, tag2, len) == 0;
            if (!v2 && (len != sizeof(tag) - 1 || memcmp(line, tag, len) != 0)) {
                if (bad) *bad = 0;
                return -1;
            }
            seen_format = 1;
            continue;
        }
        if (line[0] == '#') continue;
        // label \t content_id \t package_type \t download_status [\t data (v2)] [\t more columns, ignored]
        const char *f[5];
        size_t fl[5];
        int nf = 0, want = v2 ? 5 : 4;
        const char *q = line, *end = line + len;
        while (nf < want) {
            const char *t = memchr(q, '\t', (size_t)(end - q));
            f[nf] = q;
            fl[nf] = t ? (size_t)(t - q) : (size_t)(end - q);
            nf++;
            if (!t) break;
            q = t + 1;
        }
        uint32_t pt = 0, ds = 0;
        if (nf < want || !label_ok(f[0], fl[0]) || !content_id_ok(f[1], fl[1]) || !small_uint(f[2], fl[2], 6, &pt) ||
            !small_uint(f[3], fl[3], 4, &ds) || (v2 && !data_dir_ok(f[4], fl[4]))) {
            nbad++;
            continue;
        }
        int dup = 0;
        for (int i = 0; i < n; i++)
            if (strlen(out[i].label) == fl[0] && !memcmp(out[i].label, f[0], fl[0])) dup = 1;
        if (dup) {
            nbad++;
            continue;
        }
        if (n >= max) {
            nbad++;
            continue;
        }
        Nps5Addcont *a = &out[n++];
        memset(a, 0, sizeof *a);
        memcpy(a->label, f[0], fl[0]);
        if (!(fl[1] == 1 && f[1][0] == '-')) memcpy(a->content_id, f[1], fl[1]);
        a->package_type = pt;
        a->download_status = ds;
        if (v2 && !(fl[4] == 1 && f[4][0] == '-')) a->data_dir = strndup(f[4], fl[4]);
    }
    if (bad) *bad = nbad;
    return seen_format ? n : -1;
}

// An add-on served from a decrypted image (.ffpkg) has stubs under <base>/data and the image's path in <base>/image.json ("image": "<abs path>",
// written by nps5 build). 1 when that file is named and is not readable now (the disk it is on is unplugged): reading the add-on's files would
// hang the title, so the add-on is left out. 0 = readable, no image.json (a folder dump), or a path this cannot decode (never guess).
static int image_gone(const char *data_dir) {
    char base[1024], jp[1100], buf[4096], img[1024];
    size_t n = strlen(data_dir);
    while (n > 1 && data_dir[n - 1] == '/')
        n--;
    if (n == 0 || n >= sizeof base) return 0;
    memcpy(base, data_dir, n);
    base[n] = 0;
    char *sl = strrchr(base, '/');
    if (!sl) return 0;
    *sl = 0;
    snprintf(jp, sizeof jp, "%s/image.json", base);
    FILE *f = fopen(jp, "r");
    if (!f) return 0;
    size_t got = fread(buf, 1, sizeof buf - 1, f);
    fclose(f);
    buf[got] = 0;
    const char *k = strstr(buf, "\"image\"");
    if (!k) return 0;
    k = strchr(k + 7, ':');
    while (k && *++k == ' ') {
    }
    if (!k || *k != '"') return 0;
    size_t o = 0;
    for (k++; *k && *k != '"'; k++) {
        if (*k == '\\') {
            k++;
            if (*k != '\\' && *k != '"' && *k != '/') return 0; // \uXXXX and the like: cannot decode, do not guess
        }
        if (!*k || o + 1 >= sizeof img) return 0;
        img[o++] = *k;
    }
    if (*k != '"' || o == 0) return 0;
    img[o] = 0;
    struct stat st;
    return stat(img, &st) != 0 || !S_ISREG(st.st_mode) || access(img, R_OK) != 0;
}

int nps5_addcont_check_data(Nps5Addcont *set, int count, int *dropped) {
    int k = 0, nd = 0;
    for (int i = 0; i < count; i++) {
        struct stat st;
        if (set[i].data_dir &&
            (stat(set[i].data_dir, &st) != 0 || !S_ISDIR(st.st_mode) || access(set[i].data_dir, R_OK | X_OK) != 0)) {
            NPS5_LOG(NPS5_S_HLE, NPS5_L_WARN, "addcont: %s left out: its data folder %s is not there (not entitled)",
                     set[i].label, set[i].data_dir);
            free(set[i].data_dir);
            nd++;
            continue;
        }
        if (set[i].data_dir && image_gone(set[i].data_dir)) {
            NPS5_LOG(NPS5_S_HLE, NPS5_L_WARN,
                     "addcont: %s left out: its image is not readable (disk unplugged?) (not entitled)", set[i].label);
            free(set[i].data_dir);
            nd++;
            continue;
        }
        if (k != i) set[k] = set[i];
        k++;
    }
    for (int i = k; i < count; i++)
        memset(&set[i], 0, sizeof set[i]);
    if (dropped) *dropped = nd;
    return k;
}

void nps5_addcont_free_rows(Nps5Addcont *set, int count) {
    for (int i = 0; set && i < count; i++) {
        free(set[i].data_dir);
        set[i].data_dir = NULL;
    }
}

int nps5_addcont_merge_extra(Nps5Addcont *set, int count, int max, const char *extra, const char *base_id, int *added,
                             int *skipped) {
    int na = 0, ns = 0;
    char prefix[NPS5_ADDCONT_CONTENT_ID_MAX + 1] = "";
    if (base_id) {
        const char *dash = strrchr(base_id, '-');
        size_t pl = dash ? (size_t)(dash - base_id) + 1 : 0;
        if (pl && pl < sizeof prefix - NPS5_ADDCONT_LABEL_MAX) {
            memcpy(prefix, base_id, pl);
            prefix[pl] = 0;
        }
    }
    const char *p = extra ? extra : "";
    while (*p) {
        while (*p == ',' || *p == ' ' || *p == '\t' || *p == '\n')
            p++;
        const char *s = p;
        while (*p && *p != ',' && *p != ' ' && *p != '\t' && *p != '\n')
            p++;
        size_t n = (size_t)(p - s);
        if (n == 0) continue;
        int dup = 0;
        for (int i = 0; i < count; i++)
            if (strlen(set[i].label) == n && !memcmp(set[i].label, s, n)) dup = 1;
        if (!label_ok(s, n) || dup || count >= max) {
            ns++;
            continue;
        }
        Nps5Addcont *a = &set[count++];
        memset(a, 0, sizeof *a);
        memcpy(a->label, s, n);
        if (prefix[0]) snprintf(a->content_id, sizeof a->content_id, "%s%s", prefix, a->label);
        a->package_type = NPS5_ADDCONT_PACKAGE_PSAL;
        a->download_status = NPS5_ADDCONT_STATUS_INSTALLED;
        na++;
    }
    if (added) *added = na;
    if (skipped) *skipped = ns;
    return count;
}

// ------------------------------------------------------------------------------------------------- the process set

static pthread_once_t g_once = PTHREAD_ONCE_INIT;
static pthread_mutex_t g_reset_mu = PTHREAD_MUTEX_INITIALIZER;
static Nps5Addcont *g_set;
static int g_count;
static char g_source[1024];

static int manifest_path(char *out, size_t cap) {
    const char *env = getenv("NPS5_ADDCONT_MANIFEST");
    if (env && *env) {
        if (!strcmp(env, "off") || !strcmp(env, "0") || !strcmp(env, "none")) return 0;
        snprintf(out, cap, "%s", env);
        return 1;
    }
#if defined(__APPLE__)
    char exe[1024], real[1024];
    uint32_t sz = sizeof exe;
    if (_NSGetExecutablePath(exe, &sz) == 0 && realpath(exe, real)) {
        snprintf(out, cap, "%s/../Resources/" NPS5_ADDCONT_FILE_NAME, dirname(real));
        return 1;
    }
#endif
    return 0;
}

static void load_once(void) {
    char path[1024];
    Nps5Addcont *set = NULL;
    int got = 0, bad = 0;
    const char *extra = getenv("NPS5_ADDCONT_EXTRA");
    if (manifest_path(path, sizeof path)) {
        FILE *f = fopen(path, "rb");
        if (!f) {
            // a set path that cannot be read is worth a line; a build without add-ons has no bundled file at all
            if (getenv("NPS5_ADDCONT_MANIFEST"))
                NPS5_LOG(NPS5_S_HLE, NPS5_L_WARN, "addcont: cannot read %s: no add-ons", path);
        } else {
            char *buf = malloc(MANIFEST_MAX_BYTES + 1);
            size_t n = buf ? fread(buf, 1, MANIFEST_MAX_BYTES, f) : 0;
            fclose(f);
            if (buf) {
                buf[n] = 0;
                set = calloc(NPS5_ADDCONT_MAX, sizeof *set);
                got = set ? nps5_addcont_parse(buf, set, NPS5_ADDCONT_MAX, &bad) : -1;
                free(buf);
                if (got > 0) got = nps5_addcont_check_data(set, got, NULL);
                if (got < 0) {
                    NPS5_LOG(NPS5_S_HLE, NPS5_L_WARN, "addcont: %s is not an %s manifest: no add-ons", path,
                             NPS5_ADDCONT_FORMAT);
                    free(set);
                    set = NULL;
                    got = 0;
                } else {
                    snprintf(g_source, sizeof g_source, "%s", path);
                }
            }
        }
    }
    int extra_added = 0;
    if (extra && *extra) {
        if (!set) set = calloc(NPS5_ADDCONT_MAX, sizeof *set);
        if (set) {
            const char *base = getenv("NPS5_ADDCONT_BASE_ID");
            if (!base || !*base) {
                base = NULL;
                for (int i = 0; i < got; i++)
                    if (set[i].content_id[0]) {
                        base = set[i].content_id;
                        break;
                    }
            }
            int skipped = 0, before = got;
            got = nps5_addcont_merge_extra(set, got, NPS5_ADDCONT_MAX, extra, base, &extra_added, &skipped);
            for (int i = before; i < got; i++)
                NPS5_LOG(NPS5_S_HLE, NPS5_L_WARN, "addcont: TEST label %s (not from a package)", set[i].label);
            if (skipped)
                NPS5_LOG(NPS5_S_HLE, NPS5_L_WARN,
                         "addcont: NPS5_ADDCONT_EXTRA: %d label(s) skipped (invalid or already listed)", skipped);
            if (!g_source[0]) snprintf(g_source, sizeof g_source, "NPS5_ADDCONT_EXTRA");
        }
    }
    if (!set) return;
    g_set = set;
    g_count = got;
    char labels[512];
    size_t at = 0;
    labels[0] = 0;
    for (int i = 0; i < got && at + NPS5_ADDCONT_LABEL_MAX + 2 < sizeof labels; i++)
        at += (size_t)snprintf(labels + at, sizeof labels - at, "%s%s", i ? " " : "", set[i].label);
    NPS5_LOG(NPS5_S_HLE, NPS5_L_WARN, "addcont: %d add-on(s) entitled from %s%s%s: %s", got, g_source,
             bad ? " (rows skipped: see the format)" : "", extra_added ? " (incl. TEST labels)" : "",
             got ? labels : "-");
}

static void ensure_loaded(void) { pthread_once(&g_once, load_once); }

int nps5_addcont_count(void) {
    ensure_loaded();
    return g_count;
}

const Nps5Addcont *nps5_addcont_at(int i) {
    ensure_loaded();
    return (i >= 0 && i < g_count) ? &g_set[i] : NULL;
}

const Nps5Addcont *nps5_addcont_find(const char *label, size_t n) {
    ensure_loaded();
    if (!label) return NULL;
    size_t len = strnlen(label, n);
    for (int i = 0; i < g_count; i++)
        if (strlen(g_set[i].label) == len && !memcmp(g_set[i].label, label, len)) return &g_set[i];
    return NULL;
}

const char *nps5_addcont_source(void) {
    ensure_loaded();
    return g_source;
}

void nps5_addcont_reset_for_test(void) {
    pthread_mutex_lock(&g_reset_mu);
    nps5_addcont_free_rows(g_set, g_count);
    free(g_set);
    g_set = NULL;
    g_count = 0;
    g_source[0] = 0;
    g_once = (pthread_once_t)PTHREAD_ONCE_INIT;
    pthread_mutex_unlock(&g_reset_mu);
}

// ------------------------------------------------------------------------------------------------- query log

// One line per call for the first few calls of each query (titles ask once or twice at boot), so a run log shows what
// the title asked and what it was told.
static void log_query(const char *what, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static void log_query(const char *what, const char *fmt, ...) {
    static pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER;
    static char names[8][64];
    static int counts[8], nn;
    pthread_mutex_lock(&mu);
    int k = -1;
    for (int i = 0; i < nn; i++)
        if (!strcmp(names[i], what)) k = i;
    if (k < 0 && nn < 8) {
        k = nn++;
        snprintf(names[k], sizeof names[k], "%s", what);
    }
    int show = k >= 0 && counts[k]++ < 8;
    pthread_mutex_unlock(&mu);
    if (!show) return;
    char msg[256];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(msg, sizeof msg, fmt, ap);
    va_end(ap);
    NPS5_LOG(NPS5_S_HLE, NPS5_L_INFO, "%s: %s", what, msg);
}

static void put_info(uint8_t *dst, const Nps5Addcont *a) {
    memset(dst, 0, NP_INFO_SIZE);
    memcpy(dst, a->label, strlen(a->label)); // label data[17] + padding[3], NUL-filled
    memcpy(dst + NP_LABEL_STRUCT, &a->package_type, 4);
    memcpy(dst + NP_LABEL_STRUCT + 4, &a->download_status, 4);
}

// ------------------------------------------------------------------------------------------------- libSceNpEntitlementAccess

// int sceNpEntitlementAccessGetAddcontEntitlementInfoList(SceNpServiceLabel, Info *list, uint32 listNum, uint32 *hitNum):
// every entitled add-on of the title. hitNum = the add-ons stored (all of them when list is NULL / listNum 0).
void shim_sceNpEntitlementAccessGetAddcontEntitlementInfoList(GuestContext *ctx) {
    uint32_t list_num = (uint32_t)ctx->rdx;
    uint32_t *hit = ctx->rcx ? (uint32_t *)NPS5_G2H(ctx, ctx->rcx) : NULL;
    uint8_t *list = ctx->rsi ? (uint8_t *)NPS5_G2H(ctx, ctx->rsi) : NULL;
    if (!hit || (ctx->rsi && !list) || (!ctx->rsi && list_num)) RET32(ctx, NP_ENT_ERROR_PARAMETER);
    int total = nps5_addcont_count();
    // Only the entries this call stores must lie in guest memory: listNum is the room the title declares, the bytes past
    // the stored entries are never touched (no add-ons = nothing written, as before this module, whatever listNum says).
    uint32_t stored = list && list_num ? (list_num < (uint32_t)total ? list_num : (uint32_t)total) : 0;
    if (stored && RECOMP_MEM_OK(ctx) &&
        (ctx->rsi >= ctx->mem_size || (uint64_t)stored * NP_INFO_SIZE > ctx->mem_size - ctx->rsi))
        RET32(ctx, NP_ENT_ERROR_PARAMETER);
    if (list && list_num) {
        for (uint32_t i = 0; i < stored; i++)
            put_info(list + (size_t)i * NP_INFO_SIZE, nps5_addcont_at((int)i));
        *hit = stored;
    } else {
        *hit = (uint32_t)total;
    }
    log_query("sceNpEntitlementAccessGetAddcontEntitlementInfoList", "service label %u, list room %u -> %u add-on(s)",
              (unsigned)(uint32_t)ctx->rdi, list_num, *hit);
    RET32(ctx, 0);
}

// int sceNpEntitlementAccessGetAddcontEntitlementInfo(SceNpServiceLabel, const Label *label, Info *info): one add-on.
void shim_sceNpEntitlementAccessGetAddcontEntitlementInfo(GuestContext *ctx) {
    const char *label = ctx->rsi ? (const char *)NPS5_G2H(ctx, ctx->rsi) : NULL;
    uint8_t *info = ctx->rdx ? (uint8_t *)NPS5_G2H(ctx, ctx->rdx) : NULL;
    if (!label || !info) RET32(ctx, NP_ENT_ERROR_PARAMETER);
    char shown[NP_LABEL_SIZE];
    snprintf(shown, sizeof shown, "%.*s", (int)strnlen(label, NP_LABEL_SIZE - 1), label);
    for (char *c = shown; *c; c++)
        if (!isprint((unsigned char)*c)) *c = '?';
    const Nps5Addcont *a = nps5_addcont_find(label, NP_LABEL_SIZE);
    if (!a) {
        log_query("sceNpEntitlementAccessGetAddcontEntitlementInfo", "%s -> not entitled", shown);
        RET32(ctx, NP_ENT_ERROR_NO_ENTITLEMENT);
    }
    put_info(info, a);
    log_query("sceNpEntitlementAccessGetAddcontEntitlementInfo", "%s -> entitled (package type %u, status %u)", shown,
              a->package_type, a->download_status);
    RET32(ctx, 0);
}

// int sceNpEntitlementAccessGetEntitlementKey(SceNpServiceLabel, const Label *label, Key *key): the 16-byte key that
// decrypts an add-on's own encrypted files. The manifest names entitlements, not keys (keys never leave the user's
// console), so an entitled add-on gets an all-zero key and success, the answer for an add-on that has no encrypted
// files of its own; a label that is not entitled keeps the console's NO_ENTITLEMENT.
void shim_sceNpEntitlementAccessGetEntitlementKey(GuestContext *ctx) {
    const char *label = ctx->rsi ? (const char *)NPS5_G2H(ctx, ctx->rsi) : NULL;
    uint8_t *key = ctx->rdx ? (uint8_t *)NPS5_G2H(ctx, ctx->rdx) : NULL;
    if (!label || !key) RET32(ctx, NP_ENT_ERROR_PARAMETER);
    const Nps5Addcont *a = nps5_addcont_find(label, NP_LABEL_SIZE);
    if (!a) RET32(ctx, NP_ENT_ERROR_NO_ENTITLEMENT);
    memset(key, 0, NP_KEY_SIZE);
    log_query("sceNpEntitlementAccessGetEntitlementKey", "%s -> entitled, no key known (zeros)", a->label);
    RET32(ctx, 0);
}
