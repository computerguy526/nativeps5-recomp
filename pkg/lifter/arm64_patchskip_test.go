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

// skip-store site (ASTRO BOT cheat_jump): "mov byte [rbx+0x158], 1" followed by "mov eax, 1".
var skipSeq = []string{"c6835801000001", "b801000000"}

func liftSkip(t *testing.T, entry uint64, site *PatchSite) []string {
	t.Helper()
	l := NewArm64LifterMode(nil, AddrBase)
	if site != nil {
		l.SetPatchSites(map[uint64]PatchSite{entry: *site})
	}
	return liftSeqCFG(t, l, execCase{name: "skip", code: skipSeq, cfg: true}, entry)
}

// The skip wrapper is the flag test in front of the unpatched lowering plus one label behind it;
// nothing else changes, and only x16 is written.
func TestPatchSkipStoreText(t *testing.T) {
	const entry = 0x50000
	base := liftSkip(t, entry, nil)
	got := liftSkip(t, entry, &PatchSite{Slot: 7, Skip: true})
	at, lbl := -1, -1
	for i, ln := range got {
		if strings.Contains(ln, PatchFlagsSymbol+"@PAGE") && !strings.Contains(ln, "PAGEOFF") {
			at = i
		}
		if strings.HasPrefix(ln, fmt.Sprintf("L_ps_0x%x_", entry)) && strings.HasSuffix(ln, ":") {
			lbl = i
		}
	}
	if at < 0 || lbl < at+4 {
		t.Fatalf("no skip wrapper in\n%s", strings.Join(got, "\n"))
	}
	if got[at+2] != "    ldrb w16, [x16, #7]" || !strings.HasPrefix(got[at+3], "    cbnz w16, L_ps_") {
		t.Errorf("wrapper head: %q %q", got[at+2], got[at+3])
	}
	if !strings.HasSuffix(got[at+3], strings.TrimSuffix(got[lbl], ":")) {
		t.Errorf("cbnz target %q is not the label %q", got[at+3], got[lbl])
	}
	rest := append(append([]string{}, got[:at]...), got[at+4:lbl]...)
	rest = append(rest, got[lbl+1:]...)
	if strings.Join(rest, "\n") != strings.Join(base, "\n") {
		t.Errorf("text around the wrapper differs from the unpatched lowering:\n%s\n--- unpatched\n%s", strings.Join(rest, "\n"), strings.Join(base, "\n"))
	}
	for _, ln := range got[at : at+4] {
		for _, bad := range []string{"cmp ", "tst ", "adds ", "subs ", "msr ", "x17"} {
			if strings.Contains(ln, bad) {
				t.Errorf("wrapper line %q touches flags or another register", ln)
			}
		}
	}
	// a branch-only prefix is not produced for a skip site
	for _, ln := range got {
		if strings.Contains(ln, "L_pp_") {
			t.Errorf("branch patch point in a skip site: %q", ln)
		}
	}
}

// Runs it on the host: flag 0 = the store happens (byte 1), flag non-zero = the byte stays 0;
// the instruction after it runs either way.
func TestPatchSkipStoreExec(t *testing.T) {
	if runtime.GOOS != "darwin" || runtime.GOARCH != "arm64" {
		t.Skip("needs an arm64 Mac (host lowering)")
	}
	if _, err := exec.LookPath("clang"); err != nil {
		t.Skip("clang not found")
	}
	lines := liftSkip(t, 0x60000, &PatchSite{Slot: 3, Skip: true})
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
    for (int flag = 0; flag < 2; flag++) {
        static uint64_t tcb[32], ctx[512];
        static uint8_t obj[0x200];
        obj[0x158] = 0;
        tcb[0x70 / 8] = (uint64_t)ctx;
        uint64_t st[3] = {5, (uint64_t)obj, (uint64_t)tcb};
        nps5_guest_patch_flags[3] = (uint8_t)(flag * 0x80);
        nps5_guest_patch_flags[2] = nps5_guest_patch_flags[4] = (uint8_t)!flag;
        lifted_0(st);
        printf("%d %d %llu\n", flag, obj[0x158], (unsigned long long)st[0]);
    }
    return 0;
}
`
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
	if want := "0 1 1\n1 0 1\n"; string(out) != want {
		t.Errorf("flag/byte/eax = %q, want %q (flag 0: store happens; flag 1: skipped; next insn runs)", out, want)
	}
}
