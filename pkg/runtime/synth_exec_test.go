// SPDX-License-Identifier: GPL-2.0-or-later

package recompruntime

import (
	"encoding/binary"
	"encoding/hex"
	"fmt"
)

// synthELF and synthSELF are the synthetic executables of nativeps5 tests/test_buildid.py (elf, self_of), byte for byte, so
// the canonical ID vectors asserted here are the ones buildid.py computes.
func synthELF(seed int) ([]byte, [][8]uint64) {
	text := make([]byte, 0x3000)
	for i := range text {
		text[i] = byte((i*7 + seed) & 0xFF)
	}
	data := make([]byte, 0x1800)
	for i := range data {
		data[i] = byte((i*13 + seed*3) & 0xFF)
	}
	note := []byte(fmt.Sprintf("VERSION-BLOB-%d", seed))
	const phoff, phnum, tOff, dOff = 0x40, 4, 0x1000, 0x4000
	nOff := dOff + len(data) + 0x10
	phs := [][8]uint64{{1, 5, tOff, 0, 0, uint64(len(text)), uint64(len(text)), 0x1000},
		{1, 6, dOff, 0x8000, 0x8000, uint64(len(data)), uint64(len(data)) + 0x400, 0x1000},
		{0x6474e552, 4, dOff, 0x8000, 0x8000, 0x800, 0x800, 1},
		{0x6fffff01, 0, uint64(nOff), 0, 0, uint64(len(note)), uint64(len(note)), 1}}
	out := make([]byte, nOff+len(note))
	le := binary.LittleEndian
	copy(out, []byte("\x7fELF\x02\x01\x01\x09\x02"))
	le.PutUint16(out[16:], 0xfe10)
	le.PutUint16(out[18:], 0x3e)
	le.PutUint32(out[20:], 1)
	le.PutUint64(out[24:], 0x70)
	le.PutUint64(out[32:], phoff)
	le.PutUint64(out[40:], 0x9000)
	le.PutUint16(out[52:], 64)
	le.PutUint16(out[54:], 56)
	le.PutUint16(out[56:], phnum)
	le.PutUint16(out[58:], 64)
	le.PutUint16(out[60:], 7)
	le.PutUint16(out[62:], 6)
	for i, p := range phs {
		o := phoff + i*56
		le.PutUint32(out[o:], uint32(p[0]))
		le.PutUint32(out[o+4:], uint32(p[1]))
		for k := 2; k < 8; k++ {
			le.PutUint64(out[o+8+(k-2)*8:], p[k])
		}
	}
	copy(out[tOff:], text)
	copy(out[dOff:], data)
	copy(out[nOff:], note)
	return out, phs
}

func synthSELF(elf []byte, phs [][8]uint64, magic string, sig, digest byte, tail []byte) []byte {
	var loads []int
	for i, p := range phs {
		if p[0] == 1 {
			loads = append(loads, i)
		}
	}
	n := 2 * len(loads)
	eoff := (0x20 + n*0x20 + 0xF) &^ 0xF
	hdrEnd := eoff + 64 + len(phs)*56
	blob := make([]byte, hdrEnd)
	le := binary.LittleEndian
	m, _ := hex.DecodeString(magic)
	copy(blob, m)
	blob[5], blob[6], blob[7] = 1, 1, 0x12
	// "<4sBBBBIHHQHH": magic, 0, 1, 1, 0x12, u32 0x101, u16 0x560, u16 eoff, u64 0, u16 n, u16 0x22
	le.PutUint32(blob[8:], 0x101)
	le.PutUint16(blob[12:], 0x560)
	le.PutUint16(blob[14:], uint16(eoff))
	le.PutUint16(blob[24:], uint16(n))
	le.PutUint16(blob[26:], 0x22)
	copy(blob[eoff:], elf[:64])
	copy(blob[eoff+64:], elf[64:64+len(phs)*56])
	type ent struct{ props, off, fs, ms uint64 }
	var table []ent
	for _, i := range loads {
		d := bytesRepeat(digest, 32)
		table = append(table, ent{uint64((i*2+1)<<20 | 0x4), uint64(len(blob)), uint64(len(d)), uint64(len(d))})
		blob = append(blob, d...)
		seg := elf[phs[i][2] : phs[i][2]+phs[i][5]]
		table = append(table, ent{uint64(i<<20 | 1<<11 | 0x4), uint64(len(blob)), uint64(len(seg)), uint64(len(seg))})
		blob = append(blob, seg...)
	}
	v := phs[3]
	blob = append(blob, elf[v[2]:v[2]+v[5]]...)
	blob = append(blob, bytesRepeat(sig, 64)...)
	blob = append(blob, tail...)
	for k, e := range table {
		o := 0x20 + k*0x20
		le.PutUint64(blob[o:], e.props)
		le.PutUint64(blob[o+8:], e.off)
		le.PutUint64(blob[o+16:], e.fs)
		le.PutUint64(blob[o+24:], e.ms)
	}
	return blob
}

func bytesRepeat(b byte, n int) []byte {
	out := make([]byte, n)
	for i := range out {
		out[i] = b
	}
	return out
}
