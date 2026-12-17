package lifter

import (
	"encoding/binary"
	"fmt"
	"math"
	"testing"

	"golang.org/x/arch/x86/x86asm"
)

// VCMPPS/PD/SS/SD with all 32 predicates and (V)PHSUBD against the Intel semantics (the fixes
// picked from upstream PS4Recomp ddc5412a: predicates 8-15 ran as 0-7, PHSUBD paired the wrong
// elements). Predicates 0-7 and PHADDD-style neighbours are the controls: they were right
// before and stay right.

// vexRR encodes a three-byte-VEX register form: map m (1 0F, 2 0F38, 3 0F3A), reg = ModRM.reg,
// vvvv = the VEX.vvvv register (0 when the form has none), rm = ModRM.rm.
func vexRR(m, w, l, pp int, opc byte, reg, vvvv, rm int, imm ...byte) string {
	b1 := byte(m) | byte(^reg>>3&1)<<7 | 1<<6 | byte(^rm>>3&1)<<5
	b2 := byte(w)<<7 | byte(^vvvv&0xf)<<3 | byte(l)<<2 | byte(pp)
	out := []byte{0xc4, b1, b2, opc, 0xc0 | byte(reg&7)<<3 | byte(rm&7)}
	return fmt.Sprintf("%x", append(out, imm...))
}

// vexRM is vexRR with the memory operand [rbx+disp32] in place of rm.
func vexRM(m, w, l, pp int, opc byte, reg, vvvv int, disp uint32) string {
	b1 := byte(m) | byte(^reg>>3&1)<<7 | 1<<6 | 1<<5
	b2 := byte(w)<<7 | byte(^vvvv&0xf)<<3 | byte(l)<<2 | byte(pp)
	out := []byte{0xc4, b1, b2, opc, 0x80 | byte(reg&7)<<3 | 3, 0, 0, 0, 0}
	binary.LittleEndian.PutUint32(out[5:], disp)
	return fmt.Sprintf("%x", out)
}

// cmpPred evaluates predicate imm (bit 4, signalling, does not change the result) for a ? b.
func cmpPred(imm int, a, b float64) bool {
	un := a != a || b != b
	lt, eq, gt := !un && a < b, !un && a == b, !un && a > b
	switch imm & 15 {
	case 0:
		return eq
	case 1:
		return lt
	case 2:
		return lt || eq
	case 3:
		return un
	case 4:
		return !eq
	case 5:
		return !lt
	case 6:
		return !(lt || eq)
	case 7:
		return !un
	case 8:
		return eq || un
	case 9:
		return lt || un
	case 10:
		return lt || eq || un
	case 11:
		return false
	case 12:
		return lt || gt
	case 13:
		return gt || eq
	case 14:
		return gt
	}
	return true
}

func TestVcmpAllPredicates(t *testing.T) {
	nan32, nan64 := math.Float32bits(float32(math.NaN())), math.Float64bits(math.NaN())
	in1, in2 := make([]byte, 32), make([]byte, 32)
	// ps lanes: less, equal, greater, a NaN, b NaN, both NaN, -0 against +0, equal
	fa := []float32{1, 2, 3, 0, 5, 0, float32(math.Copysign(0, -1)), -7}
	fb := []float32{2, 2, 1, 4, 0, 0, 0, -7}
	for i := range fa {
		put32(in1, i, math.Float32bits(fa[i]))
		put32(in2, i, math.Float32bits(fb[i]))
	}
	put32(in1, 3, nan32)
	put32(in2, 4, nan32)
	put32(in1, 5, nan32)
	put32(in2, 5, nan32)
	d1, d2 := make([]byte, 32), make([]byte, 32)
	da := []float64{1, 2, 3, 0}
	db := []float64{2, 2, 1, 4}
	for i := range da {
		put64(d1, i, math.Float64bits(da[i]))
		put64(d2, i, math.Float64bits(db[i]))
	}
	put64(d1, 3, nan64)
	init := make([]byte, 32)
	for i := range init {
		init[i] = byte(0xa0 + i)
	}
	var cases []execCase
	var want []map[int][]byte
	rb := uint64(execMemBase)
	add := func(name, op string, a, b, exp []byte) {
		cases = append(cases, execCase{name: name, ymm: true,
			code: []string{"c5fe6f0b", "c5fe6f5320", "c5fe6f4340", op, "c5fe7f4360"},
			regs: map[x86asm.Reg]uint64{x86asm.RBX: rb + avIn1}, mem: map[int][]byte{avIn1: a, avIn2: b, avInit: init}})
		want = append(want, map[int][]byte{avOut: exp})
	}
	f32 := func(b []byte, i int) float64 { return float64(math.Float32frombits(u32(b, i))) }
	f64 := func(b []byte, i int) float64 { return math.Float64frombits(u64(b, i)) }
	for imm := 0; imm < 32; imm++ {
		for _, l := range []int{0, 1} {
			exp := make([]byte, 32)
			for i := 0; i < 4+4*l; i++ {
				if cmpPred(imm, f32(in1, i), f32(in2, i)) {
					put32(exp, i, 0xffffffff)
				}
			}
			add(fmt.Sprintf("vcmpps l%d imm %#x", l, imm), vexRR(1, 0, l, 0, 0xc2, 0, 1, 2, byte(imm)), in1, in2, exp)
			exp = make([]byte, 32)
			for i := 0; i < 2+2*l; i++ {
				if cmpPred(imm, f64(d1, i), f64(d2, i)) {
					put64(exp, i, ^uint64(0))
				}
			}
			add(fmt.Sprintf("vcmppd l%d imm %#x", l, imm), vexRR(1, 0, l, 1, 0xc2, 0, 1, 2, byte(imm)), d1, d2, exp)
		}
		// Scalar forms, on each ps lane pair moved to lane 0 is not needed: lanes 0 (less), and the
		// NaN cases through swapped operands.
		for _, sw := range []bool{false, true} {
			a, b := in1, in2
			if sw {
				a, b = make([]byte, 32), make([]byte, 32)
				copy(a, in1)
				copy(b, in2)
				put32(a, 0, nan32) // unordered in the scalar lane
				put64(a, 0, uint64(nan32)<<32|uint64(nan32))
			}
			exp := make([]byte, 32)
			copy(exp[:16], a[:16])
			put32(exp, 0, 0)
			if cmpPred(imm, f32(a, 0), f32(b, 0)) {
				put32(exp, 0, 0xffffffff)
			}
			add(fmt.Sprintf("vcmpss imm %#x nan %v", imm, sw), vexRR(1, 0, 0, 2, 0xc2, 0, 1, 2, byte(imm)), a, b, exp)
			da, db := d1, d2
			if sw {
				da = make([]byte, 32)
				copy(da, d1)
				put64(da, 0, nan64)
			}
			exp = make([]byte, 32)
			copy(exp[:16], da[:16])
			put64(exp, 0, 0)
			if cmpPred(imm, f64(da, 0), f64(db, 0)) {
				put64(exp, 0, ^uint64(0))
			}
			add(fmt.Sprintf("vcmpsd imm %#x nan %v", imm, sw), vexRR(1, 0, 0, 3, 0xc2, 0, 1, 2, byte(imm)), da, db, exp)
		}
	}
	runExecExpect(t, cases, want)
}

