// SPDX-License-Identifier: GPL-2.0-or-later
//
// The Kyty bridge's table of guest ranges registered with the GPU library (nps5_kyty.c): sorted by address, disjoint,
// (see KRange). Every guest map, unmap and protection change of GPU-visible memory goes through it.
//
// NPS5_KYTY_RANGES_FAST=1 (default off; ryfilm 2026-12-07): the lookups use binary search and a cut removes its block of
// ranges with one move, instead of a walk over the whole table per call. PPSA34056 maps and frees ~220 64 KiB
// transient pages per frame (sceKernelBatchMap / munmap); with thousands of registered ranges the three linear scans per
// map (exact match, overlap, insert position) and the per-range erase of a cut were ~half of the guest Graphics thread's
// CPU per frame during the intro film (ry_rfd1 sample) and most of the Render Delete/GC thread's.
// Exact: the same table, the same register / unregister / forget calls in the same order, the same keep parts, the same
// aliases made and freed. The only difference: a cut publishes the lock-free snapshot once after removing its block
// (the linear cut publishes after each range); every removed alias is still freed only after a publish that no longer
// lists it.
//
// Pure logic (no mach, no locks, no globals): tests/kyty_ranges/kyty_ranges_unit.c runs both modes side by side on
// random operation sequences; nps5_kyty.c supplies the side effects through KRangeOps.
#ifndef NPS5_KYTY_RANGES_LOGIC_H
#define NPS5_KYTY_RANGES_LOGIC_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

// Registered ranges: sorted by lo, disjoint, hence hi sorted too. The alias is a second mapping of the same pages that no
// watch ever protects. An empty range [a, a) is possible in one corner (hook_protect of size 0 outside every range
// registers one, as the linear code always did) and then even the linear code can leave hi out of order (a later
// [a, c) is inserted before it); from the first empty range on the fast mode therefore uses the linear code for good
// (KRangeOps.degraded, sticky), so it stays exact in every case.
typedef struct {
    uint64_t lo, hi;
    uint32_t flags;
    uint8_t *alias; // host address of the alias of [lo, hi), or NULL
} KRange;

typedef struct {
    KRange **v; // the table (realloc'd here)
    size_t *n, *cap;
    int fast; // NPS5_KYTY_RANGES_FAST
    int *degraded; // sticky: an empty range was registered once -> linear from then on (may be NULL)
    void *u;
    uint8_t *(*alias_make)(void *u, uint64_t lo, uint64_t hi);
    void (*alias_free)(void *u, uint8_t *alias, uint64_t bytes);
    void (*publish)(void *u); // the lock-free snapshot (after every change)
    void (*reg)(void *u, uint64_t lo, uint64_t size, uint32_t flags, uint8_t *alias); // library register_memory (+ log)
    void (*unreg)(void *u, uint64_t lo, uint64_t size); // library unregister_memory (+ log)
    void (*forget)(void *u, uint64_t lo, uint64_t size); // nps5_kyty_watch_forget
} KRangeOps;

static inline bool kr_fast(const KRangeOps *o) { return o->fast && !(o->degraded && *o->degraded); }

// ---- searches (r sorted by lo, disjoint, non-empty: hi is sorted too) ----
static inline size_t kr_lower_lo(const KRange *r, size_t n, uint64_t lo) { // first i with r[i].lo >= lo
    size_t a = 0, b = n;
    while (a < b) {
        const size_t m = a + (b - a) / 2;
        if (r[m].lo < lo)
            a = m + 1;
        else
            b = m;
    }
    return a;
}
static inline size_t kr_first_end_above(const KRange *r, size_t n, uint64_t x) { // first i with r[i].hi > x
    size_t a = 0, b = n;
    while (a < b) {
        const size_t m = a + (b - a) / 2;
        if (r[m].hi <= x)
            a = m + 1;
        else
            b = m;
    }
    return a;
}
// [*first, *last): the ranges with r.hi > lo && r.lo < hi (the overlap predicate of the linear code, also for lo == hi).
static inline void kr_overlap_span(const KRange *r, size_t n, uint64_t lo, uint64_t hi, size_t *first, size_t *last) {
    size_t f = kr_first_end_above(r, n, lo), l = f;
    // the block is short (one or a few ranges per call): walk it, the bound is the table end
    while (l < n && r[l].lo < hi)
        l++;
    *first = f;
    *last = l;
}

