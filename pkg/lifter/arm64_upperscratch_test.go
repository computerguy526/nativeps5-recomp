package lifter

import (
	"encoding/binary"
	"fmt"
	"math/rand"
	"strings"
	"testing"

	"golang.org/x/arch/x86/x86asm"
)

// Scratch registers against operand upper halves (fixUpperHalvesMode).
//
// The YMM upper halves live in v16-v31, which the lowerings also use as scratch. A scratch
// register that is the upper half of one of the instruction's operands has to move to another
// register; with vector lane liveness a scratch register on a live upper half of some other
// register may move to a dead one. When both were done in one pass in register order, the
// optional moves could take every free register before a collision in a high register was
// reached, and the collision stayed: "vpermd ymm7, ymm15, ymm6" (ten scratch registers) with
// the upper halves of ymm0-ymm5 live and those of ymm8-ymm13 dead copied the table's upper half
// into v31, the upper half of the index ymm15, and then read the index from it. Seen as
// damaged records of a 16-byte-per-record buffer builder (index constants in ymm15 and ymm11,
// two VPERMD per four records): dwords 4 and 5 of every other 256-bit store were wrong.

type upperOp struct {
	name string
	// code: dst, first source (vvvv), second source (rm).
	code func(d, s1, s2 int) string
	// ref: the 32 result bytes from the values of the two sources and of the destination.
	ref func(a, b, d []byte) []byte
}

func upperOps() []upperOp {
	perm := func(a, b, d []byte) []byte {
		out := make([]byte, 32)
		for i := 0; i < 8; i++ {
			put32(out, i, u32(b, int(u32(a, i)&7)))
		}
		return out
	}
	return []upperOp{
		{"vpermd", func(d, s1, s2 int) string { return vexRR(2, 0, 1, 1, 0x36, d, s1, s2) }, perm},
		{"vpermps", func(d, s1, s2 int) string { return vexRR(2, 0, 1, 1, 0x16, d, s1, s2) }, perm},
		{"vpsllvd", func(d, s1, s2 int) string { return vexRR(2, 0, 1, 1, 0x47, d, s1, s2) }, func(a, b, d []byte) []byte {
			out := make([]byte, 32)
			for i := 0; i < 8; i++ {
				if c := u32(b, i); c < 32 {
					put32(out, i, u32(a, i)<<c)
				}
			}
			return out
		}},
		{"vpsrlvq", func(d, s1, s2 int) string { return vexRR(2, 1, 1, 1, 0x45, d, s1, s2) }, func(a, b, d []byte) []byte {
			out := make([]byte, 32)
			for i := 0; i < 4; i++ {
				if c := u64(b, i); c < 64 {
					put64(out, i, u64(a, i)>>c)
				}
			}
			return out
		}},
		{"vpermq 0x1b", func(d, s1, s2 int) string { return vexRR(3, 1, 1, 1, 0x00, d, 0, s2, 0x1b) }, func(a, b, d []byte) []byte {
			out := make([]byte, 32)
			for i := 0; i < 4; i++ {
				put64(out, i, u64(b, 3-i))
			}
			return out
		}},
		{"vperm2i128 0x21", func(d, s1, s2 int) string { return vexRR(3, 0, 1, 1, 0x46, d, s1, s2, 0x21) }, func(a, b, d []byte) []byte {
			return append(append([]byte(nil), a[16:]...), b[:16]...)
		}},
		{"vinserti128 1", func(d, s1, s2 int) string { return vexRR(3, 0, 1, 1, 0x38, d, s1, s2, 1) }, func(a, b, d []byte) []byte {
			return append(append([]byte(nil), a[:16]...), b[:16]...)
		}},
		{"vpblendd 0xcc", func(d, s1, s2 int) string { return vexRR(3, 0, 1, 1, 0x02, d, s1, s2, 0xcc) }, func(a, b, d []byte) []byte {
			out := append([]byte(nil), a...)
			for _, i := range []int{2, 3, 6, 7} {
				put32(out, i, u32(b, i))
			}
			return out
		}},
		{"vpmulhuw", func(d, s1, s2 int) string { return vexRR(1, 0, 1, 1, 0xe4, d, s1, s2) }, func(a, b, d []byte) []byte {
			out := make([]byte, 32)
			for i := 0; i < 16; i++ {
				x := uint32(binary.LittleEndian.Uint16(a[2*i:])) * uint32(binary.LittleEndian.Uint16(b[2*i:]))
				binary.LittleEndian.PutUint16(out[2*i:], uint16(x>>16))
			}
			return out
		}},
		{"vpunpckhqdq", func(d, s1, s2 int) string { return vexRR(1, 0, 1, 1, 0x6d, d, s1, s2) }, func(a, b, d []byte) []byte {
			out := make([]byte, 32)
			for h := 0; h < 2; h++ {
				put64(out, 2*h, u64(a, 2*h+1))
				put64(out, 2*h+1, u64(b, 2*h+1))
			}
			return out
		}},
	}
}

const (
	upIn   = 0x100 // ymm<n> input at upIn + 32n
	upDst  = 0x400
	upKeep = 0x440 // ymm<n> read back at upKeep + 32n
)

