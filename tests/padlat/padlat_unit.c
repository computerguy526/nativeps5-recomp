// Host test of NPS5_PAD_LAT (pkg/runtime/modules/libSceAnyPS5/nps5_padlat.h). Build/run: tools/padlat_unit.sh
#include "../../pkg/runtime/modules/libSceAnyPS5/nps5_padlat.h"
#include <stdio.h>
static int fails;
#define CHECK(c, ...)                                                                                                  \
    do {                                                                                                               \
        if (!(c)) {                                                                                                    \
            fails++;                                                                                                   \
            printf("FAIL %s:%d: ", __FILE__, __LINE__);                                                                \
            printf(__VA_ARGS__);                                                                                       \
            printf("\n");                                                                                              \
        }                                                                                                              \
    } while (0)
static Nps5PadState st(uint32_t b, int lx, int ly, int rx, int ry, int l2, int r2) {
    Nps5PadState s = {b, (uint8_t)lx, (uint8_t)ly, (uint8_t)rx, (uint8_t)ry, (uint8_t)l2, (uint8_t)r2};
    return s;
}
// feeds a synthetic sequence (one read per 4 ms), returns the number of lines; reads[] gets "reads since last" per line
static int feed(Nps5PadLat *p, int32_t h, const Nps5PadState *seq, int n, uint64_t *reads, uint64_t *t_line) {
    int lines = 0;
    uint64_t r, lu;
    uint32_t c;
    for (int i = 0; i < n; i++)
        if (nps5_padlat_read(p, h, &seq[i], 1000 + 4000ull * i, &r, &lu, &c)) {
            if (reads && lines < 64) reads[lines] = r;
            if (t_line && lines < 64) t_line[lines] = 1000 + 4000ull * i;
            lines++;
        }
    return lines;
}
int main(void) {
    Nps5PadLat p;
    // a cross press at read 5, held until read 12, stick moved at read 20; jitter of +-2 on every read in between
    Nps5PadState seq[30];
    for (int i = 0; i < 30; i++) {
        const int j = (i % 3) - 1; // -1, 0, +1 ... jitter
        seq[i] = st(i >= 5 && i < 12 ? 0x4000 : 0, 128 + j, 128 - j, 128 + j, 128, 0, 0);
        if (i >= 20) seq[i].lx = 200;
    }
    nps5_padlat_init(&p, "1");
    uint64_t reads[64] = {0}, tl[64] = {0};
    const int n = feed(&p, 1, seq, 30, reads, tl);
    CHECK(n == 3, "lines only at the 3 changes (press, release, stick): %d", n);
    CHECK(reads[0] == 5 && reads[1] == 7 && reads[2] == 8, "reads since last: %llu %llu %llu",
          (unsigned long long)reads[0], (unsigned long long)reads[1], (unsigned long long)reads[2]);
    CHECK(tl[0] == 1000 + 4000 * 5 && tl[2] == 1000 + 4000 * 20, "line times %llu %llu", (unsigned long long)tl[0],
          (unsigned long long)tl[2]);
    // jitter alone: nothing
    Nps5PadState jit[40];
    for (int i = 0; i < 40; i++)
        jit[i] = st(0, 127 + (i & 1) * 2, 129 - (i & 1) * 2, 127, 129 - (i % 3), 0, 0); // within +-2 of the reference
    nps5_padlat_init(&p, "1");
    CHECK(feed(&p, 1, jit, 40, NULL, NULL) == 0, "stick jitter of +-2 must print nothing");
    // a 3-step stick move does print
    Nps5PadState mv[2] = {st(0, 128, 128, 128, 128, 0, 0), st(0, 131, 128, 128, 128, 0, 0)};
    nps5_padlat_init(&p, "1");
    CHECK(feed(&p, 1, mv, 2, NULL, NULL) == 1, "a stick change of 3 prints");
    // triggers: any change prints
    Nps5PadState tr[2] = {st(0, 128, 128, 128, 128, 0, 0), st(0, 128, 128, 128, 128, 1, 0)};
    nps5_padlat_init(&p, "1");
    CHECK(feed(&p, 1, tr, 2, NULL, NULL) == 1, "a trigger change prints");
    // handles are separate: the same state on another handle is its own reference
    nps5_padlat_init(&p, "1");
    feed(&p, 1, seq, 6, NULL, NULL);
    CHECK(feed(&p, 2, seq + 5, 1, NULL, NULL) == 0, "first read on a new handle is the reference");
    // the line cap
    nps5_padlat_init(&p, "1");
    int lines = 0;
    uint64_t r, lu;
    uint32_t c;
    for (int i = 0; i < 5000; i++) {
        Nps5PadState s = st(i & 1 ? 0x4000 : 0, 128, 128, 128, 128, 0, 0);
        lines += nps5_padlat_read(&p, 1, &s, i, &r, &lu, &c);
    }
    CHECK(lines == NPS5_PADLAT_MAX_LINES && p.changes == 4999, "cap: %d lines, %u changes", lines, p.changes);
    // negative control: word off / junk prints nothing
    static const char *off[] = {NULL, "", "0", "yes", "2"};
    for (unsigned i = 0; i < sizeof off / sizeof *off; i++) {
        nps5_padlat_init(&p, off[i]);
        CHECK(feed(&p, 1, seq, 30, NULL, NULL) == 0, "word '%s' must print nothing", off[i] ? off[i] : "(unset)");
    }
    // decode: the scePadReadState layout
    const uint8_t raw[10] = {0x00, 0x40, 0, 0, 10, 20, 30, 40, 50, 60};
    const Nps5PadState d = nps5_padlat_decode(raw);
    CHECK(d.buttons == 0x4000 && d.lx == 10 && d.ry == 40 && d.l2 == 50 && d.r2 == 60, "decode");
    printf(fails ? "padlat_unit: %d FAILED\n" : "padlat_unit: all passed\n", fails);
    return fails != 0;
}
