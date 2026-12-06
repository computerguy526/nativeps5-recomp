// SPDX-License-Identifier: GPL-2.0-or-later

package disasm

import "golang.org/x/arch/x86/x86asm"

// CET landing pads. x86asm has no op for ENDBR64 (F3 0F 1E FA) or ENDBR32 (F3 0F 1E FB): it returns
// the F3 prefix alone as a one-byte instruction of op 0, which discovery turns into UD2, so a
// function compiled with -fcf-protection (it starts with endbr64) is translated as a trap and the
// first call to it stops the title. With -cet-nop the four bytes decode as one NOP; on the console
// (and on every CPU without CET enforcement) they are a NOP too.
//
// Off by default: titles translated without the flag keep their translation byte for byte.

var cetNop bool

// SetCETNop turns ENDBR64/ENDBR32 decoding as NOP on for this process (translator flag -cet-nop).
// Call it before NewDisassembler; off never clears an earlier opt-in.
func SetCETNop(on bool) {
	if on {
		cetNop = true
	}
}

// CETNop reports whether ENDBR64/ENDBR32 decode as NOP.
func CETNop() bool { return cetNop }

// decodeCET decodes ENDBR64 / ENDBR32 as a 4-byte NOP when -cet-nop is on.
func decodeCET(b []byte) (x86asm.Inst, bool) {
	if !cetNop || len(b) < 4 || b[0] != 0xf3 || b[1] != 0x0f || b[2] != 0x1e || (b[3] != 0xfa && b[3] != 0xfb) {
		return x86asm.Inst{}, false
	}
	return x86asm.Inst{Op: x86asm.NOP, Len: 4, Mode: 64}, true
}
