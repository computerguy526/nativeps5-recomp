// SPDX-License-Identifier: GPL-2.0-or-later
//
// Ordered index (AVL tree, header only) for the runtime's address bookkeeping under NPS5_DMEM_FASTMAP=1
// (docs/m1/memory.md "Fast map bookkeeping"). The guest VM extent list (core/nps5_vm.c) and the direct-memory
// block and mapping lists (kernel/memory/ps4_direct_mem.c) stay the source of truth in every mode; with the
// switch on, each list keeps one of these indexes beside it so that a lookup starts at the right node instead
// of the list head. Nothing here decides anything: the callers run their unchanged loop bodies from the node
// the index names, so results, errors and side-effect order are the linear walk's.
//
// Keys are (k1, k2), ordered by k1 then k2, unique. `hi` is the end of the interval [k1, hi) an entry covers;
// max_hi (largest hi in the subtree) makes overlap queries O(log n + matches). Not thread safe: every user
// holds the lock of the list it indexes. Nodes are malloc'ed; an allocation failure is reported to the caller,
// which then drops the index and goes back to the linear walk (the list is still complete).
#ifndef NPS5_ORDIDX_H
#define NPS5_ORDIDX_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>

typedef struct Nps5OxNode {
    uint64_t k1, k2;
    uint64_t hi, max_hi;
    void *val;
    struct Nps5OxNode *l, *r;
    int h;
} Nps5OxNode;

typedef struct Nps5Ox {
    Nps5OxNode *root;
    size_t n;
} Nps5Ox;

static inline int nps5_ox_h(const Nps5OxNode *n) { return n ? n->h : 0; }

static inline void nps5_ox_fix(Nps5OxNode *n) {
    const int hl = nps5_ox_h(n->l), hr = nps5_ox_h(n->r);
    n->h = 1 + (hl > hr ? hl : hr);
    uint64_t m = n->hi;
    if (n->l && n->l->max_hi > m) m = n->l->max_hi;
    if (n->r && n->r->max_hi > m) m = n->r->max_hi;
    n->max_hi = m;
}

static inline Nps5OxNode *nps5_ox_rotr(Nps5OxNode *n) {
    Nps5OxNode *l = n->l;
    n->l = l->r;
    l->r = n;
    nps5_ox_fix(n);
    nps5_ox_fix(l);
    return l;
}

static inline Nps5OxNode *nps5_ox_rotl(Nps5OxNode *n) {
    Nps5OxNode *r = n->r;
    n->r = r->l;
    r->l = n;
    nps5_ox_fix(n);
    nps5_ox_fix(r);
    return r;
}

static inline Nps5OxNode *nps5_ox_balance(Nps5OxNode *n) {
    nps5_ox_fix(n);
    const int bf = nps5_ox_h(n->l) - nps5_ox_h(n->r);
    if (bf > 1) {
        if (nps5_ox_h(n->l->l) < nps5_ox_h(n->l->r)) n->l = nps5_ox_rotl(n->l);
        return nps5_ox_rotr(n);
    }
    if (bf < -1) {
        if (nps5_ox_h(n->r->r) < nps5_ox_h(n->r->l)) n->r = nps5_ox_rotr(n->r);
        return nps5_ox_rotl(n);
    }
    return n;
}

static inline int nps5_ox_cmp(uint64_t a1, uint64_t a2, const Nps5OxNode *n) {
    if (a1 != n->k1) return a1 < n->k1 ? -1 : 1;
    if (a2 != n->k2) return a2 < n->k2 ? -1 : 1;
    return 0;
}

static inline Nps5OxNode *nps5_ox_insert_at(Nps5OxNode *n, Nps5OxNode *x, bool *dup) {
    if (!n) return x;
    const int c = nps5_ox_cmp(x->k1, x->k2, n);
    if (c == 0) {
        *dup = true;
        return n;
    }
    if (c < 0)
        n->l = nps5_ox_insert_at(n->l, x, dup);
    else
        n->r = nps5_ox_insert_at(n->r, x, dup);
    return *dup ? n : nps5_ox_balance(n);
}

// 0 inserted; -1 the key exists (nothing changed); -2 no memory (nothing changed).
static inline int nps5_ox_insert(Nps5Ox *t, uint64_t k1, uint64_t k2, uint64_t hi, void *val) {
    Nps5OxNode *x = (Nps5OxNode *)malloc(sizeof(*x));
    if (!x) return -2;
    x->k1 = k1;
    x->k2 = k2;
    x->hi = hi;
    x->max_hi = hi;
    x->val = val;
    x->l = x->r = NULL;
    x->h = 1;
    bool dup = false;
    t->root = nps5_ox_insert_at(t->root, x, &dup);
    if (dup) {
        free(x);
        return -1;
    }
    t->n++;
    return 0;
}