func TestPhsubd(t *testing.T) {
	in1, in2, init := make([]byte, 32), make([]byte, 32), make([]byte, 32)
	for i := 0; i < 8; i++ {
		put32(in1, i, uint32(1000*(i+1)+7*i*i))
		put32(in2, i, uint32(0x80000000)+uint32(31*i*i*i+5))
		put32(init, i, uint32(0x11111111*(i+1)))
	}
	hsub := func(a, b []byte) []byte {
		out := make([]byte, 16)
		put32(out, 0, u32(a, 0)-u32(a, 1))
		put32(out, 1, u32(a, 2)-u32(a, 3))
		put32(out, 2, u32(b, 0)-u32(b, 1))
		put32(out, 3, u32(b, 2)-u32(b, 3))
		return out
	}
	hadd := func(a, b []byte) []byte {
		out := make([]byte, 16)
		put32(out, 0, u32(a, 0)+u32(a, 1))
		put32(out, 1, u32(a, 2)+u32(a, 3))
		put32(out, 2, u32(b, 0)+u32(b, 1))
		put32(out, 3, u32(b, 2)+u32(b, 3))
		return out
	}
	rb := uint64(execMemBase)
	mk := func(name, op string, exp []byte) (execCase, map[int][]byte) {
		return execCase{name: name, ymm: true,
			code: []string{"c5fe6f0b", "c5fe6f5320", "c5fe6f4340", op, "c5fe7f4360"},
			regs: map[x86asm.Reg]uint64{x86asm.RBX: rb + avIn1}, mem: map[int][]byte{avIn1: in1, avIn2: in2, avInit: init}}, map[int][]byte{avOut: exp}
	}
	var cases []execCase
	var want []map[int][]byte
	add := func(c execCase, w map[int][]byte) { cases, want = append(cases, c), append(want, w) }
	// vphsubd xmm0, xmm1, xmm2: the upper half is zeroed.
	add(mk("vphsubd xmm", vexRR(2, 0, 0, 1, 0x06, 0, 1, 2), append(hsub(in1, in2), make([]byte, 16)...)))
	// vphsubd xmm0, xmm0, xmm2 and xmm0, xmm1, xmm0: the destination is a source.
	add(mk("vphsubd xmm d=s1", vexRR(2, 0, 0, 1, 0x06, 0, 0, 2), append(hsub(init, in2), make([]byte, 16)...)))
	add(mk("vphsubd xmm d=s2", vexRR(2, 0, 0, 1, 0x06, 0, 1, 0), append(hsub(in1, init), make([]byte, 16)...)))
	// phsubd xmm0, xmm1 (legacy): the upper half is kept.
	add(mk("phsubd", "660f3806c1", append(hsub(init, in1), init[16:]...)))
	// Control: vphaddd was right before.
	add(mk("vphaddd xmm (control)", vexRR(2, 0, 0, 1, 0x02, 0, 1, 2), append(hadd(in1, in2), make([]byte, 16)...)))
	_ = binary.LittleEndian
	runExecExpect(t, cases, want)
}
