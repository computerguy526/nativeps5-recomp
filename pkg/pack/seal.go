// SPDX-License-Identifier: GPL-2.0-or-later

package pack

import (
	"crypto/sha256"
	"encoding/binary"
	"encoding/hex"
	"fmt"
	"io"
	"os"
	"path/filepath"
	"sort"
	"strings"

	"ps4-recomp/pkg/elfloader"
)

// The app seal: Contents/Resources/nps5-seal.txt, written by assemble after the nested code is signed and before the bundle
// signature. It names the eboot the code was translated from and every file of the bundle (size + SHA-256), and the game
// files the app depends on (param and modules in full, the largest data files sampled), so the start guard
// (pkg/runtime/core/nps5_buildguard.c) and `nps5 verify-app` (nativeps5 scripts/nps5lib/appseal.py, which documents the
// format and can re-seal an app after a build script edited it) can tell a partial or corrupted copy and a game of another
// build at a stat per file. Hashes and sizes only: no game bytes.
//
//	nps5-seal 1
//	title <ID>
//	eboot <sha256> <size>
//	canon <hex>                      the canonical build ID (nativeps5 scripts/nps5lib/buildid.py nps5canon/1): equal for the
//	                                 SELF, fake-signed SELF and unwrapped ELF of one build, so another dump form passes
//	app <sha256> <size> <path below Contents>
//	game full|sample <sha256> <size> <path below the game folder>

const (
	sealName       = "nps5-seal.txt"
	sealSample     = 65536
	sealDataFiles  = 4
	sealSampleMin  = 1 << 20
	sealSampleTag  = "nps5sample/1\n"
	sealFormatLine = "nps5-seal 1"
)

func fileSHA256(path string) (string, error) {
	f, err := os.Open(path)
	if err != nil {
		return "", err
	}
	defer f.Close()
	h := sha256.New()
	if _, err := io.Copy(h, f); err != nil {
		return "", err
	}
	return hex.EncodeToString(h.Sum(nil)), nil
}

// sampleOffsets: the whole file up to three pieces, else the first, the middle (4 KiB aligned) and the last sealSample bytes.
func sampleOffsets(size int64) [][2]int64 {
	if size <= 3*sealSample {
		return [][2]int64{{0, size}}
	}
	return [][2]int64{{0, sealSample}, {((size - sealSample) / 2) &^ 4095, sealSample}, {size - sealSample, sealSample}}
}

func sampleSHA256(path string) (string, error) {
	f, err := os.Open(path)
	if err != nil {
		return "", err
	}
	defer f.Close()
	st, err := f.Stat()
	if err != nil {
		return "", err
	}
	h := sha256.New()
	h.Write([]byte(sealSampleTag))
	for _, o := range sampleOffsets(st.Size()) {
		b := make([]byte, o[1])
		if _, err := f.ReadAt(b, o[0]); err != nil && !(err == io.EOF && o[1] == 0) {
			return "", fmt.Errorf("%s: %w", path, err)
		}
		h.Write(b)
	}
	return hex.EncodeToString(h.Sum(nil)), nil
}

// sealAppFiles: paths below Contents the seal covers (sorted): every regular file except _CodeSignature/, the seal and the
// CFBundleExecutable (the bundle signature rewrites it).
func sealAppFiles(contents, exe string) ([]string, error) {
	skip := map[string]bool{filepath.Join("Resources", sealName): true, filepath.Join("MacOS", exe): true}
	var out []string
	err := filepath.Walk(contents, func(p string, fi os.FileInfo, err error) error {
		if err != nil {
			return err
		}
		if fi.IsDir() && (fi.Name() == "_CodeSignature" || fi.Name() == "fakelib") {
			return filepath.SkipDir
		}
		if !fi.Mode().IsRegular() || strings.HasPrefix(fi.Name(), "._") {
			return nil
		}
		rel, _ := filepath.Rel(contents, p)
		if !skip[rel] {
			out = append(out, rel)
		}
		return nil
	})
	sort.Strings(out)
	return out, err
}

type sealGameFile struct{ kind, rel string }

// sealGameFiles: sce_sys/param.json|param.sfo and sce_module/* in full, the sealDataFiles largest other data files sampled.
func sealGameFiles(app0 string) ([]sealGameFile, error) {
	var full []string
	type data struct {
		size int64
		rel  string
	}
	var ds []data
	err := filepath.Walk(app0, func(p string, fi os.FileInfo, err error) error {
		if err != nil {
			return nil // an unreadable corner of a dump is not the app's business
		}
		if fi.IsDir() && p != app0 && (fi.Name() == "fakelib" || fi.Name() == "_CodeSignature" || strings.HasSuffix(fi.Name(), ".nps5seg")) {
			return filepath.SkipDir
		}
		if fi.IsDir() || strings.HasPrefix(fi.Name(), "._") {
			return nil
		}
		st, err := os.Stat(p) // follow links (overlay views)
		if err != nil || !st.Mode().IsRegular() {
			return nil
		}
		rel, _ := filepath.Rel(app0, p)
		top := strings.SplitN(rel, string(filepath.Separator), 2)[0]
		switch {
		case rel == "eboot.bin":
		case rel == filepath.Join("sce_sys", "param.json") || rel == filepath.Join("sce_sys", "param.sfo") || top == "sce_module":
			full = append(full, rel)
		case top != "sce_sys" && st.Size() >= sealSampleMin:
			ds = append(ds, data{st.Size(), rel})
		}
		return nil
	})
	sort.Strings(full)
	sort.Slice(ds, func(i, j int) bool {
		if ds[i].size != ds[j].size {
			return ds[i].size > ds[j].size
		}
		return ds[i].rel < ds[j].rel
	})
	if len(ds) > sealDataFiles {
		ds = ds[:sealDataFiles]
	}
	var samp []string
	for _, d := range ds {
		samp = append(samp, d.rel)
	}
	sort.Strings(samp)
	var out []sealGameFile
	for _, r := range full {
		out = append(out, sealGameFile{"full", r})
	}
	for _, r := range samp {
		out = append(out, sealGameFile{"sample", r})
	}
	return out, err
}

