// SPDX-License-Identifier: GPL-2.0-or-later
//
// NPS5_DMEM_RANGES=1 (kernel/memory/ps4_direct_mem.c "Range semantics"): sceKernelReleaseDirectMemory frees exactly
// [phys, phys+len) and sceKernelMapDirectMemory accepts any range allocated memory covers, as on the console.
// Synthetic sequences only (sizes and offsets made up for the test). Run twice by pkg/runtime/mem_vm_darwin_test.go
// (TestDmemRanges): `dmem_ranges_test ranges` with the word on checks the console results; `dmem_ranges_test legacy`
// with the word off is the negative control: the same sequences keep the old results (whole-allocation release, a
// map inside one allocation only), so the test would catch the word not taking effect.
#include "recomp_runtime.h"
#include "nps5_diag.h"
#include "nps5_mem.h"
#include "ps4_direct_mem.h"
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

int sceKernelAllocateDirectMemory(off_t, off_t, size_t, size_t, int, off_t *);
int sceKernelMapDirectMemory(GuestContext *, void **, size_t, int, int, off_t, size_t);
int sceKernelReleaseDirectMemory(off_t, size_t);
int sceKernelCheckedReleaseDirectMemory(off_t, size_t);
size_t sceKernelAvailableDirectMemorySize(void);
size_t sceKernelGetDirectMemorySize(void);

static int g_fail, g_checks;
#define CHECK(cond, ...)                                                                                               \
    do {                                                                                                               \
        g_checks++;                                                                                                    \
        if (!(cond)) {                                                                                                 \
            g_fail = 1;                                                                                                \
            printf("FAIL %s:%d: ", __FILE__, __LINE__);                                                                \
            printf(__VA_ARGS__);                                                                                       \
            printf("\n");                                                                                              \
        }                                                                                                              \
    } while (0)

#define MIB (1ULL << 20)
#define EINVAL_ORBIS 0x80020016
static GuestContext C;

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

static volatile uint8_t *host(uint64_t g) { return g_nps5_arena.bias + g; }

static off_t alloc(size_t len) {
    off_t p = -1;
    int rc = sceKernelAllocateDirectMemory(0, (off_t)sceKernelGetDirectMemorySize(), len, 64 * 1024, 0, &p);
    CHECK(rc == 0, "allocate %zu MiB rc=0x%x", len / MIB, rc);
    return rc == 0 ? p : -1;
}

// Maps [phys, phys+len) anywhere; returns the guest address or 0 (and the rc through *rcp).
static uint64_t map(off_t phys, size_t len, int *rcp) {
    void *a = NULL;
    int rc = sceKernelMapDirectMemory(&C, &a, len, 3, 0, phys, 64 * 1024);
    if (rcp) *rcp = rc;
    return rc == 0 ? (uint64_t)(uintptr_t)a : 0;
}

