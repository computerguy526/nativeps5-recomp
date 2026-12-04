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

// The invincibility cheat (cheat_godmode) on synthetic data: a "can take damage" test of the shape the
// shipped profiles patch (a byte compare, a near je to the "return false" block), lifted with a
// branch-always patch site on the je and run on the host. No game code: the bytes below are a
// hand-made function.
//
//	0:  cmp byte [rdi+0x94c], 0    ; the object's "may be hurt" byte
//	7:  je 20                      ; 0f 84 rel32 (the site; taken = "cannot take damage")
//	13: mov eax, 1                 ; "can take damage"
//	18: jmp 22
//	20: xor eax, eax               ; "cannot take damage" (return false)
//	22: mov ebx, 7                 ; end marker: both paths reach it
var godmodeSeq = []string{"80bf4c09000000", "0f8407000000", "b801000000", "eb02", "31c0", "bb07000000"}

const godmodeSite = 7

// Flag off: the game's answer (eax = the object's byte != 0, the hero can be hurt when it is 1).
// Flag on: always the "return false" block (eax = 0), whatever the byte says; the code after the
// branch runs either way (ebx = 7).
func TestPatchGodmodeShapeExec(t *testing.T) {
	if runtime.GOOS != "darwin" || runtime.GOARCH != "arm64" {
		t.Skip("needs an arm64 Mac (host lowering)")
	}
	if _, err := exec.LookPath("clang"); err != nil {
		t.Skip("clang not found")
	}
	const entry = 0x70000
	l := NewArm64LifterMode(nil, AddrBase)
	l.SetPatchSites(map[uint64]PatchSite{entry + godmodeSite: {Slot: 5, Always: true}})
	lines := liftSeqCFG(t, l, execCase{name: "godmode", code: godmodeSeq, cfg: true}, entry)
	if !strings.Contains(strings.Join(lines, "\n"), "L_pp_") {
		t.Fatalf("no patch point at the je:\n%s", strings.Join(lines, "\n"))
	}
	var asm strings.Builder
	asm.WriteString(".text\n.globl _lifted_0\n.p2align 2\n_lifted_0:\n")
	asm.WriteString("    stp x29, x30, [sp, #-112]!\n    mov x29, sp\n    stp x19, x20, [sp, #16]\n    stp x21, x22, [sp, #32]\n" +
		"    stp x23, x24, [sp, #48]\n    stp x25, x26, [sp, #64]\n    stp x27, x28, [sp, #80]\n    str x0, [sp, #96]\n")
	regs := []x86asm.Reg{x86asm.RAX, x86asm.RBX, x86asm.RDI}
	for k, r := range regs {
		fmt.Fprintf(&asm, "    ldr %s, [x0, #%d]\n", arm64RegMap[r].X, 8*k)
	}
	asm.WriteString("    ldr x27, [x0, #24]\n    mov x28, #0\n") // FS base: a TCB whose +0x70 slot points at a context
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
    for (int flag = 0; flag < 2; flag++)
        for (int hurt = 0; hurt < 2; hurt++) {
            static uint64_t tcb[32], ctx[512];
            static uint8_t obj[0xa00];
            obj[0x94c] = (uint8_t)hurt;
            tcb[0x70 / 8] = (uint64_t)ctx;
            uint64_t st[4] = {0x55, 0, (uint64_t)obj, (uint64_t)tcb};
            nps5_guest_patch_flags[5] = (uint8_t)(flag * 0x40);
            nps5_guest_patch_flags[4] = nps5_guest_patch_flags[6] = (uint8_t)!flag; /* neighbours are not read */
            lifted_0(st);
            printf("%d %d %llu %llu\n", flag, hurt, (unsigned long long)st[0], (unsigned long long)st[1]);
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
	// flag hurt -> eax ebx
	if want := "0 0 0 7\n0 1 1 7\n1 0 0 7\n1 1 0 7\n"; string(out) != want {
		t.Errorf("flag/byte/eax/ebx = %q, want %q (flag off: the game's answer; flag on: never hurt)", out, want)
	}
}