// The index of the range registered exactly as [lo, hi) with these flags, or -1.
static inline ptrdiff_t kr_find_exact(const KRangeOps *o, uint64_t lo, uint64_t hi, uint32_t flags) {
    const KRange *r = *o->v;
    const size_t n = *o->n;
    if (kr_fast(o)) {
        const size_t i = kr_lower_lo(r, n, lo);
        return (i < n && r[i].lo == lo && r[i].hi == hi && r[i].flags == flags) ? (ptrdiff_t)i : -1;
    }
    for (size_t i = 0; i < n; i++)
        if (r[i].lo == lo && r[i].hi == hi && r[i].flags == flags) return (ptrdiff_t)i;
    return -1;
}
static inline bool kr_any_overlap(const KRangeOps *o, uint64_t lo, uint64_t hi) {
    const KRange *r = *o->v;
    const size_t n = *o->n;
    if (kr_fast(o)) {
        const size_t i = kr_first_end_above(r, n, lo);
        return i < n && r[i].lo < hi;
    }
    for (size_t i = 0; i < n; i++)
        if (r[i].hi > lo && r[i].lo < hi) return true;
    return false;
}
// The first range that contains [lo, hi) (lo <= r.lo... r.lo <= lo && hi <= r.hi), or -1. hi == lo: a range that ends at
// lo counts too (as in the linear code), so that case keeps the walk.
static inline ptrdiff_t kr_find_containing(const KRangeOps *o, uint64_t lo, uint64_t hi) {
    const KRange *r = *o->v;
    const size_t n = *o->n;
    if (kr_fast(o) && hi > lo) {
        const size_t i = kr_first_end_above(r, n, lo);
        return (i < n && r[i].lo <= lo && r[i].hi >= hi) ? (ptrdiff_t)i : -1;
    }
    for (size_t i = 0; i < n; i++)
        if (!(r[i].lo > lo || r[i].hi < hi)) return (ptrdiff_t)i;
    return -1;
}
// The range that holds address a (r.lo <= a < r.hi), or -1.
static inline ptrdiff_t kr_find_addr(const KRangeOps *o, uint64_t a) {
    const KRange *r = *o->v;
    const size_t n = *o->n;
    if (kr_fast(o)) {
        const size_t i = kr_first_end_above(r, n, a);
        return (i < n && r[i].lo <= a) ? (ptrdiff_t)i : -1;
    }
    for (size_t i = 0; i < n; i++)
        if (a >= r[i].lo && a < r[i].hi) return (ptrdiff_t)i;
    return -1;
}

// ---- table edits ----
static inline int kr_insert(const KRangeOps *o, size_t at, KRange x) {
    if (*o->n == *o->cap) {
        const size_t c = *o->cap ? *o->cap * 2 : 64;
        KRange *nv = (KRange *)realloc(*o->v, c * sizeof *nv);
        if (!nv) return -1;
        *o->v = nv;
        *o->cap = c;
    }
    KRange *r = *o->v;
    memmove(r + at + 1, r + at, (*o->n - at) * sizeof *r);
    r[at] = x;
    (*o->n)++;
    return 0;
}

