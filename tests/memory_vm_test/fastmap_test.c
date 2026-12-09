// SPDX-License-Identifier: GPL-2.0-or-later
//
// Differential test of NPS5_DMEM_FASTMAP=1 (docs/m1/memory.md "Fast map bookkeeping"): one randomized sequence of
// guest map / unmap / protect / query / rename / alias / release calls over the real arena (core/nps5_vm.c,
// core/nps5_mem.c, kernel/memory/ps4_direct_mem.c), printed as a transcript: every result and errno, every VM hook
// call in order (map, unmap, protect, alias), and every 100 calls the whole extent list, the direct-memory blocks
// and the crash-handler snapshot. pkg/runtime/mem_vm_darwin_test.go runs it with the switch off and on for several
// seeds and requires byte-identical transcripts; with the switch on it also checks the indexes against their lists
// after every call ("CHECK FAIL" lines, never printed with the switch off).
//
//   fastmap_test <seed> <calls>      the transcript
//   fastmap_test bench <pages>       maps <pages> 64 KiB direct pages side by side, then remaps / unmaps / queries
//                                    random ones; prints microseconds per call (no transcript)
// No guest or x86 code runs. Synthetic addresses and sizes only.
#include "recomp_runtime.h"
#include "nps5_diag.h"
#include "nps5_mem.h"
#include "ps4_direct_mem.h"
#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

int sceKernelAllocateDirectMemory(off_t, off_t, size_t, size_t, int, off_t *);
int sceKernelReleaseDirectMemory(off_t, size_t);
int sceKernelReserveVirtualRange(GuestContext *, void **, size_t, int, size_t);
int sceKernelMapDirectMemory(GuestContext *, void **, size_t, int, int, off_t, size_t);
int sceKernelMapNamedFlexibleMemory(GuestContext *, void **, size_t, int, int, const char *);
int sceKernelSetVirtualRangeName(GuestContext *, const void *, size_t, const char *);
int sceKernelQueryMemoryProtection(GuestContext *, const void *, void **, void **, int *);
int sceKernelVirtualQuery(GuestContext *, const void *, int, OrbisKernelVirtualQueryInfo *, size_t);
int sceKernelDirectMemoryQuery(off_t, int, OrbisDirectMemoryQueryInfo *, size_t);
int ps4_direct_mem_fastmap_check(void);

enum { FIXED = 0x10, NO_OVERWRITE = 0x80, EXCL = 0x4000 };
#define WIN_LO 0x3000000000ULL
#define WIN_LEN (64ULL << 20)
#define PHYS_LEN (256ULL << 20)

static GuestContext C;
static bool g_fast;
static int g_checkfail;

static void add_ext(uint64_t a, uint64_t s, bool fr, const char *n, int kind) {
    GuestVMExtent *e = calloc(1, sizeof(*e));
    e->addr = a;
    e->size = s;
    e->is_free = fr;
    e->kind = kind;
    if (n) strcpy(e->name, n);
    GuestVMExtent **pp = &C.vm_extents, *prev = NULL;
    while (*pp) {
        prev = *pp;
        pp = &(*pp)->next;
    }
    e->prev = prev;
    *pp = e;
}

static void setup(void) {
    char err[1024];
    if (nps5_mem_reserve(&nps5_mem_config, 0, err, sizeof err)) {
        printf("reserve: %s\n", err);
        exit(1);
    }
    C.mem_base = g_nps5_arena.bias;
    C.mem_size = g_nps5_arena.guest_hi;
    C.process_ctx = &C;
    pthread_mutex_init(&C.vm_mutex, NULL);
    uint64_t sys_end = 0x500000, top = nps5_mem_config.stack_top, len = nps5_mem_config.stack_len;
    add_ext(sys_end, top - len - NPS5_PAGE - sys_end, true, NULL, 0);
    add_ext(top - len - NPS5_PAGE, NPS5_PAGE, false, "stack_guard", NPS5_EXT_STACK_GUARD);
    add_ext(top - len, len, false, "main_stack", NPS5_EXT_MAIN_STACK);
    add_ext(top, g_nps5_arena.guest_hi - top, true, NULL, 0);
    nps5_mem_commit(top - len, len);
    g_nps5_vm_root = &C;
    recomp_vm_note_change();
}

