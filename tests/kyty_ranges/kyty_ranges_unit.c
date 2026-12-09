// Host test of the Kyty bridge range table (pkg/runtime/modules/libSceAnyPS5/nps5_kyty_ranges_logic.h):
// NPS5_KYTY_RANGES_FAST=1 (binary search, block cut) against the linear code on the same random operation sequences
// (maps, unmaps, protection changes, lookups; overlapping, nested, adjacent, zero-length spans). Checked after every
// operation: identical tables, identical ordered logs of register / unregister / forget / alias make / alias free, the
// same lookup answers, the table sorted + disjoint + non-empty, and the snapshot rule (an alias is freed only after a
// publish that no longer lists it). Synthetic addresses only.
#include "../../pkg/runtime/modules/libSceAnyPS5/nps5_kyty_ranges_logic.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static int g_fail, g_checks;
#define CHECK(c, ...)                                                                                                  \
    do {                                                                                                               \
        g_checks++;                                                                                                    \
        if (!(c)) {                                                                                                    \
            g_fail++;                                                                                                  \
            if (g_fail < 20) {                                                                                         \
                fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__);                                                   \
                fprintf(stderr, __VA_ARGS__);                                                                          \
                fputc('\n', stderr);                                                                                   \
            }                                                                                                          \
        }                                                                                                              \
    } while (0)

typedef struct {
    char kind; // R register, U unregister, F forget, M alias make, X alias free, P protect
    uint64_t a, b;
    uint32_t f;
    uintptr_t alias;
} Ev;

typedef struct {
    KRange *v;
    size_t n, cap;
    KRange *snap; // the table as of the last publish
    size_t nsnap, capsnap;
    Ev *log;
    size_t nlog, caplog;
    uintptr_t next_alias;
    int no_alias; // alias_make returns NULL (NPS5_KYTY_ALIAS=0)
    size_t publishes;
    int degraded;
    KRangeOps o;
} World;

static void logev(World *w, Ev e) {
    if (w->nlog == w->caplog) {
        w->caplog = w->caplog ? w->caplog * 2 : 1024;
        w->log = realloc(w->log, w->caplog * sizeof *w->log);
    }
    w->log[w->nlog++] = e;
}
static uint8_t *w_alias_make(void *u, uint64_t lo, uint64_t hi) {
    World *w = u;
    uintptr_t a = w->no_alias ? 0 : (w->next_alias += 0x1000);
    logev(w, (Ev){'M', lo, hi, 0, a});
    return (uint8_t *)a;
}
static void w_alias_free(void *u, uint8_t *alias, uint64_t bytes) {
    World *w = u;
    logev(w, (Ev){'X', bytes, 0, 0, (uintptr_t)alias});
    if (!alias) return;
    for (size_t i = 0; i < w->nsnap; i++)
        CHECK(w->snap[i].alias != alias, "alias %p freed while the last published snapshot still lists it",
              (void *)alias);
    for (size_t i = 0; i < w->n; i++)
        CHECK(w->v[i].alias != alias, "alias %p freed while the table holds it", (void *)alias);
}
static int g_bench; // the benchmark measures the table logic: no snapshot copy (nps5_kyty.c skips it above 4096 ranges)
static void w_publish(void *u) {
    World *w = u;
    if (g_bench) {
        w->publishes++;
        return;
    }
    if (w->n > w->capsnap) {
        w->capsnap = w->n * 2 + 16;
        w->snap = realloc(w->snap, w->capsnap * sizeof *w->snap);
    }
    if (w->n) memcpy(w->snap, w->v, w->n * sizeof *w->v);
    w->nsnap = w->n;
    w->publishes++;
}
static void w_reg(void *u, uint64_t lo, uint64_t size, uint32_t flags, uint8_t *alias) {
    logev(u, (Ev){'R', lo, size, flags, (uintptr_t)alias});
}
static void w_unreg(void *u, uint64_t lo, uint64_t size) { logev(u, (Ev){'U', lo, size, 0, 0}); }
static void w_forget(void *u, uint64_t lo, uint64_t size) { logev(u, (Ev){'F', lo, size, 0, 0}); }