// canonicalID is nps5canon/1 of an eboot (buildid.py): sha256("nps5canon/1\n" + u16 e_type + u16 e_machine + u64 e_entry +
// u16 phnum + every program header as stored (type, flags, offset, vaddr, paddr, filesz, memsz, align) + the filesz bytes of
// every PT_LOAD / PT_SCE_DYNLIBDATA / PT_SCE_RELRO header with filesz > 0, in table order). A SELF is first unwrapped the way
// the translator does (elfloader.ExtractELFFromSELF), which keeps its program headers and segment bytes.
func canonicalID(data []byte) (string, error) {
	elf, err := elfloader.ExtractELFFromSELF(data)
	if err != nil {
		return "", err
	}
	if len(elf) < 64 || string(elf[:4]) != "\x7fELF" || elf[4] != 2 {
		return "", fmt.Errorf("no 64-bit ELF")
	}
	le := binary.LittleEndian
	eType, eMachine, eEntry, phoff := le.Uint16(elf[16:]), le.Uint16(elf[18:]), le.Uint64(elf[24:]), le.Uint64(elf[32:])
	phes, phnum := uint64(le.Uint16(elf[54:])), uint64(le.Uint16(elf[56:]))
	n := uint64(len(elf))
	if phnum == 0 || phes < 56 || phoff > n || phes*phnum > n-phoff { // no uint64 wrap-around on crafted headers
		return "", fmt.Errorf("bad program header table")
	}
	h := sha256.New()
	h.Write([]byte("nps5canon/1\n"))
	var hdr [14]byte
	le.PutUint16(hdr[0:], eType)
	le.PutUint16(hdr[2:], eMachine)
	le.PutUint64(hdr[4:], eEntry)
	le.PutUint16(hdr[12:], uint16(phnum))
	h.Write(hdr[:])
	for i := uint64(0); i < phnum; i++ {
		h.Write(elf[phoff+i*phes : phoff+i*phes+56])
	}
	for i := uint64(0); i < phnum; i++ {
		p := elf[phoff+i*phes:]
		typ, off, filesz := le.Uint32(p[0:]), le.Uint64(p[8:]), le.Uint64(p[32:])
		if (typ == 1 || typ == 0x61000000 || typ == 0x61000010) && filesz > 0 {
			if off > n || filesz > n-off {
				return "", fmt.Errorf("segment %d beyond the end", i)
			}
			h.Write(elf[off : off+filesz])
		}
	}
	return hex.EncodeToString(h.Sum(nil)), nil
}

// makeSeal is the seal text of a bundle's Contents, its eboot and (when app0 is not "") the game folder.
func makeSeal(contents, exe, titleID, eboot, app0 string) (string, error) {
	esha, err := fileSHA256(eboot)
	if err != nil {
		return "", err
	}
	est, err := os.Stat(eboot)
	if err != nil {
		return "", err
	}
	lines := []string{sealFormatLine, "title " + titleID, fmt.Sprintf("eboot %s %d", esha, est.Size())}
	if data, err := os.ReadFile(eboot); err == nil {
		if c, err := canonicalID(data); err == nil { // no canonical ID (compressed SELF): whole-file identity only
			lines = append(lines, "canon "+c)
		}
	}
	files, err := sealAppFiles(contents, exe)
	if err != nil {
		return "", err
	}
	for _, rel := range files {
		p := filepath.Join(contents, rel)
		s, err := fileSHA256(p)
		if err != nil {
			return "", err
		}
		st, _ := os.Stat(p)
		lines = append(lines, fmt.Sprintf("app %s %d %s", s, st.Size(), rel))
	}
	if app0 != "" {
		gf, err := sealGameFiles(app0)
		if err != nil {
			return "", err
		}
		for _, g := range gf {
			p := filepath.Join(app0, g.rel)
			var s string
			if g.kind == "full" {
				s, err = fileSHA256(p)
			} else {
				s, err = sampleSHA256(p)
			}
			if err != nil {
				return "", err
			}
			st, _ := os.Stat(p)
			lines = append(lines, fmt.Sprintf("game %s %s %d %s", g.kind, s, st.Size(), g.rel))
		}
	}
	return strings.Join(lines, "\n") + "\n", nil
}

// writeSeal writes Contents/Resources/nps5-seal.txt. NPS5_BUILD_SEAL=0 leaves it out (the start guard then checks the game
// build only).
func writeSeal(contents, exe string, t *Title) error {
	if os.Getenv("NPS5_BUILD_SEAL") == "0" || t.Eboot == "" {
		return nil
	}
	text, err := makeSeal(contents, exe, t.ID, t.Eboot, t.Dump)
	if err != nil {
		return fmt.Errorf("app seal: %w", err)
	}
	return os.WriteFile(filepath.Join(contents, "Resources", sealName), []byte(text), 0o644)
}