static uint64_t g_rng;
static uint64_t rnd(void) { // xorshift64*
    g_rng ^= g_rng >> 12;
    g_rng ^= g_rng << 25;
    g_rng ^= g_rng >> 27;
    return g_rng * 0x2545F4914F6CDD1DULL;
}
static uint64_t pick(uint64_t n) { return n ? rnd() % n : 0; }

// ---- hooks: every call, in order ----
static void h_map(void *u, uint64_t a, uint64_t s, int prot, int kind, const char *name) {
    (void)u;
    printf("  H map %llx %llx p%x k%d %s\n", (unsigned long long)a, (unsigned long long)s, prot, kind,
           name ? name : "-");
}
static void h_unmap(void *u, uint64_t a, uint64_t s) {
    (void)u;
    printf("  H unmap %llx %llx\n", (unsigned long long)a, (unsigned long long)s);
}
static void h_protect(void *u, uint64_t a, uint64_t s, int prot, int kind, const char *name) {
    (void)u;
    printf("  H prot %llx %llx p%x k%d %s\n", (unsigned long long)a, (unsigned long long)s, prot, kind,
           name ? name : "-");
}
static void h_alias(void *u, uint64_t a, uint64_t b, uint64_t s) {
    (void)u;
    printf("  H alias %llx %llx %llx\n", (unsigned long long)a, (unsigned long long)b, (unsigned long long)s);
}

// ---- dumps ----
static void dump_extents(void) {
    pthread_mutex_lock(&C.vm_mutex);
    size_t n = 0;
    for (const GuestVMExtent *e = C.vm_extents; e; e = e->next, n++)
        printf("  E %llx %llx f%d k%d p%x fl%x mt%d b%d %s\n", (unsigned long long)e->addr, (unsigned long long)e->size,
               e->is_free, e->kind, e->prot, e->flags, e->mtype, e->busy, e->name);
    pthread_mutex_unlock(&C.vm_mutex);
    printf("  extents %zu\n", n);
}

static void dump_blocks(void) {
    off_t at = 0;
    for (int i = 0; i < 4096; i++) {
        OrbisDirectMemoryQueryInfo q;
        if (sceKernelDirectMemoryQuery(at, 1, &q, sizeof q) != 0) break;
        printf("  B %llx %llx\n", (unsigned long long)q.start, (unsigned long long)q.end);
        at = (off_t)q.end;
    }
}

static void dump_snapshot(void) {
    recomp_vm_snapshot_sync();
    char path[] = "/tmp/fastmap_snapXXXXXX";
    int fd = mkstemp(path);
    if (fd < 0) return;
    nps5_mem_dump_map(fd);
    lseek(fd, 0, SEEK_SET);
    FILE *f = fdopen(fd, "r");
    char line[256];
    bool first = true;
    while (f && fgets(line, sizeof line, f)) {
        if (first) {
            first = false;
            continue;
        } // the arena line carries host addresses
        printf("  S%s", line);
    }
    if (f) fclose(f);
    unlink(path);
}

static void check(int op) {
    if (!g_fast) return;
    const int a = recomp_vm_fastmap_check(&C), b = ps4_direct_mem_fastmap_check();
    if (a != 0 || b != 0) {
        printf("CHECK FAIL call %d: extent index %d, mapping index %d\n", op, a, b);
        g_checkfail++;
    }
}

// ---- the calls ----
typedef struct Blk {
    uint64_t phys, len;
} Blk;
static Blk g_blk[64];
static int g_nblk;
static const char *const kNames[] = {
    "heap_a", "heap_a", "streaming_pool_long_name_x", "streaming_pool_long_name_y", "gpu", "", "direct_mem", "t"};

