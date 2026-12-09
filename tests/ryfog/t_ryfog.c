// Host test of the [ryfog] define-list rewrite (pkg/runtime/modules/libSceAnyPS5/nps5_ryfog_logic.h), synthetic lists only
// (made-up names and addresses). Build/run: tools/ryfog_unit.sh
#include "../../pkg/runtime/modules/libSceAnyPS5/nps5_ryfog_logic.h"
#include <stdio.h>

static int fails;
#define CHECK(c, ...)                                                                                                  \
  do {                                                                                                                 \
    if (!(c)) {                                                                                                        \
      fails++;                                                                                                         \
      printf("FAIL %s:%d: ", __FILE__, __LINE__);                                                                      \
      printf(__VA_ARGS__);                                                                                             \
      printf("\n");                                                                                                    \
    }                                                                                                                  \
  } while (0)

// "A B C" -> list with pointers 0x1000 + 0x10*i (or the given base)
static int mk(Nps5RfName *l, const char *names, uint64_t base) {
  int n = 0;
  const char *s = names;
  while (*s) {
    while (*s == ' ') s++;
    if (!*s) break;
    const char *e = s;
    while (*e && *e != ' ') e++;
    memcpy(l[n].name, s, (size_t)(e - s));
    l[n].name[e - s] = 0;
    l[n].ptr = base + 0x10ULL * (uint64_t)n;
    n++;
    s = e;
  }
  return n;
}

static int names_are(const Nps5RfName *l, int n, const char *want) {
  char buf[4096];
  int k = 0;
  for (int i = 0; i < n; i++) k += snprintf(buf + k, sizeof buf - (size_t)k, "%s%s", i ? " " : "", l[i].name);
  buf[k] = 0;
  if (strcmp(buf, want)) {
    printf("  got  [%s]\n  want [%s]\n", buf, want);
    return 0;
  }
  return 1;
}

static void rule(Nps5RfRule *r, const char *t) {
  nps5_rf_clear(r);
  int bad = nps5_rf_parse(r, t, strlen(t));
  CHECK(bad == 0, "rule '%s': %d malformed", t, bad);
}

