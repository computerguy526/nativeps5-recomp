// Host test of the cheat-turbo logic (pkg/runtime/modules/libSceAnyPS5/nps5_cheatturbo_logic.h). Build/run: tools/cheatturbo_unit.sh
#include "../../pkg/runtime/modules/libSceAnyPS5/nps5_cheatturbo_logic.h"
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
#define MS(x) ((uint64_t)(x) * 1000u)
int main(void) {
    Nps5CheatTurbo t = {0};
    // a state not set up yet (another pad thread before the defaults): the buttons pass through, no division by a 0 period
    for (uint64_t ms = 0; ms < 1000; ms += 16)
        CHECK(nps5_ct_step(&t, NPS5_CT_CROSS | 0x10, 1, 5000000 + MS(ms)) == (NPS5_CT_CROSS | 0x10),
              "zero state changed the buttons at %llu", (unsigned long long)ms);
    nps5_ct_defaults(&t, 220);
    const uint64_t T0 = 5000000;
    // held Cross, flag on, polled every 16 ms for 1 s: count press edges after the first
    int edges = 0, prev = 1;
    uint64_t first_rel = 0;
    for (uint64_t ms = 0; ms <= 1000; ms += 16) {
        uint32_t o = nps5_ct_step(&t, NPS5_CT_CROSS | 0x10, 1, T0 + MS(ms));
        CHECK((o & 0x10) == 0x10, "other button changed at %llu", (unsigned long long)ms);
        int p = (o & NPS5_CT_CROSS) != 0;
        if (ms < 150) CHECK(p, "released before delay at %llu", (unsigned long long)ms);
        if (!p && !first_rel) first_rel = ms;
        if (p && !prev) edges++;
        prev = p;
    }
    CHECK(first_rel >= 150 && first_rel < 170, "first release at %llu", (unsigned long long)first_rel);
    CHECK(edges >= 3 && edges <= 4, "press edges in 1 s: %d", edges);
    // exact pattern at 1 ms: delay 150, rel 70, period 220
    nps5_ct_defaults(&t, 220);
    for (uint64_t ms = 0; ms < 700; ms++) {
        int p = (nps5_ct_step(&t, NPS5_CT_CROSS, 1, T0 + MS(ms)) & NPS5_CT_CROSS) != 0;
        int want = ms < 150 ? 1 : (((ms - 150) % 220) >= 70);
        CHECK(p == want, "ms %llu p=%d want=%d", (unsigned long long)ms, p, want);
    }
    // flag off: unchanged at any time
    nps5_ct_defaults(&t, 220);
    for (uint64_t ms = 0; ms < 700; ms += 7)
        CHECK(nps5_ct_step(&t, NPS5_CT_CROSS | 0x8000, 0, T0 + MS(ms)) == (NPS5_CT_CROSS | 0x8000), "off changed");
    // Cross not held: unchanged; releasing resets the timer (new hold starts with a full delay)
    nps5_ct_defaults(&t, 220);
    for (uint64_t ms = 0; ms < 400; ms += 5)
        nps5_ct_step(&t, NPS5_CT_CROSS, 1, T0 + MS(ms));
    CHECK(nps5_ct_step(&t, 0x2000, 1, T0 + MS(400)) == 0x2000, "no-cross changed");
    CHECK(nps5_ct_step(&t, NPS5_CT_CROSS, 1, T0 + MS(405)) == NPS5_CT_CROSS, "new hold must press");
    CHECK(nps5_ct_step(&t, NPS5_CT_CROSS, 1, T0 + MS(405 + 149)) == NPS5_CT_CROSS, "still in delay");
    // a tap shorter than the delay is untouched
    nps5_ct_defaults(&t, 220);
    CHECK(nps5_ct_step(&t, NPS5_CT_CROSS, 1, T0) == NPS5_CT_CROSS &&
              nps5_ct_step(&t, NPS5_CT_CROSS, 1, T0 + MS(100)) == NPS5_CT_CROSS,
          "tap changed");
    // period clamp + short period release window
    nps5_ct_defaults(&t, 10);
    CHECK(t.period_us == 100000 && t.rel_us == 33333, "clamp lo %llu %llu", (unsigned long long)t.period_us,
          (unsigned long long)t.rel_us);
    nps5_ct_defaults(&t, 99999);
    CHECK(t.period_us == 2000000, "clamp hi");
    printf(fails ? "cheatturbo_unit: %d FAILED\n" : "cheatturbo_unit: all passed\n", fails);
    return fails != 0;
}
