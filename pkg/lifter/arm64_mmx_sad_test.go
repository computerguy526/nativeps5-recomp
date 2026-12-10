package lifter

import (
	"fmt"
	"strings"
	"testing"

	"golang.org/x/arch/x86/x86asm"
	"ps4-recomp/pkg/disasm"
)

// PSADBW and PEXTRW with MMX registers (SSE forms on the 64-bit MMX file): PSADBW mm, mm/m64 writes the
// sum of the eight absolute byte differences to bits 15:0 and zeroes bits 63:16; PEXTRW r32, mm, imm8
// zero-extends word imm8 & 3 of the register. Both were lowered as unsupported stubs before (one
// Unity player eboot has 48 PSADBW mm,mm sites and one PEXTRW r32,mm site, reached on a stage load).
func TestExecMmxPsadbwPextrw(t *testing.T) {
	pats := [][2]uint64{
		{0x0000000000000000, 0xffffffffffffffff}, // 8 x 255: the largest sum
		{0x0123456789abcdef, 0xfedcba9876543210},
		{0x8080808080808080, 0x7f7f7f7f7f7f7f7f},
		{0x1122334455667788, 0x1122334455667788}, // equal: 0
		{0x00ff00ff00ff00ff, 0xff00ff00ff00ff00},
	}
	var cases []execCase
	for i, p := range pats {
		for _, imm := range []int{0, 1, 2, 3, 5} {
			ib := fmt.Sprintf("%02x", imm)
			cases = append(cases, execCase{
				name: fmt.Sprintf("pattern %d imm %d", i, imm),
				code: []string{
					"0f6f07",      // movq mm0, [rdi]
					"0f6f4f08",    // movq mm1, [rdi+8]
					"0fc5c1" + ib, // pextrw eax, mm1, imm   (before the sum: mm1 is intact)
					"0fc5d0" + ib, // pextrw edx, mm0, imm
					"0ff6c1",      // psadbw mm0, mm1
					"0f7f4710",    // movq [rdi+0x10], mm0
					"0f6f17",      // movq mm2, [rdi]
					"0ff65708",    // psadbw mm2, [rdi+8]
					"0f7f5718",    // movq [rdi+0x18], mm2
					"0fc5ca" + ib, // pextrw ecx, mm2, imm   (bits 63:16 of the sum are zero)
					"0f77",        // emms
				},
				regs: map[x86asm.Reg]uint64{x86asm.RDI: execMemBase + 0x100, x86asm.RAX: ^uint64(0),
					x86asm.RCX: ^uint64(0), x86asm.RDX: ^uint64(0)},
				mem:     map[int][]byte{0x100: le64(p[0]), 0x108: le64(p[1]), 0x110: le64(^uint64(0)), 0x118: le64(^uint64(0))},
				noFlags: true,
			})
		}
	}
	runExecCases(t, cases)
}

// The MMX forms lower without an unsupported stub, and under x87=f80 their MMX accesses are moved to
// the significand of the aliased x87 register (x87AliasMmx), like every other MMX lowering.
func TestLiftMmxPsadbwPextrwSupported(t *testing.T) {
	// the MMX registers each form reads (all others must not appear)
	uses := map[string][]int{
		"0ff6c1":   {0, 1}, // psadbw mm0, mm1
		"0ff64708": {0},    // psadbw mm0, [rdi+8]
		"0fc5c102": {1},    // pextrw eax, mm1, 2
	}
	for _, mode := range []string{"", "f80"} {
		for _, hexb := range []string{"0ff6c1", "0ff64708", "0fc5c102"} {
			used := map[int]bool{}
			for _, i := range uses[hexb] {
				used[i] = true
			}
			l := NewArm64Lifter(nil)
			if mode != "" {
				if err := l.SetX87Mode(mode); err != nil {
					t.Fatalf("SetX87Mode(%s): %v", mode, err)
				}
			}
			b := mustHex(t, hexb)
			x, err := x86asm.Decode(b, 64)
			if err != nil {
				t.Fatalf("%s: decode: %v", hexb, err)
			}
			fn := &disasm.Function{EntryAddr: 0x1000, EndAddr: 0x1100,
				Blocks: map[uint64]*disasm.BasicBlock{0x1000: {StartAddr: 0x1000}}, BlockOrder: []uint64{0x1000}}
			lines, err := l.LiftInstructionToBuf(disasm.Instruction{Address: 0x1000, Inst: x}, 0x1000+uint64(x.Len), fn, nil)
			if err != nil {
				t.Fatalf("%s (%s): lift: %v", hexb, x, err)
			}
			text := strings.Join(lines, "\n")
			if strings.Contains(text, "_recomp_unsupported") {
				t.Errorf("%s (%s, x87=%q): still an unsupported stub:\n%s", hexb, x, mode, text)
			}
			// every MMX slot, not only mm0's (the PEXTRW case reads mm1): x87=f80 never touches the MMX file and uses
			// the significand of the aliased x87 register (x87CtxFpu80 + 16*idx) instead; the plain model uses
			// exactly the MMX slots of the registers the form reads
			for i := 0; i < 8; i++ {
				mmxAt := fmt.Sprintf("[x5, #%d]", mmxOffset(i))
				f80At := fmt.Sprintf("[x5, #%d]", x87CtxFpu80+16*i)
				want, at := used[i], mmxAt
				if mode == "f80" {
					if strings.Contains(text, mmxAt) {
						t.Errorf("%s (%s): x87=f80 lowering still reads the MMX slot %s:\n%s", hexb, x, mmxAt, text)
					}
					at = f80At
				}
				if strings.Contains(text, at) != want {
					t.Errorf("%s (%s, x87=%q): slot of mm%d %s used=%v, want %v:\n%s", hexb, x, mode, i, at,
						!want, want, text)
				}
			}
		}
	}
}