static uint64_t pick_len(void) {
    static const uint64_t L[] = {0x4000,  0x8000,  0x10000, 0x10000,  0x10000,
                                 0x10000, 0x20000, 0x40000, 0x100000, 0x200000};
    return L[pick(sizeof L / sizeof L[0])];
}
static uint64_t pick_addr(void) {
    const uint64_t gran = pick(4) ? 0x10000 : 0x4000;
    return WIN_LO + pick(WIN_LEN / gran) * gran;
}
// An address to look up: often a page start or a page's last byte (extent edges), else anywhere in a 64 KiB slot.
static uint64_t pick_probe(void) {
    const uint64_t a = pick_addr(), r = pick(4);
    return r == 0 ? a : r == 1 ? a + pick(4) * 0x4000 - 1 : a + pick(0x10000);
}
static int pick_prot(void) {
    static const int P[] = {3, 3, 1, 0x33, 0x13, 0, 2, 0x32};
    return P[pick(8)];
}

static void op_alloc(void) {
    static const uint64_t L[] = {0x10000, 0x40000, 0x100000, 0x400000};
    const uint64_t len = L[pick(4)];
    off_t phys = -1;
    const off_t lo = (off_t)(pick(4) * (PHYS_LEN / 4));
    int rc = sceKernelAllocateDirectMemory(lo, (off_t)PHYS_LEN, len, pick(2) ? 0x10000 : 0x4000, 0, &phys);
    printf("alloc %llx %llx -> %x %llx\n", (unsigned long long)lo, (unsigned long long)len, rc,
           (unsigned long long)phys);
    if (rc == 0 && g_nblk < 64) g_blk[g_nblk++] = (Blk){(uint64_t)phys, len};
}

static void op_release(void) {
    if (!g_nblk || !pick(8)) {
        const off_t p = (off_t)(pick(PHYS_LEN / 0x10000) * 0x10000);
        printf("release %llx -> %x\n", (unsigned long long)p, sceKernelReleaseDirectMemory(p, 0x10000));
        return;
    }
    const int i = (int)pick((uint64_t)g_nblk);
    const Blk b = g_blk[i];
    g_blk[i] = g_blk[--g_nblk];
    printf("release %llx -> %x\n", (unsigned long long)b.phys, sceKernelReleaseDirectMemory((off_t)b.phys, b.len));
}

static void op_mapd(void) {
    uint64_t phys, len = pick_len();
    if (g_nblk && pick(16)) {
        const Blk b = g_blk[pick((uint64_t)g_nblk)];
        phys = b.phys + pick(b.len / 0x4000) * 0x4000;
        if (pick(8) && phys + len > b.phys + b.len) len = b.phys + b.len - phys; // mostly inside the block
    } else {
        phys = pick(PHYS_LEN / 0x10000) * 0x10000;
    }
    const uint64_t r = pick(20);
    int flags = r < 14 ? FIXED : r < 16 ? FIXED | EXCL : r < 17 ? FIXED | NO_OVERWRITE : 0;
    void *addr = (void *)(uintptr_t)(r < 19 ? pick_addr() : 0);
    const int prot = pick_prot();
    const size_t align = pick(3) ? 0 : 0x10000;
    int rc = sceKernelMapDirectMemory(&C, &addr, len, prot, flags, (off_t)phys, align);
    printf("mapd %llx %llx fl%x p%x -> %x %llx\n", (unsigned long long)phys, (unsigned long long)len, flags, prot, rc,
           (unsigned long long)(uintptr_t)addr);
}

static void op_reserve(void) {
    void *addr = (void *)(uintptr_t)(pick(4) ? pick_addr() : 0);
    const int flags = addr && pick(4) ? FIXED : 0;
    const uint64_t len = pick_len() * (1 + pick(4));
    int rc = sceKernelReserveVirtualRange(&C, &addr, len, flags, 0x10000);
    printf("reserve %llx fl%x -> %x %llx\n", (unsigned long long)len, flags, rc, (unsigned long long)(uintptr_t)addr);
}

static void op_flex(void) {
    void *addr = (void *)(uintptr_t)pick_addr();
    const int flags = pick(5) ? FIXED : FIXED | EXCL;
    const uint64_t len = pick_len();
    const char *name = kNames[pick(8)];
    int rc = sceKernelMapNamedFlexibleMemory(&C, &addr, len, pick_prot(), flags, name);
    printf("flex %llx fl%x %s -> %x %llx\n", (unsigned long long)len, flags, name, rc,
           (unsigned long long)(uintptr_t)addr);
}

