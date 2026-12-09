// SPDX-License-Identifier: GPL-2.0-or-later
//
// [ryfog] Pure define-list rewrite for nps5_ryfog.c (no guest memory, no globals): host tests include this header alone
// (tests/ryfog/t_ryfog.c, tools/ryfog_unit.sh).
//
// A shader request carries an ordered list of define names. A rule rewrites it:
//   -NAME          drop NAME wherever it is (a name of the family to replace)
//   +NAME@0xADDR   the replacement block, in this order; ADDR is the guest address of the NAME literal (the shim checks the
//                  guest bytes there before it uses the address)
//   @NAME          anchor: when the list holds no name of the family (drop or block names), the block goes right after NAME;
//                  without an anchor match it goes at the end (default anchor: none = end)
// Items are separated by ',' or newlines; '#' starts a comment to the end of the line; blanks around items are ignored.
// Rewrite: i0 = the first position holding a family name (any -NAME or +NAME). Every family name is removed, then the block is
// inserted at i0 (everything before i0 keeps its place, everything after follows the block). A list without a family name
// gets the block after the anchor (or at the end) when the rule has a block, and stays as it is when the rule only drops.
// A list that already is in the rule's form (block contiguous, in order, no dropped name) comes out unchanged.
#ifndef NPS5_RYFOG_LOGIC_H
#define NPS5_RYFOG_LOGIC_H

#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#define NPS5_RF_MAX_DROP 64
#define NPS5_RF_MAX_BLOCK 64
#define NPS5_RF_NAME 96
#define NPS5_RF_MAX_LIST 160

typedef struct Nps5RfRule {
    int ndrop, nblock;
    char drop[NPS5_RF_MAX_DROP][NPS5_RF_NAME];
    char block[NPS5_RF_MAX_BLOCK][NPS5_RF_NAME];
    uint64_t block_addr[NPS5_RF_MAX_BLOCK];
    char anchor[NPS5_RF_NAME]; // "" = none
} Nps5RfRule;

// One list entry: the guest pointer and the name read through it (host copy, NUL terminated).
typedef struct Nps5RfName {
    uint64_t ptr;
    char name[NPS5_RF_NAME];
} Nps5RfName;

