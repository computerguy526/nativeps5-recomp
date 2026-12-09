// SPDX-License-Identifier: GPL-2.0-or-later

package disasm

import (
	"testing"

	"golang.org/x/arch/x86/x86asm"
)

func restoreMwaitx(t *testing.T) {
	old := mwaitxPause
	t.Cleanup(func() { mwaitxPause = old })
}

// Off (the default): MONITORX/MWAITX decode exactly as before (x86asm: unrecognized), so titles translated without
// -mwaitx-pause keep their translation.
func TestMwaitxPauseOffKeepsDefaultDecode(t *testing.T) {
	restoreMwaitx(t)
	mwaitxPause = false
	for _, b := range [][]byte{{0x0f, 0x01, 0xfa}, {0x0f, 0x01, 0xfb}} {
		got, err := Decode(b)
		want, werr := x86asm.Decode(b, 64)
		if werr == nil || err == nil || got.Op != want.Op || got.Len != want.Len {
			t.Fatalf("% x: Decode %v/%d/%v, x86asm %v/%d/%v (both must refuse it)", b, got.Op, got.Len, err, want.Op, want.Len, werr)
		}
	}
	SetMwaitxPause(false)
	if MwaitxPause() {
		t.Fatal("SetMwaitxPause(false) turned the option on")
	}
}

// On: MONITORX is a 3-byte NOP, MWAITX a 3-byte PAUSE (the spin hint the lifter lowers to YIELD); the instruction after
// them decodes from the right offset; the rest of the 0F 01 group (MONITOR, MWAIT, RDTSCP, XGETBV, ...) is x86asm's.
func TestMwaitxPauseDecodes(t *testing.T) {
	restoreMwaitx(t)
	mwaitxPause = false
	SetMwaitxPause(true)
	if !MwaitxPause() {
		t.Fatal("SetMwaitxPause(true) did not turn the option on")
	}
	// the title's wait loop: mov rax, r13; xor ecx, ecx; xor edx, edx; monitorx; mov eax, [r13]; ... mov ecx, 2; xor eax, eax; mwaitx
	loop := []byte{0x4c, 0x89, 0xe8, 0x31, 0xc9, 0x31, 0xd2, 0x0f, 0x01, 0xfa, 0x41, 0x8b, 0x45, 0x00, 0xb9, 0x02, 0x00, 0x00, 0x00, 0x31, 0xc0, 0x0f, 0x01, 0xfb, 0xc3}
	var ops []x86asm.Op
	for off := 0; off < len(loop); {
		in, err := Decode(loop[off:])
		if err != nil || in.Len == 0 {
			t.Fatalf("offset %d: %v len %d err %v", off, in.Op, in.Len, err)
		}
		ops = append(ops, in.Op)
		off += in.Len
	}
	want := []x86asm.Op{x86asm.MOV, x86asm.XOR, x86asm.XOR, x86asm.NOP, x86asm.MOV, x86asm.MOV, x86asm.XOR, x86asm.PAUSE, x86asm.RET}
	if len(ops) != len(want) {
		t.Fatalf("ops %v, want %v", ops, want)
	}
	for i := range want {
		if ops[i] != want[i] {
			t.Fatalf("ops %v, want %v", ops, want)
		}
	}
	for _, b := range [][]byte{{0x0f, 0x01, 0xc8}, {0x0f, 0x01, 0xc9}, {0x0f, 0x01, 0xf9}, {0x0f, 0x01, 0xd0}, {0x0f, 0x01, 0xfc}, {0x0f, 0x01}} {
		got, gerr := Decode(b)
		want, werr := x86asm.Decode(b, 64)
		if got.Op != want.Op || got.Len != want.Len || (gerr == nil) != (werr == nil) {
			t.Fatalf("% x: Decode %v/%d, x86asm %v/%d (only MONITORX/MWAITX may change)", b, got.Op, got.Len, want.Op, want.Len)
		}
	}
	SetMwaitxPause(false) // off never clears an opt-in
	if !MwaitxPause() {
		t.Fatal("SetMwaitxPause(false) cleared the option")
	}
}
