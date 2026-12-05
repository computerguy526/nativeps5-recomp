package lifter

import (
	"fmt"
	"os"
	"os/exec"
	"path/filepath"
	"runtime"
	"strings"
	"testing"

	"golang.org/x/arch/x86/x86asm"
)

// load-zero site (ASTRO BOT 01.019 gi_probes): "movzx eax, byte [rbx+0x7a0]" then "mov [rbx+0x5e4], al".
var zeroSeq = []string{"0fb683a0070000", "8883e4050000"}

func liftZero(t *testing.T, entry uint64, site *PatchSite) []string {
	t.Helper()
	l := NewArm64LifterMode(nil, AddrBase)
	if site != nil {
		l.SetPatchSites(map[uint64]PatchSite{entry: *site})
	}
	return liftSeqCFG(t, l, execCase{name: "zero", code: zeroSeq, cfg: true}, entry)
}

// The patched lowering is the unpatched one plus six lines right behind the load: flag test, clear of w19 (eax), label.
func TestPatchLoadZeroText(t *testing.T) {
	const entry = 0x50000
	base := liftZero(t, entry, nil)
	got := liftZero(t, entry, &PatchSite{Slot: 5, ZeroLoadW: "w19"})
	at := -1
	for i, ln := range got {
		if strings.Contains(ln, PatchFlagsSymbol+"@PAGE") && !strings.Contains(ln, "PAGEOFF") {
			at = i
		}
	}
	if at < 0 || at+6 > len(got) || len(got) != len(base)+6 {
		t.Fatalf("no zero wrapper (len %d vs %d) in\n%s", len(got), len(base), strings.Join(got, "\n"))
	}
	if got[at+2] != "    ldrb w16, [x16, #5]" || !strings.HasPrefix(got[at+3], "    cbz w16, L_pz_") || got[at+4] != "    mov w19, wzr" ||
		got[at+5] != strings.TrimPrefix(strings.TrimSpace(got[at+3]), "cbz w16, ")+":" {
		t.Errorf("wrapper: %q", got[at:at+6])
	}
	rest := append(append([]string{}, got[:at]...), got[at+6:]...)
	if strings.Join(rest, "\n") != strings.Join(base, "\n") {
		t.Errorf("text around the wrapper differs from the unpatched lowering")
	}
	for _, ln := range got[at : at+6] {
		for _, bad := range []string{"cmp ", "tst ", "adds ", "subs ", "msr ", "x17"} {
			if strings.Contains(ln, bad) {
				t.Errorf("wrapper line %q touches flags or another register", ln)
			}
		}
	}
}

// Runs it on the host: flag 0 = the game's flag byte (1) is stored, flag non-zero = 0 is stored; eax is the zero-extended
// byte or 0, the upper half of rax is clear either way.
func TestPatchLoadZeroExec(t *testing.T) {
	if out := runZeroExec(t, 2, "flag * 0x80"); out != "0 1 1\n1 0 0\n" {
		t.Errorf("flag/byte/rax = %q, want %q (flag 0: byte 1 loaded; flag 1: 0; rax upper half clear)", out, "0 1 1\n1 0 0\n")
	}
}

// The in-game key writes the flag byte as exactly 0 / 1 (nps5_patches_live_set) while the lifted code keeps running: the same
// code, flipped 0 -> 1 -> 0 -> 1 between calls, follows every flip (the 1 is as live as the profile's 0x80-style non-zero).
func TestPatchLoadZeroLiveFlip(t *testing.T) {
	want := "0 1 1\n1 0 0\n2 1 1\n3 0 0\n"
	if out := runZeroExec(t, 4, "flag & 1"); out != want {
		t.Errorf("live flips = %q, want %q", out, want)
	}
}

func runZeroExec(t *testing.T, n int, flagExpr string) string {
	if runtime.GOOS != "darwin" || runtime.GOARCH != "arm64" {
		t.Skip("needs an arm64 Mac (host lowering)")
	}
	if _, err := exec.LookPath("clang"); err != nil {
		t.Skip("clang not found")
	}
	lines := liftZero(t, 0x60000, &PatchSite{Slot: 3, ZeroLoadW: "w19"})
	var asm strings.Builder
	asm.WriteString(".text\n.globl _lifted_0\n.p2align 2\n_lifted_0:\n")
	asm.WriteString("    stp x29, x30, [sp, #-112]!\n    mov x29, sp\n    stp x19, x20, [sp, #16]\n    stp x21, x22, [sp, #32]\n" +
		"    stp x23, x24, [sp, #48]\n    stp x25, x26, [sp, #64]\n    stp x27, x28, [sp, #80]\n    str x0, [sp, #96]\n")
	regs := []x86asm.Reg{x86asm.RAX, x86asm.RBX}
	for k, r := range regs {
		fmt.Fprintf(&asm, "    ldr %s, [x0, #%d]\n", arm64RegMap[r].X, 8*k)
	}
	asm.WriteString("    ldr x27, [x0, #16]\n    mov x28, #0\n")
	for _, ln := range lines {
		asm.WriteString(ln + "\n")
	}
	asm.WriteString("    ldr x16, [sp, #96]\n")
	for k, r := range regs {
		fmt.Fprintf(&asm, "    str %s, [x16, #%d]\n", arm64RegMap[r].X, 8*k)
	}
	asm.WriteString("    ldp x19, x20, [sp, #16]\n    ldp x21, x22, [sp, #32]\n    ldp x23, x24, [sp, #48]\n" +
		"    ldp x25, x26, [sp, #64]\n    ldp x27, x28, [sp, #80]\n    ldp x29, x30, [sp], #112\n    ret\n")
	c := `#include <stdint.h>
#include <stdio.h>
uint8_t nps5_guest_patch_flags[32];
void lifted_0(uint64_t *);
int main(void) {
    for (int flag = 0; flag < @N@; flag++) {
        static uint64_t tcb[32], ctx[512];
        static uint8_t obj[0x800];
        obj[0x7a0] = 1; obj[0x5e4] = 9;
        tcb[0x70 / 8] = (uint64_t)ctx;
        uint64_t st[3] = {0xffffffff00000005ull, (uint64_t)obj, (uint64_t)tcb};
        nps5_guest_patch_flags[3] = (uint8_t)(@F@);
        lifted_0(st);
        printf("%d %d %llx\n", flag, obj[0x5e4], (unsigned long long)st[0]);
    }
    return 0;
}
`
	c = strings.NewReplacer("@N@", fmt.Sprint(n), "@F@", flagExpr).Replace(c)
	dir := t.TempDir()
	cp, sp, bin := filepath.Join(dir, "d.c"), filepath.Join(dir, "l.s"), filepath.Join(dir, "t")
	if err := os.WriteFile(cp, []byte(c), 0o644); err != nil {
		t.Fatal(err)
	}
	if err := os.WriteFile(sp, []byte(asm.String()), 0o644); err != nil {
		t.Fatal(err)
	}
	if o, err := exec.Command("clang", "-arch", "arm64", "-O1", "-w", "-o", bin, cp, sp).CombinedOutput(); err != nil {
		t.Fatalf("clang: %v\n%s\n%s", err, o, asm.String())
	}
	out, err := exec.Command(bin).Output()
	if err != nil {
		t.Fatal(err)
	}
	return string(out)
}