static inline Nps5OxNode *nps5_ox_take_min(Nps5OxNode *n, Nps5OxNode **min) {
    if (!n->l) {
        *min = n;
        return n->r;
    }
    n->l = nps5_ox_take_min(n->l, min);
    return nps5_ox_balance(n);
}

static inline Nps5OxNode *nps5_ox_erase_at(Nps5OxNode *n, uint64_t k1, uint64_t k2, Nps5OxNode **gone) {
    if (!n) return NULL;
    const int c = nps5_ox_cmp(k1, k2, n);
    if (c < 0)
        n->l = nps5_ox_erase_at(n->l, k1, k2, gone);
    else if (c > 0)
        n->r = nps5_ox_erase_at(n->r, k1, k2, gone);
    else {
        *gone = n;
        if (!n->l) return n->r;
        if (!n->r) return n->l;
        Nps5OxNode *m = NULL;
        Nps5OxNode *r = nps5_ox_take_min(n->r, &m);
        m->l = n->l;
        m->r = r;
        return nps5_ox_balance(m);
    }
    return *gone ? nps5_ox_balance(n) : n;
}

// True when the key was there (and is gone now).
static inline bool nps5_ox_erase(Nps5Ox *t, uint64_t k1, uint64_t k2) {
    Nps5OxNode *gone = NULL;
    t->root = nps5_ox_erase_at(t->root, k1, k2, &gone);
    if (!gone) return false;
    free(gone);
    t->n--;
    return true;
}

static inline Nps5OxNode *nps5_ox_find(const Nps5Ox *t, uint64_t k1, uint64_t k2) {
    Nps5OxNode *n = t->root;
    while (n) {
        const int c = nps5_ox_cmp(k1, k2, n);
        if (c == 0) return n;
        n = c < 0 ? n->l : n->r;
    }
    return NULL;
}

// The entry with the largest key whose k1 <= k1 (any k2), or NULL.
static inline Nps5OxNode *nps5_ox_floor(const Nps5Ox *t, uint64_t k1) {
    Nps5OxNode *n = t->root, *best = NULL;
    while (n) {
        if (n->k1 <= k1) {
            best = n;
            n = n->r;
        } else {
            n = n->l;
        }
    }
    return best;
}

// Calls fn(user, node) for every entry with k1 < hi and node->hi > lo, in key order; stops early when fn
// returns false. Returns false when stopped early.
static inline bool nps5_ox_overlaps(const Nps5OxNode *n, uint64_t lo, uint64_t hi,
                                    bool (*fn)(void *, const Nps5OxNode *), void *user) {
    if (!n || n->max_hi <= lo) return true;
    if (!nps5_ox_overlaps(n->l, lo, hi, fn, user)) return false;
    if (n->k1 >= hi) return true; // everything to the right starts at or after hi
    if (n->hi > lo && !fn(user, n)) return false;
    return nps5_ox_overlaps(n->r, lo, hi, fn, user);
}

static inline void nps5_ox_free_at(Nps5OxNode *n) {
    while (n) {
        nps5_ox_free_at(n->l);
        Nps5OxNode *r = n->r;
        free(n);
        n = r;
    }
}

static inline void nps5_ox_clear(Nps5Ox *t) {
    nps5_ox_free_at(t->root);
    t->root = NULL;
    t->n = 0;
}

// In-order walk (tests and self checks): fn returns false to stop.
static inline bool nps5_ox_walk(const Nps5OxNode *n, bool (*fn)(void *, const Nps5OxNode *), void *user) {
    if (!n) return true;
    if (!nps5_ox_walk(n->l, fn, user)) return false;
    if (!fn(user, n)) return false;
    return nps5_ox_walk(n->r, fn, user);
}

// Structural check (tests): ordering, heights, balance and max_hi of every node. Returns the height or -1.
static inline int nps5_ox_verify_at(const Nps5OxNode *n, const Nps5OxNode *lo, const Nps5OxNode *hi) {
    if (!n) return 0;
    if (lo && nps5_ox_cmp(n->k1, n->k2, lo) <= 0) return -1;
    if (hi && nps5_ox_cmp(n->k1, n->k2, hi) >= 0) return -1;
    const int hl = nps5_ox_verify_at(n->l, lo, n), hr = nps5_ox_verify_at(n->r, n, hi);
    if (hl < 0 || hr < 0 || hl - hr > 1 || hr - hl > 1) return -1;
    if (n->h != 1 + (hl > hr ? hl : hr)) return -1;
    uint64_t m = n->hi;
    if (n->l && n->l->max_hi > m) m = n->l->max_hi;
    if (n->r && n->r->max_hi > m) m = n->r->max_hi;
    if (n->max_hi != m) return -1;
    return n->h;
}

#endif
