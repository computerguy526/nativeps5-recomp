// SPDX-License-Identifier: GPL-2.0-or-later

package pack

import (
	"crypto/sha256"
	"encoding/binary"
	"encoding/hex"
	"os"
	"path/filepath"
	"strings"
	"testing"
)

func sealTree(t *testing.T, root string, files map[string][]byte) {
	t.Helper()
	for rel, b := range files {
		p := filepath.Join(root, rel)
		if err := os.MkdirAll(filepath.Dir(p), 0o755); err != nil {
			t.Fatal(err)
		}
		if err := os.WriteFile(p, b, 0o644); err != nil {
			t.Fatal(err)
		}
	}
}

func seq(n int) []byte {
	b := make([]byte, n)
	for i := range b {
		b[i] = byte(i % 251)
	}
	return b
}

// The fixed vectors scripts/nps5lib/appseal.py (nativeps5 tests/test_buildverify.py) and core/nps5_buildguard.c also assert.
func TestSealSampleVectors(t *testing.T) {
	d := t.TempDir()
	for n, want := range map[int]string{
		300000: "032c110f4f675256465433feb384ec94f401638f25cdab5b2f29cc4edd53abd1",
		1000:   "c63038d899dfeeb2e4553acdb7740789f4d9927fc8fd2a20bdde00d06a9ec714",
	} {
		p := filepath.Join(d, "f")
		_ = os.WriteFile(p, seq(n), 0o644)
		got, err := sampleSHA256(p)
		if err != nil || got != want {
			t.Fatalf("size %d: %s %v, want %s", n, got, err, want)
		}
	}
	// the whole-file vector is of the 1000-byte file (map order above is random: write it again)
	_ = os.WriteFile(filepath.Join(d, "f"), seq(1000), 0o644)
	if s, _ := fileSHA256(filepath.Join(d, "f")); s != "4e4c294b331f7a2099a379bec34b9f9fc03dc46ab465d998f4d683da53487e6d" {
		t.Fatalf("sha256 vector %s", s)
	}
}

func TestSealCoversTheBundleButNotItsSignature(t *testing.T) {
	d := t.TempDir()
	c := filepath.Join(d, "X.app", "Contents")
	sealTree(t, c, map[string][]byte{"MacOS/X": {1}, "MacOS/nps5-title": {2}, "Resources/guest_image.bin": {3}, "Resources/launch.env": {4},
		"_CodeSignature/CodeResources": {5}, "Resources/nps5-seal.txt": {6}, "Resources/._junk": {7}, "Frameworks/a.dylib": {8}, "Info.plist": {9}})
	got, err := sealAppFiles(c, "X")
	if err != nil {
		t.Fatal(err)
	}
	want := "Frameworks/a.dylib Info.plist MacOS/nps5-title Resources/guest_image.bin Resources/launch.env"
	if strings.Join(got, " ") != want {
		t.Fatalf("files %v, want %s", got, want)
	}
}

func TestSealGameFilesParamModulesAndLargestData(t *testing.T) {
	d := t.TempDir()
	sealTree(t, d, map[string][]byte{"eboot.bin": {1}, "sce_sys/param.json": {2}, "sce_sys/pic0.png": seq(2 << 20), "sce_module/libc.prx": {3},
		"a.sdf": seq(1 << 20), "b.sdf": seq(3 << 20), "c.sdf": seq(2 << 20), "d.sdf": seq(5 << 20), "e.sdf": seq(4 << 20), "small.bin": seq(1000),
		"fakelib/x.sprx": seq(9 << 20), "k9.psp.nps5seg/0": seq(9 << 20)})
	gf, err := sealGameFiles(d)
	if err != nil {
		t.Fatal(err)
	}
	var s []string
	for _, g := range gf {
		s = append(s, g.kind+":"+g.rel)
	}
	want := "full:sce_module/libc.prx full:sce_sys/param.json sample:b.sdf sample:c.sdf sample:d.sdf sample:e.sdf"
	if strings.Join(s, " ") != want {
		t.Fatalf("%v\nwant %s", s, want)
	}
}

