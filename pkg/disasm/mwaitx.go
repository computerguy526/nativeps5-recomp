// SPDX-License-Identifier: GPL-2.0-or-later

package disasm

import "golang.org/x/arch/x86/x86asm"

// AMD user-mode monitor/wait. x86asm has no op for MONITORX (0F 01 FA) or MWAITX (0F 01 FB): it reports
// "unrecognized instruction", discovery ends the block there, and the first time a guest spin-wait reaches one the
// dispatch finds no code at that address and the title stops ("Unresolved indirect jump/call" to the MONITORX).
// Console code uses the pair in wait loops: arm a monitor on a counter, re-check it, MWAITX (ECX bit 1 = timer, EBX =
// limit), re-check the counter and a clock, loop.
//
// With -mwaitx-pause MONITORX decodes as a 3-byte NOP and MWAITX as a 3-byte PAUSE (lowered to arm64 YIELD). That is
// exact for the guest: neither writes a register or flag, and MWAITX may return at any time (an interrupt, the timer,
// any store to the monitored line, or no reason), so every correct use re-checks its condition after it; without a
// monitor the wait simply returns at once and the loop polls with a spin hint.
//
// Off by default: titles translated without the flag keep their translation byte for byte.

var mwaitxPause bool

// SetMwaitxPause turns MONITORX/MWAITX decoding on for this process (translator flag -mwaitx-pause). Call it before
// NewDisassembler; off never clears an earlier opt-in.
func SetMwaitxPause(on bool) {
	if on {
		mwaitxPause = true
	}
}

// MwaitxPause reports whether MONITORX decodes as NOP and MWAITX as PAUSE.
func MwaitxPause() bool { return mwaitxPause }

// decodeMwaitx decodes MONITORX as NOP and MWAITX as PAUSE (3 bytes each) when -mwaitx-pause is on.
func decodeMwaitx(b []byte) (x86asm.Inst, bool) {
	if !mwaitxPause || len(b) < 3 || b[0] != 0x0f || b[1] != 0x01 || (b[2] != 0xfa && b[2] != 0xfb) {
		return x86asm.Inst{}, false
	}
	if b[2] == 0xfa {
		return x86asm.Inst{Op: x86asm.NOP, Len: 3, Mode: 64}, true
	}
	return x86asm.Inst{Op: x86asm.PAUSE, Len: 3, Mode: 64}, true
}