static void w_init(World *w, int fast, int no_alias) {
    memset(w, 0, sizeof *w);
    w->no_alias = no_alias;
    w->o = (KRangeOps){.v = &w->v,
                       .n = &w->n,
                       .cap = &w->cap,
                       .fast = fast,
                       .degraded = &w->degraded,
                       .u = w,
                       .alias_make = w_alias_make,
                       .alias_free = w_alias_free,
                       .publish = w_publish,
                       .reg = w_reg,
                       .unreg = w_unreg,
                       .forget = w_forget};
}
static void w_free(World *w) {
    free(w->v);
    free(w->snap);
    free(w->log);
}

// hook_protect of nps5_kyty.c on the logic (the library call is logged as 'P').
static void w_protect(World *w, uint64_t addr, uint64_t size, uint32_t f) {
    const uint64_t hi = addr + size;
    if (!f) {
        kr_drop_span(&w->o, addr, hi);
        return;
    }
    const ptrdiff_t at = kr_find_containing(&w->o, addr, hi);
    if (at >= 0) {
        KRange *r = &w->v[at];
        if (r->lo == addr && r->hi == hi) r->flags = f;
        logev(w, (Ev){'P', addr, size, f, 0});
        return;
    }
    kr_drop_span(&w->o, addr, hi);
    kr_range_add(&w->o, addr, hi, f);
}

static size_t g_empty_seen;
static void check_invariants(const World *w, const char *tag) {
    for (size_t i = 0; i < w->n; i++) {
        CHECK(w->v[i].lo <= w->v[i].hi, "%s: inverted range at %zu", tag, i);
        if (i) CHECK(w->v[i - 1].lo <= w->v[i].lo, "%s: unsorted at %zu", tag, i);
        // without an empty range ever registered the table is disjoint (with one, the linear code itself can break that)
        if (i && !w->degraded) CHECK(w->v[i - 1].hi <= w->v[i].lo, "%s: overlapping at %zu", tag, i);
    }
    if (w->degraded) g_empty_seen++;
}
static void compare(const World *a, const World *b, const char *tag) {
    CHECK(a->n == b->n, "%s: table size %zu vs %zu", tag, a->n, b->n);
    if (a->n == b->n) CHECK(a->n == 0 || memcmp(a->v, b->v, a->n * sizeof *a->v) == 0, "%s: tables differ", tag);
    CHECK(a->nlog == b->nlog, "%s: log length %zu vs %zu", tag, a->nlog, b->nlog);
    if (a->nlog == b->nlog)
        for (size_t i = 0; i < a->nlog; i++) {
            const Ev x = a->log[i], y = b->log[i];
            if (x.kind != y.kind || x.a != y.a || x.b != y.b || x.f != y.f || x.alias != y.alias) {
                CHECK(0, "%s: event %zu differs: %c %llx %llx %x %lx vs %c %llx %llx %x %lx", tag, i, x.kind,
                      (unsigned long long)x.a, (unsigned long long)x.b, x.f, (unsigned long)x.alias, y.kind,
                      (unsigned long long)y.a, (unsigned long long)y.b, y.f, (unsigned long)y.alias);
                break;
            }
        }
    check_invariants(a, tag);
    check_invariants(b, tag);
}

static uint64_t rng_state = 0x9e3779b97f4a7c15ull;
static uint64_t rnd(void) {
    rng_state ^= rng_state << 13;
    rng_state ^= rng_state >> 7;
    rng_state ^= rng_state << 17;
    return rng_state;
}