static void op_free(void) {
    uint64_t a = pick_addr();
    if (!pick(8)) a += pick(0x4000);
    const uint64_t len = pick(6) ? pick_len() : pick_len() * 8 + pick(0x4000);
    errno = 0;
    int rc = recomp_vm_free(&C, a, len);
    printf("free %llx %llx -> %d e%d\n", (unsigned long long)a, (unsigned long long)len, rc, rc ? errno : 0);
}

static void op_protect(void) {
    uint64_t a = pick_addr();
    if (!pick(8)) a += pick(0x4000);
    const uint64_t len = pick_len();
    const int prot = pick_prot();
    const int mt = pick(3) ? -1 : (int)pick(4);
    printf("protect %llx %llx p%x mt%d -> %d\n", (unsigned long long)a, (unsigned long long)len, prot, mt,
           recomp_vm_protect(&C, a, len, prot, mt));
}

static void op_query(void) {
    const uint64_t a = pick_probe();
    GuestVMExtent e;
    if (recomp_vm_query(&C, a, &e))
        printf("query %llx -> %llx %llx f%d k%d p%x fl%x mt%d %s\n", (unsigned long long)a, (unsigned long long)e.addr,
               (unsigned long long)e.size, e.is_free, e.kind, e.prot, e.flags, e.mtype, e.name);
    else
        printf("query %llx -> none\n", (unsigned long long)a);
    OrbisKernelVirtualQueryInfo q;
    memset(&q, 0, sizeof q);
    int rc = sceKernelVirtualQuery(&C, (const void *)(uintptr_t)a, 0, &q, sizeof q);
    printf("vquery %llx -> %d %llx %llx o%llx p%x fl%x c%u d%u x%u %s\n", (unsigned long long)a, rc,
           (unsigned long long)(uintptr_t)q.start, (unsigned long long)(uintptr_t)q.end, (unsigned long long)q.offset,
           q.prot, q.flags, q.isCommitted, q.isDirectMemory, q.isFlexibleMemory, q.name);
    void *s = NULL, *en = NULL;
    int prot = 0;
    rc = sceKernelQueryMemoryProtection(&C, (const void *)(uintptr_t)a, &s, &en, &prot);
    printf("qprot %llx -> %d %llx %llx p%x\n", (unsigned long long)a, rc, (unsigned long long)(uintptr_t)s,
           (unsigned long long)(uintptr_t)en, prot);
}

static void op_rename(void) {
    const uint64_t a = pick_addr(), len = pick_len();
    const char *name = kNames[pick(8)];
    printf("rename %llx %llx %s -> %x\n", (unsigned long long)a, (unsigned long long)len, name,
           sceKernelSetVirtualRangeName(&C, (const void *)(uintptr_t)a, len, name));
}

static void op_unmapped(void) {
    static uint64_t r[8192][2];
    const size_t n = recomp_vm_unmapped_ranges(&C, r, 8192, NULL);
    uint64_t h = 1469598103934665603ULL;
    for (size_t i = 0; i < n && i < 8192; i++)
        h = (h ^ r[i][0] ^ (r[i][1] << 1)) * 1099511628211ULL;
    printf("unmapped %zu %llx\n", n, (unsigned long long)h);
}

static void op_classify(void) {
    const uint64_t a = pick_probe();
    recomp_vm_snapshot_sync();
    Nps5FaultInfo fi;
    nps5_mem_classify((uint64_t)(uintptr_t)g_nps5_arena.bias + a, &fi);
    printf("classify %llx -> %d %llx %llx %s t%d\n", (unsigned long long)a, (int)fi.cls, (unsigned long long)fi.lo,
           (unsigned long long)fi.hi, fi.name, fi.truncated);
}