int main(void) {
  Nps5RfRule r;
  Nps5RfName in[NPS5_RF_MAX_LIST], out[NPS5_RF_MAX_LIST];
  int n, m;

  // ---- parser
  rule(&r, "-M0A,-M0B\n+BLK1@0x7000\n+BLK2@7010 # comment, with commas\n  @ANCHOR  \n\n# only a comment\n");
  CHECK(r.ndrop == 2 && !strcmp(r.drop[0], "M0A") && !strcmp(r.drop[1], "M0B"), "drops");
  CHECK(r.nblock == 2 && !strcmp(r.block[1], "BLK2") && r.block_addr[0] == 0x7000 && r.block_addr[1] == 0x7010, "block");
  CHECK(!strcmp(r.anchor, "ANCHOR"), "anchor");
  nps5_rf_clear(&r);
  {
    const char *t = "X,+Y,+Z@,+Z@0xq,-,-A B,+@0x10,+N@0x0,-OK";
    CHECK(nps5_rf_parse(&r, t, strlen(t)) == 8 && r.ndrop == 1 && !strcmp(r.drop[0], "OK") && r.nblock == 0,
          "malformed items are counted and skipped, the good one is kept");
  }
  nps5_rf_clear(&r);
  CHECK(nps5_rf_parse(&r, "+LONG@0x12345678901234567", 25) == 1, "address longer than 64 bits refused");

  // ---- mode-0 list -> reference form: the family is replaced by the block at the first family position
  rule(&r, "-CUST,-CUST_SW,-CUST_SW_PT,-NO_WAVE,-PORTAL,+CUST@0x9000,+CELLS@0x9010,+WAVE@0x9020,+PORTAL@0x9030");
  n = mk(in, "DEFERRED NO_INDOOR NO_WAVE CUST CUST_SW CUST_SW_PT PORTAL MULTIPASS_FOG", 0x1000);
  m = nps5_rf_apply(&r, in, n, out, NPS5_RF_MAX_LIST);
  CHECK(m == 7 && names_are(out, m, "DEFERRED NO_INDOOR CUST CELLS WAVE PORTAL MULTIPASS_FOG"), "mode-0 list rewritten");
  CHECK(out[2].ptr == 0x9000 && out[5].ptr == 0x9030, "block entries carry the rule's addresses");
  CHECK(out[0].ptr == 0x1000 && out[1].ptr == 0x1010 && out[6].ptr == 0x1070, "names outside the family keep their pointers");
  CHECK(nps5_rf_differs(in, n, out, m), "differs");

  // ---- already in reference form: unchanged (idempotent), also when applied twice
  n = mk(in, "DEFERRED NO_INDOOR CUST CELLS WAVE PORTAL MULTIPASS_FOG", 0x1000);
  in[2].ptr = 0x9000, in[3].ptr = 0x9010, in[4].ptr = 0x9020, in[5].ptr = 0x9030;
  m = nps5_rf_apply(&r, in, n, out, NPS5_RF_MAX_LIST);
  CHECK(m == n && !nps5_rf_differs(in, n, out, m), "reference list unchanged");
  Nps5RfName out2[NPS5_RF_MAX_LIST];
  n = mk(in, "DEFERRED NO_WAVE CUST CUST_SW X", 0x1000);
  m = nps5_rf_apply(&r, in, n, out, NPS5_RF_MAX_LIST);
  int m2 = nps5_rf_apply(&r, out, m, out2, NPS5_RF_MAX_LIST);
  CHECK(m2 == m && !nps5_rf_differs(out, m, out2, m2), "rewrite is idempotent");

  // ---- key-specific names around the block keep their order; a family name after a key-specific one is still removed
  n = mk(in, "A1 CUST B1 CUST_SW B2 PORTAL C1", 0x1000);
  m = nps5_rf_apply(&r, in, n, out, NPS5_RF_MAX_LIST);
  CHECK(names_are(out, m, "A1 CUST CELLS WAVE PORTAL B1 B2 C1"), "scattered family collapses to the block at the first one");

  // ---- no family name at all: block after the anchor, or at the end without one
  rule(&r, "-CUST_SW,+CUST@0x9000,+PORTAL@0x9030,@DEFERRED");
  n = mk(in, "NO_INDOOR DEFERRED MULTIPASS", 0x1000);
  m = nps5_rf_apply(&r, in, n, out, NPS5_RF_MAX_LIST);
  CHECK(names_are(out, m, "NO_INDOOR DEFERRED CUST PORTAL MULTIPASS"), "block inserted after the anchor");
  n = mk(in, "NO_INDOOR MULTIPASS", 0x1000);
  m = nps5_rf_apply(&r, in, n, out, NPS5_RF_MAX_LIST);
  CHECK(names_are(out, m, "NO_INDOOR MULTIPASS CUST PORTAL"), "anchor missing: block at the end");
  n = mk(in, "", 0x1000);
  m = nps5_rf_apply(&r, in, n, out, NPS5_RF_MAX_LIST);
  CHECK(m == 2 && names_are(out, m, "CUST PORTAL"), "empty list gets the block");

  // ---- drops only: family removed in place; list without family untouched
  rule(&r, "-CUST_SW,-CUST_SW_PT");
  n = mk(in, "DEFERRED CUST CUST_SW CUST_SW_PT CELLS", 0x1000);
  m = nps5_rf_apply(&r, in, n, out, NPS5_RF_MAX_LIST);
  CHECK(names_are(out, m, "DEFERRED CUST CELLS") && out[1].ptr == 0x1010 && out[2].ptr == 0x1040, "drops only");
  n = mk(in, "DEFERRED CUST CELLS", 0x1000);
  m = nps5_rf_apply(&r, in, n, out, NPS5_RF_MAX_LIST);
  CHECK(!nps5_rf_differs(in, n, out, m), "drops only, nothing to drop: unchanged");

  // ---- capacity: a result that does not fit is refused (-1), the caller keeps the list
  rule(&r, "+B1@0x10,+B2@0x20,+B3@0x30");
  n = mk(in, "A B", 0x1000);
  CHECK(nps5_rf_apply(&r, in, n, out, 4) == -1, "overflow refused");
  CHECK(nps5_rf_apply(&r, in, n, out, 5) == 5, "exact fit");

  // ---- the count / capacity words the shim writes for a rewritten list (n | bit 31 = storage not owned)
  {
    const uint32_t words = (uint32_t)m | 0x80000000u;
    CHECK((words & 0x7fffffffu) == (uint32_t)m && (int32_t)words < 0, "not-owned capacity word");
  }

  // ---- names are validated: separators and odd characters are not names
  CHECK(nps5_rf_valid_name("GFX_A1", 6) && !nps5_rf_valid_name("A-B", 3) && !nps5_rf_valid_name("", 0), "valid names");

  if (fails) {
    printf("t_ryfog: %d FAILED\n", fails);
    return 1;
  }
  printf("t_ryfog: all passed\n");
  return 0;
}