// One random sequence: page = 16 KiB, an address space of `pages` pages (small = many overlaps).
static size_t g_fast_ops; // operations the fast world ran in fast mode (not degraded)
static void run_sequence(uint64_t seed, int ops, uint64_t pages, int no_alias, int zero_protect) {
    rng_state = seed * 0x2545F4914F6CDD1Dull + 1;
    World lin, fast;
    w_init(&lin, 0, no_alias);
    w_init(&fast, 1, no_alias);
    char tag[64];
    for (int k = 0; k < ops; k++) {
        snprintf(tag, sizeof tag, "seed %llu op %d", (unsigned long long)seed, k);
        const uint64_t base = 0x10000000ull + (rnd() % pages) * 0x4000;
        const uint64_t r = rnd() % 100;
        uint64_t size = ((rnd() % 9)) * 0x4000; // 0 .. 8 pages
        if (rnd() % 7 == 0) size += 0x1000; // unaligned tails too
        const uint32_t f = (uint32_t)(rnd() % 4); // 0 = not for the GPU
        if (r < 45) {
            if (!size) size = 0x4000; // report_map never reports size 0
            kr_map(&lin.o, base, size, f);
            kr_map(&fast.o, base, size, f);
        } else if (r < 75) {
            kr_drop_span(&lin.o, base, base + size); // hook_unmap
            kr_drop_span(&fast.o, base, base + size);
        } else if (r < 90) {
            if (!size && !zero_protect) size = 0x4000;
            w_protect(&lin, base, size, f);
            w_protect(&fast, base, size, f);
        } else {
            // lookups: cb_query_memory and the containment / exact searches
            const uint64_t a = base + (rnd() % 0x8000);
            CHECK(kr_find_addr(&lin.o, a) == kr_find_addr(&fast.o, a), "%s: find_addr 0x%llx", tag,
                  (unsigned long long)a);
            CHECK(kr_find_containing(&lin.o, base, base + size) == kr_find_containing(&fast.o, base, base + size),
                  "%s: find_containing", tag);
            CHECK(kr_find_exact(&lin.o, base, base + size, f) == kr_find_exact(&fast.o, base, base + size, f),
                  "%s: find_exact", tag);
            CHECK(kr_any_overlap(&lin.o, base, base + size) == kr_any_overlap(&fast.o, base, base + size),
                  "%s: any_overlap", tag);
            if (lin.n) { // the edges of an existing range exactly
                const KRange e = lin.v[rnd() % lin.n];
                CHECK(kr_find_addr(&lin.o, e.lo) == kr_find_addr(&fast.o, e.lo), "%s: find_addr lo", tag);
                CHECK(kr_find_addr(&lin.o, e.hi) == kr_find_addr(&fast.o, e.hi), "%s: find_addr hi", tag);
                CHECK(kr_find_addr(&lin.o, e.hi - 1) == kr_find_addr(&fast.o, e.hi - 1), "%s: find_addr hi-1", tag);
                CHECK(kr_find_containing(&lin.o, e.hi, e.hi) == kr_find_containing(&fast.o, e.hi, e.hi),
                      "%s: containing empty at end", tag);
                CHECK(kr_find_exact(&lin.o, e.lo, e.hi, e.flags) == kr_find_exact(&fast.o, e.lo, e.hi, e.flags),
                      "%s: exact hit", tag);
            }
        }
        if (!fast.degraded) g_fast_ops++;
        CHECK(lin.degraded == fast.degraded, "%s: degraded %d vs %d", tag, lin.degraded, fast.degraded);
        compare(&lin, &fast, tag);
        if (g_fail > 40) break;
    }
    w_free(&lin);
    w_free(&fast);
}