static inline int nps5_rf_valid_name(const char *s, size_t n) {
    if (n == 0 || n >= NPS5_RF_NAME) return 0;
    for (size_t i = 0; i < n; i++) {
        const char c = s[i];
        if (!((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_')) return 0;
    }
    return 1;
}

// Parses one item (no separators inside). 0 = taken, -1 = malformed or a table is full.
static inline int nps5_rf_parse_item(Nps5RfRule *r, const char *s, size_t n) {
    while (n && (*s == ' ' || *s == '\t' || *s == '\r'))
        s++, n--;
    while (n && (s[n - 1] == ' ' || s[n - 1] == '\t' || s[n - 1] == '\r'))
        n--;
    if (n == 0) return 0;
    if (*s == '-') {
        if (!nps5_rf_valid_name(s + 1, n - 1) || r->ndrop >= NPS5_RF_MAX_DROP) return -1;
        memcpy(r->drop[r->ndrop], s + 1, n - 1);
        r->drop[r->ndrop][n - 1] = 0;
        r->ndrop++;
        return 0;
    }
    if (*s == '@') {
        if (!nps5_rf_valid_name(s + 1, n - 1)) return -1;
        memcpy(r->anchor, s + 1, n - 1);
        r->anchor[n - 1] = 0;
        return 0;
    }
    if (*s == '+') {
        const char *at = memchr(s, '@', n);
        if (!at || r->nblock >= NPS5_RF_MAX_BLOCK) return -1;
        const size_t ln = (size_t)(at - s) - 1;
        if (!nps5_rf_valid_name(s + 1, ln)) return -1;
        const char *h = at + 1;
        size_t hn = n - (size_t)(h - s);
        if (hn > 2 && h[0] == '0' && (h[1] == 'x' || h[1] == 'X')) h += 2, hn -= 2;
        if (hn == 0 || hn > 16) return -1;
        uint64_t v = 0;
        for (size_t i = 0; i < hn; i++) {
            const char c = h[i];
            const int d = c >= '0' && c <= '9'   ? c - '0'
                          : c >= 'a' && c <= 'f' ? c - 'a' + 10
                          : c >= 'A' && c <= 'F' ? c - 'A' + 10
                                                 : -1;
            if (d < 0) return -1;
            v = v << 4 | (uint64_t)d;
        }
        if (!v) return -1;
        memcpy(r->block[r->nblock], s + 1, ln);
        r->block[r->nblock][ln] = 0;
        r->block_addr[r->nblock] = v;
        r->nblock++;
        return 0;
    }
    return -1;
}

// Parses a rule text (items separated by ',' or newlines, '#' comments). Returns the number of malformed items (0 = all
// taken); malformed items are skipped. The rule is added to (call nps5_rf_clear first for a fresh one).
static inline int nps5_rf_parse(Nps5RfRule *r, const char *t, size_t n) {
    int bad = 0;
    size_t i = 0;
    while (i < n) {
        size_t j = i;
        while (j < n && t[j] != ',' && t[j] != '\n' && t[j] != '#')
            j++;
        if (nps5_rf_parse_item(r, t + i, j - i) != 0) bad++;
        if (j < n && t[j] == '#')
            while (j < n && t[j] != '\n')
                j++;
        i = j + 1;
    }
    return bad;
}

static inline void nps5_rf_clear(Nps5RfRule *r) { memset(r, 0, sizeof *r); }

static inline int nps5_rf_in_family(const Nps5RfRule *r, const char *name) {
    for (int i = 0; i < r->ndrop; i++)
        if (!strcmp(r->drop[i], name)) return 1;
    for (int i = 0; i < r->nblock; i++)
        if (!strcmp(r->block[i], name)) return 1;
    return 0;
}

// Rewrites in[0..n) into out[0..cap). Returns the new count, or -1 when it would not fit (the caller keeps the list).
static inline int nps5_rf_apply(const Nps5RfRule *r, const Nps5RfName *in, int n, Nps5RfName *out, int cap) {
    int i0 = -1;
    for (int i = 0; i < n && i0 < 0; i++)
        if (nps5_rf_in_family(r, in[i].name)) i0 = i;
    int at = i0; // index into in[] before which the block goes
    if (at < 0) {
        if (r->nblock == 0)
            at = n; // drops only, nothing to drop: list unchanged below
        else {
            at = n;
            if (r->anchor[0])
                for (int i = 0; i < n; i++)
                    if (!strcmp(in[i].name, r->anchor)) {
                        at = i + 1;
                        break;
                    }
        }
    }
    int k = 0;
    for (int i = 0; i <= n; i++) {
        if (i == at)
            for (int b = 0; b < r->nblock; b++) {
                if (k >= cap) return -1;
                out[k].ptr = r->block_addr[b];
                memcpy(out[k].name, r->block[b], NPS5_RF_NAME);
                k++;
            }
        if (i == n) break;
        if (nps5_rf_in_family(r, in[i].name)) continue;
        if (k >= cap) return -1;
        out[k++] = in[i];
    }
    return k;
}

// The block check of a rule (rayreview 12-09): every +NAME@0xADDR must name the guest literal NAME. `read_name(user, addr, out)`
// copies the NUL-terminated guest string at addr into out (NPS5_RF_NAME bytes) and returns 0 when it is unreadable or too
// long. Returns -1 when every block entry matches, else the index of the first that does not (`got`, when given, holds what
// was read there).
static inline int nps5_rf_verify_block(const Nps5RfRule *r, int (*read_name)(void *user, uint64_t addr, char *out),
                                       void *user, char *got) {
    char tmp[NPS5_RF_NAME];
    char *buf = got ? got : tmp;
    for (int b = 0; b < r->nblock; b++) {
        buf[0] = 0;
        if (!read_name(user, r->block_addr[b], buf) || strcmp(buf, r->block[b]) != 0) return b;
    }
    return -1;
}

// The shim's check state (an atomic int): the check runs once, under a mutex, and only its RESULT is published, so a request
// that sees a state other than UNCHECKED sees the final one (never a rule whose addresses are still being verified).
enum { NPS5_RF_UNCHECKED = 0, NPS5_RF_CHECK_OK = 1, NPS5_RF_CHECK_REFUSED = 2 };
static inline int nps5_rf_check_state(int verify_result) {
    return verify_result < 0 ? NPS5_RF_CHECK_OK : NPS5_RF_CHECK_REFUSED;
}

// 1 when a and b differ (count, any pointer or any name).
static inline int nps5_rf_differs(const Nps5RfName *a, int na, const Nps5RfName *b, int nb) {
    if (na != nb) return 1;
    for (int i = 0; i < na; i++)
        if (a[i].ptr != b[i].ptr || strcmp(a[i].name, b[i].name)) return 1;
    return 0;
}

#endif
