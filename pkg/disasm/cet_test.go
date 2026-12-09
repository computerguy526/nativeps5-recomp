// SPDX-License-Identifier: GPL-2.0-or-later

package disasm

import (
	"testing"

	"golang.org/x/arch/x86/x86asm"
)

func restoreCET(t *testing.T) {
	old := cetNop
	t.Cleanup(func() { cetNop = old })
}

// Off (the default): ENDBR64/ENDBR32 decode exactly as before (x86asm: a 1-byte op-0 prefix), so titles
// translated without -cet-nop keep their translation.
func TestCETNopOffKeepsDefaultDecode(t *testing.T) {
	restoreCET(t)
	cetNop = false
	for _, b := range [][]byte{{0xf3, 0x0f, 0x1e, 0xfa}, {0xf3, 0x0f, 0x1e, 0xfb}} {
		got, err := Decode(b)
		want, werr := x86asm.Decode(b, 64)
		if (err == nil) != (werr == nil) || got.Op != want.Op || got.Len != want.Len {
			t.Fatalf("% x: Decode %v/%d/%v, x86asm %v/%d/%v", b, got.Op, got.Len, err, want.Op, want.Len, werr)
		}
	}
	SetCETNop(false)
	if CETNop() {
		t.Fatal("SetCETNop(false) turned the option on")
	}
}

func TestCETNopDecodesEndbrAsNop(t *testing.T) {
	restoreCET(t)
	cetNop = false
	SetCETNop(true)
	if !CETNop() {
		t.Fatal("SetCETNop(true) did not turn the option on")
	}
	for _, b := range [][]byte{{0xf3, 0x0f, 0x1e, 0xfa, 0x55}, {0xf3, 0x0f, 0x1e, 0xfb}} {
		got, err := Decode(b)
		if err != nil || got.Op != x86asm.NOP || got.Len != 4 {
			t.Fatalf("% x: got %v len %d err %v, want NOP len 4", b, got.Op, got.Len, err)
		}
	}
	// Other F3 0F 1E forms (RDSSP, reserved NOPs) and plain REP prefixes are left to x86asm.
	for _, b := range [][]byte{{0xf3, 0x0f, 0x1e, 0xc8}, {0xf3, 0x48, 0xa5}, {0xf3, 0x0f, 0x1e}} {
		got, _ := Decode(b)
		want, _ := x86asm.Decode(b, 64)
		if got.Op != want.Op || got.Len != want.Len {
			t.Fatalf("% x: Decode %v/%d, x86asm %v/%d (only ENDBR64/32 may change)", b, got.Op, got.Len, want.Op, want.Len)
		}
	}
	SetCETNop(false) // off never clears an opt-in
	if !CETNop() {
		t.Fatal("SetCETNop(false) cleared the option")
	}
}

// A function that starts with endbr64 (a CPU-feature probe compiled with -fcf-protection): without the
// option discovery stops at the undecoded prefix and the function body is a trap; with it the body is
// recovered up to its ret.
func TestCFGFunctionStartingWithEndbr64(t *testing.T) {
	restoreCET(t)
	body := []byte{
		0xf3, 0x0f, 0x1e, 0xfa, // endbr64
		0x31, 0xc0, // xor eax, eax
		0x0f, 0xa2, // cpuid
		0xc3, // ret
	}
	ops := func(on bool) []x86asm.Op {
		cetNop = on
		img := make([]byte, 0x200)
		copy(img[0x100:], body)
		d, err := NewDisassembler(switchTestELF(img))
		if err != nil {
			t.Fatal(err)
		}
		if err := d.AnalyzeReachable([]uint64{0x100}); err != nil {
			t.Fatal(err)
		}
		fn := d.Functions[0x100]
		if fn == nil {
			t.Fatal("function not recovered")
		}
		var out []x86asm.Op
		for _, a := range fn.BlockOrder {
			for _, in := range fn.Blocks[a].Insts {
				out = append(out, in.Inst.Op)
			}
		}
		return out
	}
	off := ops(false)
	if len(off) != 1 || off[0] != x86asm.UD2 {
		t.Fatalf("default: ops %v, want the trap [UD2] (unchanged behaviour)", off)
	}
	on := ops(true)
	want := []x86asm.Op{x86asm.NOP, x86asm.XOR, x86asm.CPUID, x86asm.RET}
	if len(on) != len(want) {
		t.Fatalf("-cet-nop: ops %v, want %v", on, want)
	}
	for i := range want {
		if on[i] != want[i] {
			t.Fatalf("-cet-nop: ops %v, want %v", on, want)
		}
	}
}