// The reader-side flush (crash-handler path): a fresh change is seen without a sync, and while vm_mutex is held
// (as when a thread crashes inside the VM code) the last published snapshot stays. Same output in both modes
// except the held-lock case, which only the fast mode checks (the slow mode published at once).
static void flush_hook_case(void) {
    recomp_vm_snapshot_sync();
    void *addr = (void *)(uintptr_t)(WIN_LO + WIN_LEN + 0x100000);
    int rc = sceKernelMapNamedFlexibleMemory(&C, &addr, 0x10000, 3, FIXED, "flush_case");
    Nps5FaultInfo fi;
    nps5_mem_classify((uint64_t)(uintptr_t)g_nps5_arena.bias + (uint64_t)(uintptr_t)addr, &fi);
    printf("flushcase map -> %x cls %d %s\n", rc, (int)fi.cls, fi.name);
    if (!g_fast) {
        recomp_vm_free(&C, (uint64_t)(uintptr_t)addr, 0x10000);
        printf("flushcase free\n");
        return;
    }
    // fast only: a change made just now is not published yet (inside the snapshot interval)...
    recomp_vm_free(&C, (uint64_t)(uintptr_t)addr, 0x10000);
    pthread_mutex_lock(&C.vm_mutex); // ...and a reader that finds vm_mutex held keeps the published snapshot
    nps5_mem_classify((uint64_t)(uintptr_t)g_nps5_arena.bias + (uint64_t)(uintptr_t)addr, &fi);
    pthread_mutex_unlock(&C.vm_mutex);
    const char *sm = getenv("NPS5_DMEM_FASTMAP_SNAP_MS");
    const bool stale_ok = fi.cls == NPS5_FA_MAPPED || (sm && strcmp(sm, "0") == 0); // 0 ms: published at once
    if (!stale_ok) {
        printf("CHECK FAIL flush case: held lock did not keep the published snapshot\n");
        g_checkfail++;
    }
    nps5_mem_classify((uint64_t)(uintptr_t)g_nps5_arena.bias + (uint64_t)(uintptr_t)addr, &fi);
    if (fi.cls != NPS5_FA_UNMAPPED) {
        printf("CHECK FAIL flush case: flush did not publish the unmap\n");
        g_checkfail++;
    }
    printf("flushcase free\n");
}

static void edge_cases(void) {
    // The main stack is pinned: an unmap or MAP_FIXED over it is refused without a change.
    const uint64_t top = nps5_mem_config.stack_top, len = nps5_mem_config.stack_len;
    errno = 0;
    int rc = recomp_vm_free(&C, top - len - NPS5_PAGE, 0x20000);
    printf("edge free stack -> %d e%d\n", rc, errno);
    void *addr = (void *)(uintptr_t)(top - len);
    rc = sceKernelMapNamedFlexibleMemory(&C, &addr, 0x10000, 3, FIXED, "over_stack");
    printf("edge map over stack -> %x\n", rc);
    // A range that wraps, a zero length, an address past the window.
    printf("edge free wrap -> %d\n", recomp_vm_free(&C, WIN_LO, UINT64_MAX - 0x100));
    printf("edge protect wrap -> %d\n", recomp_vm_protect(&C, WIN_LO, UINT64_MAX - 0x100, 3, -1));
    GuestVMExtent e;
    printf("edge query beyond -> %d\n", recomp_vm_query(&C, g_nps5_arena.guest_hi + 0x1000, &e));
    printf("edge query 0 -> %d\n", recomp_vm_query(&C, 0, &e));
}

static double now_us(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1e6 + ts.tv_nsec / 1e3;
}

