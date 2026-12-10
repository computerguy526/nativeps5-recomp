// SPDX-License-Identifier: GPL-2.0-or-later
// Host unit test of the add-on (downloadable content) entitlements (pkg/runtime/modules/libSceAppContent/nps5_addcont.c):
// the nps5addcont/1 manifest parser, the manifest switch (NPS5_ADDCONT_MANIFEST, off), and the libSceNpEntitlementAccess
// add-on queries over a fake GuestContext (shims called directly; synthetic labels; no guest code runs). Built by
// tools/addcont_unit.sh.
#include "nps5_addcont.h"
#include "nps5_diag.h"
#include "recomp_runtime.h"
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#if defined(__APPLE__)
#include <mach-o/dyld.h>
#endif

uint8_t g_nps5_level[NPS5_S_COUNT];
static int g_logs;
static char g_last_log[512];
void nps5_log(int s, int l, const char *fmt, ...) {
    (void)s;
    (void)l;
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(g_last_log, sizeof g_last_log, fmt, ap);
    va_end(ap);
    g_logs++;
}

#define ARENA (1ULL << 20)
static GuestContext *C;
static int fails;
#define H(a) ((uint8_t *)C->mem_base + (a))
#define CHECK(c)                                                                                                       \
    do {                                                                                                               \
        if (!(c)) {                                                                                                    \
            printf("FAIL %s:%d %s\n", __FILE__, __LINE__, #c);                                                         \
            fails++;                                                                                                   \
        }                                                                                                              \
    } while (0)
#define CALL(fn)                                                                                                       \
    do {                                                                                                               \
        uint64_t rsp0 = C->rsp;                                                                                        \
        fn(C);                                                                                                         \
        if (C->rsp != rsp0 + 8) {                                                                                      \
            printf("FAIL %s:%d rsp\n", __FILE__, __LINE__);                                                            \
            fails++;                                                                                                   \
        }                                                                                                              \
        C->rsp = rsp0;                                                                                                 \
    } while (0)
#define RET32 ((uint32_t)C->rax)
#define E_PARAM 0x817D0002u
#define E_NOENT 0x817D0007u

void shim_sceNpEntitlementAccessGetAddcontEntitlementInfoList(GuestContext *);
void shim_sceNpEntitlementAccessGetAddcontEntitlementInfo(GuestContext *);
void shim_sceNpEntitlementAccessGetEntitlementKey(GuestContext *);

static void regs(uint64_t a, uint64_t b, uint64_t c, uint64_t d) {
    C->rdi = a;
    C->rsi = b;
    C->rdx = c;
    C->rcx = d;
    C->rax = 0xdead;
}
static uint32_t u32(uint64_t g) {
    uint32_t v;
    memcpy(&v, H(g), 4);
    return v;
}

static void test_parse(void) {
    Nps5Addcont a[8];
    int bad = -1;
    const char *ok = "\n# nps5addcont/1\r\n# label\tcontent_id\tpackage_type\tdownload_status\n"
                     "ADDONA0000000001\tUP0000-PPSA00000_00-ADDONA0000000001\t3\t4\r\n"
                     "B\t-\t2\t0\textra column\n";
    CHECK(nps5_addcont_parse(ok, a, 8, &bad) == 2 && bad == 0);
    CHECK(!strcmp(a[0].label, "ADDONA0000000001") && !strcmp(a[0].content_id, "UP0000-PPSA00000_00-ADDONA0000000001"));
    CHECK(a[0].package_type == 3 && a[0].download_status == 4);
    CHECK(!strcmp(a[1].label, "B") && a[1].content_id[0] == 0 && a[1].package_type == 2 && a[1].download_status == 0);
    // rows that break a rule are skipped and counted: a 17-character label, a type above 6, a status above 4, too few
    // columns, a path in the content id, a duplicate label, a space in a label
    const char *mixed = "# nps5addcont/1\n"
                        "ADDONA00000000017\t-\t3\t4\n"
                        "OK1\t-\t7\t4\n"
                        "OK2\t-\t3\t5\n"
                        "OK3\t-\t3\n"
                        "OK4\t../../x\t3\t4\n"
                        "GOOD\t-\t3\t4\n"
                        "GOOD\t-\t2\t4\n"
                        "HAS SPACE\t-\t3\t4\n";
    CHECK(nps5_addcont_parse(mixed, a, 8, &bad) == 1 && bad == 7 && !strcmp(a[0].label, "GOOD"));
    CHECK(nps5_addcont_parse("LABEL\t-\t3\t4\n", a, 8, &bad) == -1); // no format line
    CHECK(nps5_addcont_parse("# nps5addcont/2\nLABEL\t-\t3\t4\n", a, 8, &bad) == -1);
    CHECK(nps5_addcont_parse("", a, 8, &bad) == -1 && nps5_addcont_parse(NULL, a, 8, &bad) == -1);
    CHECK(nps5_addcont_parse("# nps5addcont/1\n", a, 8, &bad) == 0); // a manifest with no add-on
    CHECK(nps5_addcont_parse("# nps5addcont/1\nA\t-\t3\t4\nB\t-\t3\t4\nC\t-\t3\t4\n", a, 2, &bad) == 2 && bad == 1);
    printf("addcont: parser ok\n");
}

static char g_dir[256];
static const char *write_manifest(const char *name, const char *text) {
    static char p[512];
    snprintf(p, sizeof p, "%s/%s", g_dir, name);
    FILE *f = fopen(p, "w");
    fputs(text, f);
    fclose(f);
    return p;
}

// Without a manifest (switched off, or a path that does not exist) every query answers as before: nothing is entitled.
static void test_no_addons(const char *how) {
    nps5_addcont_reset_for_test();
    setenv("NPS5_ADDCONT_MANIFEST", how, 1);
    const uint64_t LIST = 0x1000, HIT = 0x2000, LAB = 0x3000, INFO = 0x4000, KEY = 0x5000;
    memset(H(LIST), 0x5a, 28 * 4);
    memset(H(HIT), 0x5a, 4);
    regs(0, LIST, 4, HIT);
    CALL(shim_sceNpEntitlementAccessGetAddcontEntitlementInfoList);
    CHECK(RET32 == 0 && u32(HIT) == 0 && H(LIST)[0] == 0x5a);
    regs(0, 0, 0, HIT);
    CALL(shim_sceNpEntitlementAccessGetAddcontEntitlementInfoList);
    CHECK(RET32 == 0 && u32(HIT) == 0);
    memset(H(LAB), 0, 20);
    strcpy((char *)H(LAB), "ADDONA0000000001");
    regs(0, LAB, INFO, 0);
    CALL(shim_sceNpEntitlementAccessGetAddcontEntitlementInfo);
    CHECK(RET32 == E_NOENT);
    regs(0, LAB, KEY, 0);
    CALL(shim_sceNpEntitlementAccessGetEntitlementKey);
    CHECK(RET32 == E_NOENT);
    CHECK(nps5_addcont_count() == 0 && nps5_addcont_source()[0] == 0);
}

static void test_addons(void) {
    nps5_addcont_reset_for_test();
    setenv("NPS5_ADDCONT_MANIFEST",
           write_manifest("two.tsv", "# nps5addcont/1\nADDONA0000000001\tUP0000-PPSA00000_00-ADDONA0000000001\t3\t4\n"
                                     "ADDONB0000000002\tUP0000-PPSA00000_00-ADDONB0000000002\t2\t4\n"),
           1);
    const uint64_t LIST = 0x1000, HIT = 0x2000, LAB = 0x3000, INFO = 0x4000, KEY = 0x5000;
    // count first (no list), as titles do before they size the array
    regs(7, 0, 0, HIT);
    CALL(shim_sceNpEntitlementAccessGetAddcontEntitlementInfoList);
    CHECK(RET32 == 0 && u32(HIT) == 2);
    CHECK(strstr(g_last_log, "-> 2 add-on(s)") != NULL);
    // room for one: one stored, the slot after it untouched
    memset(H(LIST), 0x5a, 28 * 4);
    regs(0, LIST, 1, HIT);
    CALL(shim_sceNpEntitlementAccessGetAddcontEntitlementInfoList);
    CHECK(RET32 == 0 && u32(HIT) == 1);
    CHECK(!memcmp(H(LIST), "ADDONA0000000001\0\0\0\0", 20) && u32(LIST + 20) == 3 && u32(LIST + 24) == 4);
    CHECK(H(LIST + 28)[0] == 0x5a);
    // room for four: both, in manifest order
    regs(0, LIST, 4, HIT);
    CALL(shim_sceNpEntitlementAccessGetAddcontEntitlementInfoList);
    CHECK(RET32 == 0 && u32(HIT) == 2);
    CHECK(!strcmp((char *)H(LIST + 28), "ADDONB0000000002") && u32(LIST + 48) == 2 && u32(LIST + 52) == 4);
    // parameters: no hit count, a list without room, room without a list
    regs(0, LIST, 4, 0);
    CALL(shim_sceNpEntitlementAccessGetAddcontEntitlementInfoList);
    CHECK(RET32 == E_PARAM);
    regs(0, 0, 4, HIT);
    CALL(shim_sceNpEntitlementAccessGetAddcontEntitlementInfoList);
    CHECK(RET32 == E_PARAM);
    // the guest-memory bound covers the entries stored, not the declared room: both fit in the last 56 bytes with a room of
    // 1000; one entry of room in the last 28 bytes takes one; the last 28 bytes with room for both is refused, nothing written
    memset(H(ARENA - 56), 0x5a, 56);
    regs(0, ARENA - 56, 1000, HIT);
    CALL(shim_sceNpEntitlementAccessGetAddcontEntitlementInfoList);
    CHECK(RET32 == 0 && u32(HIT) == 2 && !strcmp((char *)H(ARENA - 56), "ADDONA0000000001") &&
          !strcmp((char *)H(ARENA - 28), "ADDONB0000000002") && u32(ARENA - 4) == 4);
    memset(H(ARENA - 28), 0x5a, 28);
    regs(0, ARENA - 28, 1, HIT);
    CALL(shim_sceNpEntitlementAccessGetAddcontEntitlementInfoList);
    CHECK(RET32 == 0 && u32(HIT) == 1 && !strcmp((char *)H(ARENA - 28), "ADDONA0000000001"));
    memset(H(ARENA - 28), 0x5a, 28);
    memset(H(HIT), 0x5a, 4);
    regs(0, ARENA - 28, 2, HIT);
    CALL(shim_sceNpEntitlementAccessGetAddcontEntitlementInfoList);
    CHECK(RET32 == E_PARAM && H(ARENA - 28)[0] == 0x5a && H(HIT)[0] == 0x5a);
    regs(0, ARENA + 64, 1, HIT);
    CALL(shim_sceNpEntitlementAccessGetAddcontEntitlementInfoList);
    CHECK(RET32 == E_PARAM);
    // one add-on by label; the label buffer is 17 bytes + padding, compared up to its NUL
    memset(H(LAB), 0, 20);
    strcpy((char *)H(LAB), "ADDONB0000000002");
    memset(H(INFO), 0x5a, 28);
    regs(0, LAB, INFO, 0);
    CALL(shim_sceNpEntitlementAccessGetAddcontEntitlementInfo);
    CHECK(RET32 == 0 && !strcmp((char *)H(INFO), "ADDONB0000000002") && H(INFO + 16)[0] == 0 && H(INFO + 19)[0] == 0);
    CHECK(u32(INFO + 20) == 2 && u32(INFO + 24) == 4);
    CHECK(strstr(g_last_log, "ADDONB0000000002 -> entitled") != NULL);
    // a prefix of a listed label, a longer label and an unlisted one are not entitled
    memset(H(LAB), 0, 20);
    strcpy((char *)H(LAB), "ADDONB");
    regs(0, LAB, INFO, 0);
    CALL(shim_sceNpEntitlementAccessGetAddcontEntitlementInfo);
    CHECK(RET32 == E_NOENT);
    memset(H(LAB), 0, 20);
    memcpy(H(LAB), "ADDONB0000000002X", 17); // 17 characters, no NUL in the label bytes
    regs(0, LAB, INFO, 0);
    CALL(shim_sceNpEntitlementAccessGetAddcontEntitlementInfo);
    CHECK(RET32 == E_NOENT);
    memset(H(LAB), 0, 20);
    strcpy((char *)H(LAB), "NOTOWNED00000000");
    regs(0, LAB, INFO, 0);
    CALL(shim_sceNpEntitlementAccessGetAddcontEntitlementInfo);
    CHECK(RET32 == E_NOENT);
    regs(0, 0, INFO, 0);
    CALL(shim_sceNpEntitlementAccessGetAddcontEntitlementInfo);
    CHECK(RET32 == E_PARAM);
    regs(0, LAB, 0, 0);
    CALL(shim_sceNpEntitlementAccessGetAddcontEntitlementInfo);
    CHECK(RET32 == E_PARAM);
    // entitlement key: an entitled add-on (service label 0 is a valid label) gets success and a zero key
    memset(H(LAB), 0, 20);
    strcpy((char *)H(LAB), "ADDONA0000000001");
    memset(H(KEY), 0x77, 16);
    regs(0, LAB, KEY, 0);
    CALL(shim_sceNpEntitlementAccessGetEntitlementKey);
    CHECK(RET32 == 0 && H(KEY)[0] == 0 && H(KEY)[15] == 0);
    strcpy((char *)H(LAB), "NOTOWNED00000000");
    regs(0, LAB, KEY, 0);
    CALL(shim_sceNpEntitlementAccessGetEntitlementKey);
    CHECK(RET32 == E_NOENT);
    regs(0, LAB, 0, 0);
    CALL(shim_sceNpEntitlementAccessGetEntitlementKey);
    CHECK(RET32 == E_PARAM);
    CHECK(nps5_addcont_find("ADDONA0000000001", 17) != NULL && nps5_addcont_find("ADDONA000000000", 17) == NULL);
    CHECK(strstr(nps5_addcont_source(), "two.tsv") != NULL);
    printf("addcont: entitlement queries ok\n");
}

// Without add-ons a list at the end of guest memory with a declared room far beyond it gets the old answer (0, no
// add-ons, nothing written), not a parameter error: only the entries stored must lie in guest memory. (Runs after
// test_addons: the query log shows the first 8 calls of each query, and test_addons checks the log of its first call.)
static void test_no_addons_tail(void) {
    nps5_addcont_reset_for_test();
    setenv("NPS5_ADDCONT_MANIFEST", "off", 1);
    const uint64_t TAIL = ARENA - 28, HIT = 0x2000;
    memset(H(TAIL), 0x5a, 28);
    memset(H(HIT), 0x5a, 4);
    regs(0, TAIL, 1000, HIT);
    CALL(shim_sceNpEntitlementAccessGetAddcontEntitlementInfoList);
    CHECK(RET32 == 0 && u32(HIT) == 0 && H(TAIL)[0] == 0x5a);
}

// A file that is not a manifest of ours is ignored (no add-on), with a warning.
static void test_not_a_manifest(void) {
    nps5_addcont_reset_for_test();
    setenv("NPS5_ADDCONT_MANIFEST", write_manifest("other.txt", "ADDONA0000000001\n"), 1);
    int before = g_logs;
    CHECK(nps5_addcont_count() == 0 && g_logs == before + 1 && strstr(g_last_log, "not an nps5addcont/1") != NULL);
}

#if defined(__APPLE__)
// The player's path: no NPS5_ADDCONT_MANIFEST, the manifest `nps5 build` bundled in <app>/Contents/Resources is found from the
// executable in <app>/Contents/MacOS. A copy of this test runs from a synthetic bundle (child mode "--bundled <want>"): with the
// manifest it sees its one add-on, without it none and no warning (a build without add-ons has no file).
static int bundled_child(int want) {
    unsetenv("NPS5_ADDCONT_MANIFEST");
    int n = nps5_addcont_count();
    const char *src = nps5_addcont_source();
    int ok = n == want && g_logs == (want ? 1 : 0) &&
             (want ? strstr(src, "/Contents/MacOS/../Resources/addcont.tsv") != NULL &&
                         nps5_addcont_find("BUNDLEDADDON0001", 17) != NULL
                   : src[0] == 0);
    printf("addcont: bundled manifest (%d wanted): %s (%d add-on(s), source \"%s\", %d log line(s))\n", want,
           ok ? "ok" : "FAILED", n, src, g_logs);
    return ok ? 0 : 1;
}

static void test_bundled(void) {
    char self[1024], real[1024], c[700], cmd[3000];
    uint32_t sz = sizeof self;
    if (_NSGetExecutablePath(self, &sz) != 0 || !realpath(self, real)) {
        CHECK(!"own executable path");
        return;
    }
    snprintf(c, sizeof c, "%s/T.app/Contents", g_dir);
    snprintf(cmd, sizeof cmd, "mkdir -p '%s/MacOS' '%s/Resources' && cp '%s' '%s/MacOS/addcont_unit'", c, c, real, c);
    CHECK(system(cmd) == 0);
    char man[800];
    snprintf(man, sizeof man, "%s/Resources/addcont.tsv", c);
    FILE *f = fopen(man, "w");
    if (!f) {
        CHECK(!"write the bundled manifest");
        return;
    }
    fputs("# nps5addcont/1\nBUNDLEDADDON0001\tUP0000-PPSA00000_00-BUNDLEDADDON0001\t3\t4\n", f);
    fclose(f);
    snprintf(cmd, sizeof cmd, "env -u NPS5_ADDCONT_MANIFEST '%s/MacOS/addcont_unit' --bundled 1", c);
    CHECK(system(cmd) == 0);
    unlink(man);
    snprintf(cmd, sizeof cmd, "env -u NPS5_ADDCONT_MANIFEST '%s/MacOS/addcont_unit' --bundled 0", c);
    CHECK(system(cmd) == 0);
}
#endif

int main(int argc, char **argv) {
    g_nps5_level[NPS5_S_HLE] = 0; // let every level through to the recording nps5_log above
#if defined(__APPLE__)
    if (argc == 3 && !strcmp(argv[1], "--bundled")) return bundled_child(atoi(argv[2]));
#else
    (void)argc;
    (void)argv;
#endif
    C = calloc(1, sizeof *C);
    C->mem_base = calloc(1, ARENA);
    C->mem_size = ARENA;
    C->rsp = 0x8000;
    snprintf(g_dir, sizeof g_dir, "%s/addcont_unit.XXXXXX", getenv("TMPDIR") ? getenv("TMPDIR") : "/tmp");
    if (!mkdtemp(g_dir)) {
        perror("mkdtemp");
        return 2;
    }
    test_parse();
    test_no_addons("off");
    test_no_addons("0");
    test_no_addons("/nonexistent/addcont.tsv");
    test_addons();
    test_no_addons_tail();
    test_not_a_manifest();
    printf("addcont: no-manifest answers unchanged ok\n");
#if defined(__APPLE__)
    test_bundled();
#endif
    char cmd[600];
    snprintf(cmd, sizeof cmd, "rm -rf '%s'", g_dir);
    (void)system(cmd);
    if (fails) {
        printf("addcont_unit: %d FAILED\n", fails);
        return 1;
    }
    printf("addcont_unit: all ok\n");
    return 0;
}