int main(int argc, char **argv) {
    setvbuf(stdout, NULL, _IONBF, 0);
    const bool ranges = argc > 1 && strcmp(argv[1], "ranges") == 0;
    const char *w = getenv("NPS5_DMEM_RANGES");
    if (ranges != (w && *w == '1')) {
        printf("FAIL: mode %s but NPS5_DMEM_RANGES=%s\n", argv[1], w ? w : "(unset)");
        return 1;
    }
    setup();
    const size_t total = sceKernelGetDirectMemorySize(), base = sceKernelAvailableDirectMemorySize();
    CHECK(base == total, "fresh direct memory: available %zu of %zu", base, total);
    int rc;

    // 1. Release the front of an allocation, then map the rest (the Cronos shape): the rest stays allocated and keeps
    //    its contents; the front is free.
    off_t a = alloc(8 * MIB);
    uint64_t va = map(a, 8 * MIB, &rc);
    CHECK(va, "map the 8 MiB allocation rc=0x%x", rc);
    if (va) host(va + 5 * MIB)[0] = 0x5a;
    rc = sceKernelReleaseDirectMemory(a, 2 * MIB);
    CHECK(rc == 0, "release the front 2 MiB rc=0x%x", rc);
    uint64_t vt = map(a + 2 * MIB, 6 * MIB, &rc);
    if (ranges) {
        CHECK(vt && rc == 0, "map the remaining 6 MiB after a front release rc=0x%x", rc);
        if (vt) CHECK(host(vt + 3 * MIB)[0] == 0x5a, "the remaining 6 MiB lost its contents");
        // The first mapping lost exactly its front 2 MiB: the back 6 MiB still alias the memory, the front is unmapped.
        if (va && vt) {
            host(va + 6 * MIB)[0] = 0xa5;
            CHECK(host(vt + 4 * MIB)[0] == 0xa5, "the old mapping's back 6 MiB no longer alias the memory");
            GuestVMExtent e;
            CHECK(!recomp_vm_query(&C, va, &e) || e.is_free, "the old mapping's released front 2 MiB is still mapped");
            CHECK(recomp_vm_query(&C, va + 2 * MIB, &e) && !e.is_free,
                  "the old mapping's back 6 MiB were unmapped too");
        }
        CHECK(sceKernelAvailableDirectMemorySize() == base - 6 * MIB,
              "available after front release: %zu MiB below fresh, want 6",
              (base - sceKernelAvailableDirectMemorySize()) / MIB);
        CHECK(!map(a, 2 * MIB, &rc) && rc == (int)EINVAL_ORBIS, "the released front must not map (rc=0x%x)", rc);
    } else {
        CHECK(!vt && rc == (int)EINVAL_ORBIS,
              "legacy: a front release frees the whole allocation, the rest must not map (rc=0x%x)", rc);
        CHECK(sceKernelAvailableDirectMemorySize() == base, "legacy: the whole allocation is free again");
    }

    // 2. Release the middle of an allocation: front and back stay allocated.
    off_t b = alloc(8 * MIB);
    rc = sceKernelReleaseDirectMemory(b + 2 * MIB, 2 * MIB);
    if (ranges) {
        CHECK(rc == 0, "release the middle 2 MiB rc=0x%x", rc);
        CHECK(map(b, 2 * MIB, &rc), "front of a middle-released allocation rc=0x%x", rc);
        CHECK(map(b + 4 * MIB, 4 * MIB, &rc), "back of a middle-released allocation rc=0x%x", rc);
        CHECK(!map(b + 2 * MIB, 2 * MIB, &rc) && rc == (int)EINVAL_ORBIS, "the released middle must not map (rc=0x%x)",
              rc);
        CHECK(!map(b, 8 * MIB, &rc), "a map across the released middle must fail (rc=0x%x)", rc);
    } else {
        CHECK(rc == (int)EINVAL_ORBIS, "legacy: a release that starts inside an allocation is EINVAL (rc=0x%x)", rc);
        CHECK(map(b + 2 * MIB, 2 * MIB, &rc), "legacy: the middle stays allocated rc=0x%x", rc);
    }

    // 3. Two adjacent allocations: one map across both; then one release over both frees both.
    off_t c1 = alloc(4 * MIB), c2 = alloc(4 * MIB);
    if (c2 == c1 + (off_t)(4 * MIB)) {
        uint64_t vc = map(c1, 8 * MIB, &rc);
        if (ranges)
            CHECK(vc, "map across two adjacent allocations rc=0x%x", rc);
        else
            CHECK(!vc && rc == (int)EINVAL_ORBIS, "legacy: a map across two allocations is EINVAL (rc=0x%x)", rc);
        const size_t before = sceKernelAvailableDirectMemorySize();
        rc = sceKernelReleaseDirectMemory(c1, 8 * MIB);
        CHECK(rc == 0, "release over two allocations rc=0x%x", rc);
        const size_t freed = sceKernelAvailableDirectMemorySize() - before;
        CHECK(freed == (ranges ? 8 : 4) * MIB, "release over two allocations freed %zu MiB, want %d", freed / MIB,
              ranges ? 8 : 4);
        uint64_t v2 = map(c2, 4 * MIB, &rc);
        if (ranges)
            CHECK(!v2, "the second allocation is released too");
        else
            CHECK(v2, "legacy: the second allocation stays (rc=0x%x)", rc);
        if (!ranges) sceKernelReleaseDirectMemory(c2, 4 * MIB);
    } else {
        CHECK(0, "allocations not adjacent: 0x%llx then 0x%llx", (unsigned long long)c1, (unsigned long long)c2);
    }

    // 4. Nothing allocated in the range: EINVAL in both modes. Checked release of a partly free range: EINVAL with the
    //    word, and nothing is freed.
    rc = sceKernelReleaseDirectMemory((off_t)(total - 4 * MIB), 2 * MIB);
    CHECK(rc == (int)EINVAL_ORBIS, "release of free memory rc=0x%x, want EINVAL", rc);
    if (ranges) {
        off_t d = alloc(4 * MIB);
        const size_t before = sceKernelAvailableDirectMemorySize();
        rc = sceKernelCheckedReleaseDirectMemory(d, 8 * MIB); // the back half is free
        CHECK(rc == (int)EINVAL_ORBIS, "checked release over free memory rc=0x%x, want EINVAL", rc);
        CHECK(sceKernelAvailableDirectMemorySize() == before, "a refused checked release freed memory");
        CHECK(sceKernelCheckedReleaseDirectMemory(d, 4 * MIB) == 0, "checked release of a whole allocation");
    }

    // 4b. Unaligned releases (not a multiple of 16 KiB) keep the whole-allocation behaviour in both modes: no block is
    //     split at an offset no allocation uses (rc-review 12-15). Same results with the word off = the control.
    {
        off_t e = alloc(4 * MIB);
        size_t before = sceKernelAvailableDirectMemorySize();
        rc = sceKernelReleaseDirectMemory(e + 0x100, 0x4000);
        CHECK(rc == (int)EINVAL_ORBIS, "unaligned start inside an allocation rc=0x%x, want EINVAL", rc);
        CHECK(sceKernelAvailableDirectMemorySize() == before, "an unaligned-start release freed memory");
        rc = sceKernelReleaseDirectMemory(e, 2 * MIB + 0x100);
        CHECK(rc == 0, "unaligned-length release of an allocation rc=0x%x", rc);
        CHECK(sceKernelAvailableDirectMemorySize() == before + 4 * MIB,
              "unaligned-length release freed %zu KiB, want the whole 4 MiB allocation",
              (sceKernelAvailableDirectMemorySize() - before) / 1024);
    }

    // 5. Release everything left: the free blocks merge back into all of direct memory.
    if (ranges) {
        CHECK(sceKernelReleaseDirectMemory(0, total) == 0, "release of all direct memory");
    } else {
        sceKernelReleaseDirectMemory(b, 8 * MIB);
    }
    CHECK(sceKernelAvailableDirectMemorySize() == total, "available %zu of %zu MiB after releasing everything",
          sceKernelAvailableDirectMemorySize() / MIB, total / MIB);
    off_t all = -1;
    rc = sceKernelAllocateDirectMemory(0, (off_t)total, total, 64 * 1024, 0, &all);
    CHECK(rc == 0 && all == 0, "one allocation of all direct memory after the releases (rc=0x%x): free blocks merged",
          rc);

    printf("%d checks, mode %s\n", g_checks, ranges ? "ranges" : "legacy");
    if (!g_fail) printf("DMEM RANGES OK\n");
    return g_fail;
}