// Maps `pages` 64 KiB direct pages side by side (the Snowdrop heap pattern), then times random MAP_FIXED remaps,
// munmaps + maps, and queries. Not compared between modes.
static int bench(long pages) {
    off_t phys = 0;
    const uint64_t span = (uint64_t)pages * 0x10000;
    if (sceKernelAllocateDirectMemory(0, (off_t)(span + 0x10000), span, 0x10000, 0, &phys) != 0) {
        printf("bench: alloc failed\n");
        return 1;
    }
    void *r = (void *)(uintptr_t)WIN_LO;
    if (sceKernelReserveVirtualRange(&C, &r, span, FIXED, 0x10000) != 0) {
        printf("bench: reserve failed\n");
        return 1;
    }
    double t0 = now_us();
    for (long i = 0; i < pages; i++) {
        void *a = (void *)(uintptr_t)(WIN_LO + (uint64_t)i * 0x10000);
        if (sceKernelMapDirectMemory(&C, &a, 0x10000, 0x33, FIXED, phys + (off_t)i * 0x10000, 0) != 0) {
            printf("bench: map %ld failed\n", i);
            return 1;
        }
    }
    double t1 = now_us();
    const int n = 4000;
    for (int i = 0; i < n; i++) {
        const uint64_t k = pick((uint64_t)pages), j = pick((uint64_t)pages);
        void *a = (void *)(uintptr_t)(WIN_LO + k * 0x10000);
        if (sceKernelMapDirectMemory(&C, &a, 0x10000, 0x33, FIXED, phys + (off_t)(j * 0x10000), 0) != 0) {
            printf("bench: remap failed\n");
            return 1;
        }
    }
    double t2 = now_us();
    for (int i = 0; i < n; i++) {
        const uint64_t k = pick((uint64_t)pages);
        recomp_vm_free(&C, WIN_LO + k * 0x10000, 0x10000);
        void *a = (void *)(uintptr_t)(WIN_LO + k * 0x10000);
        if (sceKernelMapDirectMemory(&C, &a, 0x10000, 0x33, FIXED, phys + (off_t)(k * 0x10000), 0) != 0) {
            printf("bench: map after free failed\n");
            return 1;
        }
    }
    double t3 = now_us();
    GuestVMExtent e;
    size_t hits = 0;
    for (int i = 0; i < n; i++)
        hits += recomp_vm_query(&C, WIN_LO + pick((uint64_t)pages) * 0x10000, &e);
    double t4 = now_us();
    printf("bench fast=%d pages=%ld: initial map %.1f us/call, MAP_FIXED remap %.1f us/call, munmap+map %.1f us/pair, "
           "query %.2f us/call (%zu hits)\n",
           g_fast, pages, (t1 - t0) / pages, (t2 - t1) / n, (t3 - t2) / n, (t4 - t3) / n, hits);
    if (g_fast) {
        const int a = recomp_vm_fastmap_check(&C), b = ps4_direct_mem_fastmap_check();
        if (a || b) {
            printf("CHECK FAIL bench: extent index %d, mapping index %d\n", a, b);
            return 1;
        }
    }
    return 0;
}

int main(int argc, char **argv) {
    static char obuf[1 << 16];
    setvbuf(stdout, obuf, _IOFBF, sizeof obuf);
    g_fast = recomp_vm_fastmap_enabled();
    setup();
    if (argc >= 3 && strcmp(argv[1], "bench") == 0) {
        g_rng = 0x9E3779B97F4A7C15ULL;
        const int rc = bench(atol(argv[2]));
        fflush(stdout);
        return rc;
    }
    g_rng = (argc >= 2 ? strtoull(argv[1], NULL, 0) : 1) * 0x9E3779B97F4A7C15ULL + 1;
    const int ops = argc >= 3 ? atoi(argv[2]) : 3000;
    Nps5VmHooks h = {0};
    h.on_map = h_map;
    h.on_unmap = h_unmap;
    h.on_protect = h_protect;
    h.on_alias = h_alias;
    const int hid = recomp_vm_hooks_register(&h);
    printf("hooks %d\n", hid >= 0);
    edge_cases();
    for (int i = 0; i < ops; i++) {
        const uint64_t r = pick(100);
        if (r < 8)
            op_alloc();
        else if (r < 11)
            op_release();
        else if (r < 51)
            op_mapd();
        else if (r < 55)
            op_reserve();
        else if (r < 61)
            op_flex();
        else if (r < 75)
            op_free();
        else if (r < 82)
            op_protect();
        else if (r < 90)
            op_query();
        else if (r < 93)
            op_rename();
        else if (r < 96)
            op_unmapped();
        else
            op_classify();
        check(i);
        if (i % 100 == 99) {
            printf("dump %d\n", i);
            dump_extents();
            dump_blocks();
            dump_snapshot();
        }
    }
    flush_hook_case();
    check(ops);
    recomp_vm_hooks_unregister(hid);
    printf("dump end\n");
    dump_extents();
    dump_blocks();
    dump_snapshot();
    printf(g_checkfail ? "FASTMAP CHECK FAIL\n" : "FASTMAP DONE\n");
    fflush(stdout);
    return g_checkfail ? 1 : 0;
}