// Removes [lo, hi) from the table. A range that sticks out keeps its outer parts, each with a fresh alias later (an alias
// cannot be split: the parts are re-reported to the library by the caller through `keep`).
static inline void kr_cut(const KRangeOps *o, uint64_t lo, uint64_t hi, KRange *keep, size_t *nkeep, size_t maxkeep) {
    if (kr_fast(o)) {
        KRange *r = *o->v;
        size_t f, l;
        kr_overlap_span(r, *o->n, lo, hi, &f, &l);
        if (f >= l) return;
        const size_t k = l - f;
        KRange small[32];
        KRange *gone = k <= 32 ? small : (KRange *)malloc(k * sizeof *gone);
        if (gone) {
            memcpy(gone, r + f, k * sizeof *gone);
            memmove(r + f, r + l, (*o->n - l) * sizeof *r);
            *o->n -= k;
            // The ranges leave the lock-free snapshot before their aliases are unmapped.
            o->publish(o->u);
            for (size_t i = 0; i < k; i++) {
                const KRange x = gone[i];
                o->alias_free(o->u, x.alias, x.hi - x.lo);
                if (x.lo < lo && *nkeep < maxkeep) keep[(*nkeep)++] = (KRange){x.lo, lo, x.flags, NULL};
                if (hi < x.hi && *nkeep < maxkeep) keep[(*nkeep)++] = (KRange){hi, x.hi, x.flags, NULL};
            }
            if (gone != small) free(gone);
            return;
        }
        // no memory for the list: the one-by-one cut below is just as exact
    }
    KRange *r = *o->v;
    for (size_t i = 0; i < *o->n;) {
        r = *o->v;
        const KRange x = r[i];
        if (x.hi <= lo || x.lo >= hi) {
            i++;
            continue;
        }
        memmove(r + i, r + i + 1, (*o->n - i - 1) * sizeof *r);
        (*o->n)--;
        // The range leaves the lock-free snapshot before its alias is unmapped: a fault handler that looks it up from
        // now on does not find it (one that already holds the pointer is not waited for).
        o->publish(o->u);
        o->alias_free(o->u, x.alias, x.hi - x.lo);
        if (x.lo < lo && *nkeep < maxkeep) keep[(*nkeep)++] = (KRange){x.lo, lo, x.flags, NULL};
        if (hi < x.hi && *nkeep < maxkeep) keep[(*nkeep)++] = (KRange){hi, x.hi, x.flags, NULL};
    }
}

static inline void kr_range_add(const KRangeOps *o, uint64_t lo, uint64_t hi, uint32_t flags) {
    size_t at;
    if (hi <= lo && o->degraded) *o->degraded = 1; // see KRange: linear from now on
    if (kr_fast(o)) {
        at = kr_lower_lo(*o->v, *o->n, lo);
    } else {
        at = 0;
        while (at < *o->n && (*o->v)[at].lo < lo)
            at++;
    }
    KRange x = {lo, hi, flags, o->alias_make(o->u, lo, hi)};
    if (kr_insert(o, at, x) != 0) {
        o->alias_free(o->u, x.alias, hi - lo);
        return;
    }
    o->publish(o->u);
    o->reg(o->u, lo, hi - lo, flags, x.alias);
}

// Takes [lo, hi) away from the library and the table. The library disarms its watches inside unregister_memory (it is
// called first, while the pages still exist); whatever it left is dropped.
static inline void kr_drop_span(const KRangeOps *o, uint64_t lo, uint64_t hi) {
    if (!kr_any_overlap(o, lo, hi)) return;
    o->unreg(o->u, lo, hi - lo);
    o->forget(o->u, lo, hi - lo);
    KRange keep[2];
    size_t nkeep = 0;
    kr_cut(o, lo, hi, keep, &nkeep, 2);
    o->publish(o->u);
    // The outer parts of a range that was cut in the middle lost their alias with it: report them again (the library
    // replaces what it has for them and learns the new alias).
    for (size_t i = 0; i < nkeep; i++)
        kr_range_add(o, keep[i].lo, keep[i].hi, keep[i].flags);
}

// A guest mapping [addr, addr+size) with library flags f (0 = not for the GPU).
static inline void kr_map(const KRangeOps *o, uint64_t addr, uint64_t size, uint32_t f) {
    if (kr_find_exact(o, addr, addr + size, f) >= 0) return; // a replayed range that is already registered as it is
    kr_drop_span(o, addr, addr + size);
    if (f) kr_range_add(o, addr, addr + size, f);
}

#endif
