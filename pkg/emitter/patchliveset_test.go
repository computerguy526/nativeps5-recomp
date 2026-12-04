package emitter

import (
	"os"
	"os/exec"
	"path/filepath"
	"testing"
)

// nps5_patches_live_set: refused before resolve, writes the flag byte after, rejects bad indexes.
func TestPatchLiveSetFlag(t *testing.T) {
	if _, err := exec.LookPath("clang"); err != nil {
		t.Skip("clang not found")
	}
	dir := t.TempDir()
	code := `#include "nps5_patches.h"
static const uint64_t sites[] = {0x401003ull};
#define D(k, slot) {k, "T", "on", "off", "", "NPS5_T_" k, slot, 0, 1, sites}
int main(void) {
  uint8_t fl[32] = {0};
  Nps5PatchDesc d[2] = {D("a", 3), D("b", 5)};
  nps5_patches_register(1, "p", d, 2, fl, 32);
  if (nps5_patches_live_set(0, 1) != -1 || fl[3]) { printf("before resolve\n"); return 1; }
  nps5_patches_resolve();
  if (nps5_patches_live_set(0, 1) != 1 || fl[3] != 1 || nps5_patches_get(0) != 1 || fl[5]) { printf("on\n"); return 1; }
  if (nps5_patches_live_set(1, 7) != 1 || fl[5] != 1) { printf("nonzero\n"); return 1; }
  if (nps5_patches_live_set(0, 0) != 0 || fl[3] != 0) { printf("off\n"); return 1; }
  if (nps5_patches_live_set(-1, 1) != -1 || nps5_patches_live_set(2, 1) != -1) { printf("range\n"); return 1; }
  printf("ok\n");
  return 0;
}`
	src := filepath.Join(dir, "m.c")
	if err := os.WriteFile(src, []byte(code), 0o644); err != nil {
		t.Fatal(err)
	}
	core := filepath.Join("..", "runtime", "core")
	bin := filepath.Join(dir, "t")
	if out, err := exec.Command("clang", "-Wall", "-Werror", "-I"+core, src, filepath.Join(core, "nps5_patches.c"), "-o", bin).CombinedOutput(); err != nil {
		t.Fatalf("clang: %v\n%s", err, out)
	}
	cmd := exec.Command(bin)
	cmd.Env = []string{"PATH=" + os.Getenv("PATH")}
	out, err := cmd.CombinedOutput()
	if err != nil {
		t.Fatalf("%v\n%s", err, out)
	}
}