// upperSeq builds: load ymm0-15, the instruction, store the destination and every register of
// keep (their upper halves are live after the instruction; everything else dies at the
// VZEROUPPER), and returns the expected window bytes.
func upperSeq(op upperOp, d, s1, s2 int, keep []int, in [16][]byte) ([]string, map[int][]byte) {
	var code []string
	for r := 0; r < 16; r++ {
		code = append(code, vexRM(1, 0, 1, 2, 0x6f, r, 0, uint32(32*r))) // vmovdqu ymm<r>, [rbx+32r]
	}
	code = append(code, op.code(d, s1, s2))
	code = append(code, vexRM(1, 0, 1, 2, 0x7f, d, 0, upDst-upIn)) // vmovdqu [rbx+..], ymm<d>
	res := op.ref(in[s1], in[s2], in[d])
	want := map[int][]byte{upDst: res}
	for _, r := range keep {
		code = append(code, vexRM(1, 0, 1, 2, 0x7f, r, 0, uint32(upKeep-upIn+32*r)))
		if r == d {
			want[upKeep+32*r] = res
		} else {
			want[upKeep+32*r] = in[r]
		}
	}
	code = append(code, "c5f877") // vzeroupper
	return code, want
}

func upperInputs(r *rand.Rand) (in [16][]byte, mem map[int][]byte) {
	mem = map[int][]byte{}
	for i := range in {
		in[i] = randBytes(r, 32)
		for k := 0; k < 8; k++ {
			if r.Intn(2) == 0 {
				put32(in[i], k, uint32(r.Intn(40))) // in-range shift counts and permute indexes
			}
		}
		for k := 0; k < 4; k++ {
			if r.Intn(4) == 0 {
				put64(in[i], k, uint64(r.Intn(70)))
			}
		}
		mem[upIn+32*i] = in[i]
	}
	return
}

// The shape of the failing site, as text: the lowering of the first VPERMD must not use v31 (the
// index's upper half) or v22 (the table's) as a scratch register, whatever is live around it.
func TestUpperScratchCollisionRenamedFirst(t *testing.T) {
	var in [16][]byte
	for i := range in {
		in[i] = make([]byte, 32)
	}
	op := upperOps()[0]
	code, _ := upperSeq(op, 7, 15, 6, []int{0, 1, 2, 3, 4, 5, 15, 6}, in)
	ls := liftVec(t, "abi", false, code...)
	low := ls[16]
	if !strings.Contains(strings.Join(low, "\n"), "tbl ") {
		t.Fatalf("instruction 16 is not the vpermd lowering:\n%s", strings.Join(low, "\n"))
	}
	for _, ln := range low {
		c := vlCode(ln)
		op, rest, _ := strings.Cut(c, " ")
		first, _, _ := strings.Cut(rest, ",")
		if op == "stp" || op == "str" || op == "ldp" || op == "ldr" {
			continue
		}
		for _, n := range []int{31, 22} {
			if vlRefs(first+" ", n) {
				t.Errorf("vpermd ymm7, ymm15, ymm6 writes v%d, an operand's upper half, as scratch: %s\n%s", n, c, strings.Join(low, "\n"))
			}
		}
	}
}

// Every listed instruction, for destination, first and second source among the registers whose
// upper halves the lowerings also use as scratch (ymm0-7: v16-v23, ymm14/15: v30/v31) and
// others, with five sets of live upper halves around it. The instruction's result and every
// live register are checked against the Intel semantics. vec "" is the control: the same
// sequences lifted without lane liveness (every upper half kept), which never had the fault.
func TestUpperScratchOperandSweep(t *testing.T) {
	r := rand.New(rand.NewSource(20261213))
	in, mem := upperInputs(r)
	keeps := [][]int{
		{0, 1, 2, 3, 4, 5},
		{8, 9, 10, 11, 12, 13},
		{0, 1, 2, 3, 4, 5, 6, 7, 14, 15},
		{},
		{0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15},
	}
	for _, vec := range []string{"abi", "strict", ""} {
		var cases []execCase
		var want []map[int][]byte
		for _, op := range upperOps() {
			for _, d := range []int{7, 10, 15} {
				for _, s1 := range []int{15, 14, 3} {
					for _, s2 := range []int{6, 15, 1} {
						for ki, keep := range keeps {
							code, w := upperSeq(op, d, s1, s2, keep, in)
							cases = append(cases, execCase{
								name: fmt.Sprintf("%s ymm%d, ymm%d, ymm%d keep %d vec %q", op.name, d, s1, s2, ki, vec),
								code: code, ymm: true, vec: vec, cfg: true, noFlags: true,
								regs: map[x86asm.Reg]uint64{x86asm.RBX: execMemBase + upIn}, mem: mem})
							want = append(want, w)
						}
					}
				}
			}
		}
		runExecExpect(t, cases, want)
	}
}

// A lowering may not name more vector registers than there are: every operand combination and
// live set of the sweep lifts without the "no free vector register" failure, also with all
// four operands of a blend in registers the lowering uses as scratch.
func TestUpperScratchNeverExhausted(t *testing.T) {
	var in [16][]byte
	for i := range in {
		in[i] = make([]byte, 32)
	}
	for _, op := range upperOps() {
		for d := 0; d < 16; d++ {
			for s1 := 0; s1 < 16; s1++ {
				for _, s2 := range []int{0, 5, 6, 7, 14, 15} {
					for _, keep := range [][]int{{}, {0, 1, 2, 3, 4, 5}, {8, 9, 10, 11, 12, 13}} {
						code, _ := upperSeq(op, d, s1, s2, keep, in)
						liftVec(t, "abi", false, code...)
					}
				}
			}
		}
	}
}
