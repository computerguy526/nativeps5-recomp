// Host test of nps5_tier1_paths.h: NPS5_TIER1_TRANSLATOR / NPS5_TIER1_MANIFEST override the baked tier-1 paths only when set and not empty.
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "nps5_tier1_paths.h"

static int fails;
#define CHECK(c, m)                                                                                                    \
    do {                                                                                                               \
        if (!(c)) {                                                                                                    \
            printf("FAIL %s\n", m);                                                                                    \
            fails++;                                                                                                   \
        } else                                                                                                         \
            printf("ok   %s\n", m);                                                                                    \
    } while (0)

int main(void) {
    static const char baked_t[] = "/build/mac/ps5recomp/bin/ps4-recomp", baked_m[] = "/build/mac/out/manifest.json";
    unsetenv("NPS5_TIER1_TRANSLATOR");
    unsetenv("NPS5_TIER1_MANIFEST");
    CHECK(nps5_tier1_path("NPS5_TIER1_TRANSLATOR", baked_t) == baked_t, "unset: the baked translator (same pointer)");
    CHECK(nps5_tier1_path("NPS5_TIER1_MANIFEST", baked_m) == baked_m, "unset: the baked manifest");
    setenv("NPS5_TIER1_TRANSLATOR", "", 1);
    CHECK(nps5_tier1_path("NPS5_TIER1_TRANSLATOR", baked_t) == baked_t, "empty: the baked translator");
    setenv("NPS5_TIER1_TRANSLATOR", "/other mac/ü/ps4-recomp", 1);
    setenv("NPS5_TIER1_MANIFEST", "/other mac/manifest.json", 1);
    CHECK(!strcmp(nps5_tier1_path("NPS5_TIER1_TRANSLATOR", baked_t), "/other mac/ü/ps4-recomp"),
          "set: this Mac's translator (blanks, non-ASCII kept)");
    CHECK(!strcmp(nps5_tier1_path("NPS5_TIER1_MANIFEST", baked_m), "/other mac/manifest.json"),
          "set: this Mac's manifest");
    CHECK(nps5_tier1_path("NPS5_TIER1_MANIFEST", "") != NULL &&
              !strcmp(nps5_tier1_path("NPS5_TIER1_MANIFEST", ""), "/other mac/manifest.json"),
          "set with nothing baked: the override");
    unsetenv("NPS5_TIER1_MANIFEST");
    CHECK(nps5_tier1_path("NPS5_TIER1_MANIFEST", baked_m) == baked_m,
          "the two words are independent (manifest unset, translator set)");
    printf("%s (%d failed)\n", fails ? "FAILED" : "PASS", fails);
    return fails != 0;
}