func TestMakeSealFormat(t *testing.T) {
	d := t.TempDir()
	c := filepath.Join(d, "X.app", "Contents")
	game := filepath.Join(d, "game")
	sealTree(t, c, map[string][]byte{"MacOS/X": {1}, "MacOS/nps5-title": seq(100), "Resources/my file.bin": seq(10)})
	sealTree(t, game, map[string][]byte{"eboot.bin": seq(1000), "sce_sys/param.json": seq(5), "data/big.sdf": seq(300000 + (1 << 20))})
	text, err := makeSeal(c, "X", "PPSA00001", filepath.Join(game, "eboot.bin"), game)
	if err != nil {
		t.Fatal(err)
	}
	lines := strings.Split(strings.TrimSpace(text), "\n")
	if lines[0] != "nps5-seal 1" || lines[1] != "title PPSA00001" ||
		lines[2] != "eboot 4e4c294b331f7a2099a379bec34b9f9fc03dc46ab465d998f4d683da53487e6d 1000" {
		t.Fatalf("header %q", lines[:3])
	}
	if !strings.HasPrefix(lines[3], "app ") || !strings.HasSuffix(lines[3], " 100 MacOS/nps5-title") || !strings.HasSuffix(lines[4], " 10 Resources/my file.bin") {
		t.Fatalf("app lines %q", lines[3:5])
	}
	if !strings.HasPrefix(lines[5], "game full ") || !strings.HasSuffix(lines[5], "sce_sys/param.json") || !strings.HasPrefix(lines[6], "game sample ") {
		t.Fatalf("game lines %q", lines[5:])
	}
	// no game folder: no game lines; NPS5_BUILD_SEAL=0 writes none
	if text2, _ := makeSeal(c, "X", "PPSA00001", filepath.Join(game, "eboot.bin"), ""); strings.Contains(text2, "\ngame ") {
		t.Fatal("game lines without a game folder")
	}
	t.Setenv("NPS5_BUILD_SEAL", "0")
	if err := writeSeal(c, "X", &Title{ID: "PPSA00001", Eboot: filepath.Join(game, "eboot.bin"), Dump: game}); err != nil || fileExists(filepath.Join(c, "Resources", sealName)) {
		t.Fatalf("NPS5_BUILD_SEAL=0: %v", err)
	}
	t.Setenv("NPS5_BUILD_SEAL", "")
	if err := writeSeal(c, "X", &Title{ID: "PPSA00001", Eboot: filepath.Join(game, "eboot.bin"), Dump: game}); err != nil || !fileExists(filepath.Join(c, "Resources", sealName)) {
		t.Fatalf("writeSeal: %v", err)
	}
}

// The canonical build ID equals buildid.py's for the plain ELF, the fake-signed SELF and the retail SELF of one build
// (nativeps5 tests/test_buildid.py elf(seed=1) / self_of: the same bytes, the same vectors).
func TestSealCanonicalIDMatchesBuildID(t *testing.T) {
	e, ph := synthELF(1)
	forms := map[string][]byte{"e72f659c2c938af1": e, "5a4a6313e15ff7c2": synthSELF(e, ph, "5414f5ee", 0x99, 0x77, []byte("FAKE")),
		"f799efde4e424503": synthSELF(e, ph, "4f153d1d", 0x11, 0x22, nil)}
	for want16, b := range forms {
		s := sha256.Sum256(b)
		if hex.EncodeToString(s[:])[:16] != want16 {
			t.Fatalf("fixture bytes differ from test_buildid.py: %x", s[:8])
		}
		c, err := canonicalID(b)
		if err != nil || c != "928825166a84bf1c84c9d3a6efad17c620c047288ac19f4f37118d6210edf37f" {
			t.Fatalf("%s: canon %s %v", want16, c, err)
		}
	}
	e2, _ := synthELF(2)
	if c, _ := canonicalID(e2); c == "928825166a84bf1c84c9d3a6efad17c620c047288ac19f4f37118d6210edf37f" || c == "" {
		t.Fatal("another build must have another canonical ID")
	}
	if _, err := canonicalID([]byte("not an executable at all, long enough to pass the size check ........")); err == nil {
		t.Fatal("garbage must have no canonical ID")
	}
}

// rc-review 12-15: crafted header offsets that wrap a uint64 sum give "no canonical ID" (an error), never a panic.
func TestSealCanonicalIDWrapAround(t *testing.T) {
	le := binary.LittleEndian
	e, _ := synthELF(1)
	bad := append([]byte(nil), e...)
	le.PutUint64(bad[32:], ^uint64(0)-0x10) // phoff near 2^64
	if _, err := canonicalID(bad); err == nil {
		t.Fatal("wrapped phoff must have no canonical ID")
	}
	bad = append([]byte(nil), e...)
	ph := le.Uint64(bad[32:])
	le.PutUint32(bad[ph:], 1)                 // PT_LOAD
	le.PutUint64(bad[ph+8:], ^uint64(0)-0x10) // p_offset near 2^64
	le.PutUint64(bad[ph+32:], 0x100)          // p_filesz
	if _, err := canonicalID(bad); err == nil {
		t.Fatal("wrapped segment offset must have no canonical ID")
	}
}