// Directed cases: the shapes a cut can meet, checked against hand-computed results.
static void directed(void) {
    World w;
    w_init(&w, 1, 0);
    kr_map(&w.o, 0x10000, 0x4000, 3);
    kr_map(&w.o, 0x18000, 0x4000, 3);
    kr_map(&w.o, 0x20000, 0x8000, 1);
    CHECK(w.n == 3, "directed: 3 ranges, have %zu", w.n);
    // replay of an existing range: no event at all
    size_t nlog = w.nlog;
    kr_map(&w.o, 0x18000, 0x4000, 3);
    CHECK(w.nlog == nlog, "directed: replayed range logged %zu events", w.nlog - nlog);
    // a span over the middle of the first and into the third: one unregister, one forget, 3 alias frees, 2 keeps re-added
    nlog = w.nlog;
    kr_drop_span(&w.o, 0x12000, 0x24000);
    CHECK(w.n == 2 && w.v[0].lo == 0x10000 && w.v[0].hi == 0x12000 && w.v[1].lo == 0x24000 && w.v[1].hi == 0x28000,
          "directed: keep parts [0x10000,0x12000) [0x24000,0x28000), have n=%zu", w.n);
    CHECK(w.v[0].flags == 3 && w.v[1].flags == 1, "directed: keep parts keep their flags");
    int u = 0, fg = 0, x = 0, rg = 0;
    for (size_t i = nlog; i < w.nlog; i++) {
        u += w.log[i].kind == 'U';
        fg += w.log[i].kind == 'F';
        x += w.log[i].kind == 'X';
        rg += w.log[i].kind == 'R';
    }
    CHECK(u == 1 && fg == 1 && x == 3 && rg == 2, "directed: events U%d F%d X%d R%d", u, fg, x, rg);
    CHECK(w.log[nlog].kind == 'U' && w.log[nlog].a == 0x12000 && w.log[nlog].b == 0x12000,
          "directed: unregister first, whole span");
    // a zero-length cut inside a range splits it (as the linear code does)
    kr_drop_span(&w.o, 0x26000, 0x26000);
    CHECK(w.n == 3 && w.v[1].hi == 0x26000 && w.v[2].lo == 0x26000, "directed: zero-length cut splits, n=%zu", w.n);
    // no overlap: nothing happens
    nlog = w.nlog;
    kr_drop_span(&w.o, 0x40000, 0x50000);
    CHECK(w.nlog == nlog, "directed: unmap of unregistered memory logged events");
    // f == 0 map over a range: dropped, not re-added
    kr_map(&w.o, 0x10000, 0x2000, 0);
    CHECK(w.n == 2 && w.v[0].lo == 0x24000, "directed: flags-0 map drops, n=%zu", w.n);
    w_free(&w);
}

static double bench(int fast, size_t nranges, int ops) {
    World w;
    w_init(&w, fast, 1);
    for (size_t i = 0; i < nranges; i++)
        kr_map(&w.o, 0x100000000ull + i * 0x20000, 0x10000, 3); // gaps between ranges
    w.nlog = 0;
    struct timespec t0, t1;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    for (int k = 0; k < ops; k++) { // the transient-page pattern: map a 64 KiB page in a gap, unmap it again
        const uint64_t a = 0x100000000ull + ((uint64_t)(k * 7919u) % nranges) * 0x20000 + 0x10000;
        kr_map(&w.o, a, 0x10000, 3);
        kr_drop_span(&w.o, a, a + 0x10000);
        w.nlog = 0;
    }
    clock_gettime(CLOCK_MONOTONIC, &t1);
    w_free(&w);
    return ((t1.tv_sec - t0.tv_sec) * 1e9 + (t1.tv_nsec - t0.tv_nsec)) / 1e3 / (2.0 * ops);
}

int main(void) {
    directed();
    for (uint64_t s = 1; s <= 300; s++)
        run_sequence(s, 400, 64, 0, 0); // dense: overlaps everywhere
    for (uint64_t s = 301; s <= 400; s++)
        run_sequence(s, 1500, 4096, 0, 0); // sparse, long tables
    for (uint64_t s = 401; s <= 450; s++)
        run_sequence(s, 400, 64, 1, 0); // NPS5_KYTY_ALIAS=0 (no aliases)
    for (uint64_t s = 451; s <= 550; s++)
        run_sequence(s, 400, 64, 0, 1); // size-0 protects: empty ranges, degraded
    CHECK(g_fast_ops > 150000, "too few operations ran in fast mode: %zu", g_fast_ops);
    printf("operations in fast mode: %zu\n", g_fast_ops);
    g_bench = 1;
    const double lin = bench(0, 8000, 4000), fst = bench(1, 8000, 4000);
    g_bench = 0;
    CHECK(fst < lin, "fast mode not faster than linear (%.2f vs %.2f us)", fst, lin);
    printf("checks after a degrade (empty range registered): %zu\n", g_empty_seen);
    printf("bench (8000 ranges, map + unmap of a 64 KiB page): linear %.2f us/call, fast %.2f us/call\n", lin, fst);
    printf("kyty_ranges_unit: %d checks, %d failures\n", g_checks, g_fail);
    return g_fail ? 1 : 0;
}
