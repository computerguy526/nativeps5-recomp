// SPDX-License-Identifier: GPL-2.0-or-later

package recompruntime

import (
	"crypto/sha256"
	"encoding/hex"
	"fmt"
	"os"
	"os/exec"
	"path/filepath"
	"runtime"
	"strings"
	"testing"
	"time"
)

// The start guard (core/nps5_buildguard.c) on synthetic games and apps: identity (the game's eboot is the one the binary was
// translated from), the seal (app files + game files) and the per-user verify cache. Each case has its negative control.

func bgBuild(t *testing.T) string {
	t.Helper()
	if runtime.GOOS != "darwin" {
		t.Skip("macOS runtime")
	}
	clang, err := exec.LookPath("clang")
	if err != nil {
		t.Skip("clang is required")
	}
	bin := filepath.Join(t.TempDir(), "bg_driver")
	if out, err := exec.Command(clang, "-O1", "-Wall", "-Werror", "-Icore", "../../tests/buildguard_test/driver.c", "core/nps5_buildguard.c", "-o", bin).CombinedOutput(); err != nil {
		t.Fatalf("build: %v\n%s", err, out)
	}
	return bin
}

func shaHex(b []byte) string { s := sha256.Sum256(b); return hex.EncodeToString(s[:]) }

// sampled hash as appseal.py / seal.go define it (independent re-implementation for the test)
func sampleHex(b []byte) string {
	const s = 65536
	h := sha256.New()
	h.Write([]byte("nps5sample/1\n"))
	n := int64(len(b))
	if n <= 3*s {
		h.Write(b)
	} else {
		mid := ((n - s) / 2) &^ 4095
		h.Write(b[:s])
		h.Write(b[mid : mid+s])
		h.Write(b[n-s:])
	}
	return hex.EncodeToString(h.Sum(nil))
}

type bgFix struct {
	dir, app0, contents, seal, cache, built string
	eboot, title, image, param, data        []byte
}

func writeF(t *testing.T, p string, b []byte) {
	t.Helper()
	if err := os.MkdirAll(filepath.Dir(p), 0o755); err != nil {
		t.Fatal(err)
	}
	if err := os.WriteFile(p, b, 0o644); err != nil {
		t.Fatal(err)
	}
}

func pattern(n, seed int) []byte {
	b := make([]byte, n)
	for i := range b {
		b[i] = byte((i*7 + seed) % 251)
	}
	return b
}

func newBgFix(t *testing.T) *bgFix {
	d, _ := filepath.EvalSymlinks(t.TempDir())
	f := &bgFix{dir: d, app0: filepath.Join(d, "game"), contents: filepath.Join(d, "X.app", "Contents"), cache: filepath.Join(d, "cache", "verify-cache.txt")}
	f.eboot, f.title, f.image, f.param, f.data = pattern(5000, 1), pattern(9000, 2), pattern(20000, 3), pattern(300, 4), pattern(2<<20, 5)
	f.built = shaHex(f.eboot)
	writeF(t, filepath.Join(f.app0, "eboot.bin"), f.eboot)
	writeF(t, filepath.Join(f.app0, "sce_sys", "param.json"), f.param)
	writeF(t, filepath.Join(f.app0, "data", "big.sdf"), f.data)
	writeF(t, filepath.Join(f.contents, "MacOS", "nps5-title"), f.title)
	writeF(t, filepath.Join(f.contents, "Resources", "guest_image.bin"), f.image)
	seal := fmt.Sprintf("nps5-seal 1\ntitle PPSA00001\neboot %s %d\napp %s %d MacOS/nps5-title\napp %s %d Resources/guest_image.bin\n"+
		"game full %s %d sce_sys/param.json\ngame sample %s %d data/big.sdf\n",
		f.built, len(f.eboot), shaHex(f.title), len(f.title), shaHex(f.image), len(f.image), shaHex(f.param), len(f.param), sampleHex(f.data), len(f.data))
	f.seal = filepath.Join(f.contents, "Resources", "nps5-seal.txt")
	writeF(t, f.seal, []byte(seal))
	return f
}

func bgCheck(t *testing.T, bin string, built, app0, seal, cache, mode string) (rc int, hashed int, msg string) {
	t.Helper()
	or := func(s string) string {
		if s == "" {
			return "-"
		}
		return s
	}
	out, err := exec.Command(bin, "check", or(built), or(app0), or(seal), or(cache), or(mode)).CombinedOutput()
	if err != nil {
		t.Fatalf("driver: %v %s", err, out)
	}
	var checked int
	line := strings.TrimSpace(string(out))
	i := strings.Index(line, " msg=")
	if _, err := fmt.Sscanf(line[:i], "rc=%d checked=%d hashed=%d", &rc, &checked, &hashed); err != nil {
		t.Fatalf("parse %q: %v", line, err)
	}
	return rc, hashed, line[i+5:]
}

func TestBuildGuardSampleDigestMatchesTheSealFormat(t *testing.T) {
	bin := bgBuild(t)
	d := t.TempDir()
	for _, n := range []int{0, 1000, 3 * 65536, 3*65536 + 1, 300000} {
		b := make([]byte, n)
		for i := range b {
			b[i] = byte(i % 251)
		}
		p := filepath.Join(d, fmt.Sprint(n))
		writeF(t, p, b)
		out, _ := exec.Command(bin, "digest", "s", p).Output()
		if strings.TrimSpace(string(out)) != sampleHex(b) {
			t.Fatalf("size %d: sample %s, want %s", n, out, sampleHex(b))
		}
		out, _ = exec.Command(bin, "digest", "f", p).Output()
		if strings.TrimSpace(string(out)) != shaHex(b) {
			t.Fatalf("size %d: full digest", n)
		}
	}
	// the fixed vectors appseal.py (tests/test_buildverify.py) and seal.go also assert
	b := make([]byte, 300000)
	for i := range b {
		b[i] = byte(i % 251)
	}
	if got := sampleHex(b); got != "032c110f4f675256465433feb384ec94f401638f25cdab5b2f29cc4edd53abd1" {
		t.Fatalf("sample vector %s", got)
	}
}

func TestBuildGuardMatchingBuildPasses(t *testing.T) {
	bin, f := bgBuild(t), newBgFix(t)
	if rc, _, msg := bgCheck(t, bin, f.built, f.app0, f.seal, f.cache, ""); rc != 0 {
		t.Fatalf("rc %d: %s", rc, msg)
	}
}

func TestBuildGuardOtherBuildIsRefused(t *testing.T) {
	bin, f := bgBuild(t), newBgFix(t)
	other := shaHex([]byte("another build"))
	rc, _, msg := bgCheck(t, bin, other, f.app0, "", f.cache, "")
	if rc != 78 || !strings.Contains(msg, "another build of the game") {
		t.Fatalf("rc %d: %s", rc, msg)
	}
	// porting word: a warning, not a refusal; any other word refuses
	if rc, _, _ := bgCheck(t, bin, other, f.app0, "", f.cache, "porting"); rc != 1 {
		t.Fatalf("porting: rc %d", rc)
	}
	if rc, _, _ := bgCheck(t, bin, other, f.app0, "", f.cache, "port"); rc != 78 {
		t.Fatalf("other word: rc %d", rc)
	}
	// an accept record from nps5 verify-app (another form of the same build) lets it pass
	cf, _ := os.OpenFile(f.cache, os.O_APPEND|os.O_WRONLY|os.O_CREATE, 0o644)
	fmt.Fprintf(cf, "accept %s %s canonical test\n", other, f.built)
	cf.Close()
	if rc, _, msg := bgCheck(t, bin, other, f.app0, "", f.cache, ""); rc != 0 {
		t.Fatalf("accepted: rc %d %s", rc, msg)
	}
	// the seal's eboot (the SELF whose unwrapped ELF was translated) is the game file too
	if rc, _, msg := bgCheck(t, bin, shaHex([]byte("unwrapped elf")), f.app0, f.seal, filepath.Join(f.dir, "c2"), ""); rc != 0 {
		t.Fatalf("seal eboot: rc %d %s", rc, msg)
	}
}

func TestBuildGuardMissingOrDeadEboot(t *testing.T) {
	bin, f := bgBuild(t), newBgFix(t)
	gone := filepath.Join(f.dir, "gone")
	_ = os.MkdirAll(gone, 0o755)
	_ = os.Symlink(filepath.Join(f.dir, "nowhere", "eboot.bin"), filepath.Join(gone, "eboot.bin"))
	if rc, _, msg := bgCheck(t, bin, f.built, gone, "", "", ""); rc != 78 || !strings.Contains(msg, "dead link") {
		t.Fatalf("dead link: rc %d %s", rc, msg)
	}
	if rc, _, msg := bgCheck(t, bin, f.built, t.TempDir(), "", "", ""); rc != 78 || !strings.Contains(msg, "missing") {
		t.Fatalf("missing: rc %d %s", rc, msg)
	}
	// control: no built ID (host test binaries) and no seal -> nothing to check
	if rc, _, _ := bgCheck(t, bin, "", gone, "", "", ""); rc != 0 {
		t.Fatal("no built ID must not refuse")
	}
}

func TestBuildGuardCorruptAppBlob(t *testing.T) {
	bin, f := bgBuild(t), newBgFix(t)
	b := append([]byte(nil), f.image...)
	b[777] ^= 1
	writeF(t, filepath.Join(f.contents, "Resources", "guest_image.bin"), b)
	if rc, _, msg := bgCheck(t, bin, f.built, f.app0, f.seal, f.cache, ""); rc != 78 || !strings.Contains(msg, "guest_image.bin is corrupted") {
		t.Fatalf("rc %d: %s", rc, msg)
	}
}

func TestBuildGuardTruncatedAndMissingAppFile(t *testing.T) {
	bin, f := bgBuild(t), newBgFix(t)
	writeF(t, filepath.Join(f.contents, "MacOS", "nps5-title"), f.title[:4096])
	if rc, _, msg := bgCheck(t, bin, f.built, f.app0, f.seal, f.cache, ""); rc != 78 || !strings.Contains(msg, "nps5-title has another size") {
		t.Fatalf("truncated: rc %d %s", rc, msg)
	}
	_ = os.Remove(filepath.Join(f.contents, "MacOS", "nps5-title"))
	if rc, _, msg := bgCheck(t, bin, f.built, f.app0, f.seal, f.cache, ""); rc != 78 || !strings.Contains(msg, "missing (partial copy?)") {
		t.Fatalf("missing: rc %d %s", rc, msg)
	}
}

func TestBuildGuardChangedGameFile(t *testing.T) {
	bin, f := bgBuild(t), newBgFix(t)
	// same size, one byte inside the middle sample changed
	b := append([]byte(nil), f.data...)
	b[len(b)/2+10] ^= 0xff
	writeF(t, filepath.Join(f.app0, "data", "big.sdf"), b)
	if rc, _, msg := bgCheck(t, bin, f.built, f.app0, f.seal, f.cache, ""); rc != 78 || !strings.Contains(msg, "big.sdf differs") {
		t.Fatalf("changed: rc %d %s", rc, msg)
	}
	// a sampled data file that is not a plain file here (a package's game folder) is not a refusal
	_ = os.Remove(filepath.Join(f.app0, "data", "big.sdf"))
	if rc, _, msg := bgCheck(t, bin, f.built, f.app0, f.seal, f.cache, ""); rc != 0 {
		t.Fatalf("absent sample: rc %d %s", rc, msg)
	}
	// but a missing full-hash file (param) is
	_ = os.Remove(filepath.Join(f.app0, "sce_sys", "param.json"))
	if rc, _, msg := bgCheck(t, bin, f.built, f.app0, f.seal, f.cache, ""); rc != 78 || !strings.Contains(msg, "param.json is missing") {
		t.Fatalf("param: rc %d %s", rc, msg)
	}
}

func TestBuildGuardCacheFastPath(t *testing.T) {
	bin, f := bgBuild(t), newBgFix(t)
	if rc, h, _ := bgCheck(t, bin, f.built, f.app0, f.seal, f.cache, ""); rc != 0 || h != 5 {
		t.Fatalf("first start: rc %d hashed %d (want 5: eboot, 2 app files, 2 game files)", rc, h)
	}
	if rc, h, _ := bgCheck(t, bin, f.built, f.app0, f.seal, f.cache, ""); rc != 0 || h != 0 {
		t.Fatalf("unchanged: rc %d hashed %d, want 0 (stat only)", rc, h)
	}
	// a file whose mtime changed is hashed again (and only it)
	later := time.Now().Add(2 * time.Second)
	_ = os.Chtimes(filepath.Join(f.contents, "Resources", "guest_image.bin"), later, later)
	if rc, h, _ := bgCheck(t, bin, f.built, f.app0, f.seal, f.cache, ""); rc != 0 || h != 1 {
		t.Fatalf("touched: rc %d hashed %d, want 1", rc, h)
	}
	// full mode trusts nothing cached
	if rc, h, _ := bgCheck(t, bin, f.built, f.app0, f.seal, f.cache, "full"); rc != 0 || h != 5 {
		t.Fatalf("full: rc %d hashed %d, want 5", rc, h)
	}
	// a file replaced by rename (tar, rsync, a copy tool's temp file) gets a new inode: hashed again even with the old mtime
	b := append([]byte(nil), f.image...)
	b[1] ^= 1
	p := filepath.Join(f.contents, "Resources", "guest_image.bin")
	st, _ := os.Stat(p)
	writeF(t, p+".tmp", b)
	_ = os.Chtimes(p+".tmp", st.ModTime(), st.ModTime())
	_ = os.Rename(p+".tmp", p)
	if rc, _, _ := bgCheck(t, bin, f.built, f.app0, f.seal, f.cache, ""); rc != 78 {
		t.Fatalf("replaced file (new inode) must be re-hashed: rc %d", rc)
	}
	// the known limit: an in-place rewrite of the same size with the mtime set back passes the cached check;
	// NPS5_VERIFY=full (and nps5 verify-app --full) catch it
	writeF(t, p, f.image)
	st, _ = os.Stat(p)
	if rc, _, _ := bgCheck(t, bin, f.built, f.app0, f.seal, f.cache, ""); rc != 0 {
		t.Fatalf("restored: rc %d", rc)
	}
	writeF(t, p, b)
	_ = os.Chtimes(p, st.ModTime(), st.ModTime())
	if rc, _, _ := bgCheck(t, bin, f.built, f.app0, f.seal, f.cache, "full"); rc != 78 {
		t.Fatalf("full mode must catch an in-place rewrite: rc %d", rc)
	}
}

func TestBuildGuardBadSealFormat(t *testing.T) {
	bin, f := bgBuild(t), newBgFix(t)
	writeF(t, f.seal, []byte("not a seal\n"))
	if rc, _, msg := bgCheck(t, bin, f.built, f.app0, f.seal, "", ""); rc != 78 || !strings.Contains(msg, "not readable") {
		t.Fatalf("rc %d %s", rc, msg)
	}
}

// nps5_buildguard_start: the environment path; a refusal exits 78 before the guest starts (STARTED never printed).
func TestBuildGuardStartExits78(t *testing.T) {
	bin, f := bgBuild(t), newBgFix(t)
	run := func(built string, extra ...string) (int, string) {
		c := exec.Command(bin, "start")
		c.Env = append(os.Environ(), append([]string{"T_BUILT=" + built, "PS4_APP_DIR=" + f.app0, "NPS5_APP0_DIR=", "NPS5_VERIFY_CACHE=" + f.cache, "NPS5_VERIFY=", "NPS5_STUB_NO_ALERT=1"}, extra...)...)
		out, err := c.CombinedOutput()
		code := 0
		if ee, ok := err.(*exec.ExitError); ok {
			code = ee.ExitCode()
		}
		return code, string(out)
	}
	if code, out := run(f.built); code != 0 || !strings.Contains(out, "STARTED") || !strings.Contains(out, "build guard: ok") {
		t.Fatalf("matching: %d %s", code, out)
	}
	if code, out := run(shaHex([]byte("x"))); code != 78 || strings.Contains(out, "STARTED") || !strings.Contains(out, "REFUSED") {
		t.Fatalf("other build: %d %s", code, out)
	}
	if code, out := run(shaHex([]byte("x")), "NPS5_VERIFY=porting"); code != 0 || !strings.Contains(out, "WARNING (NPS5_VERIFY=porting)") {
		t.Fatalf("porting: %d %s", code, out)
	}
}

const synthCanon = "928825166a84bf1c84c9d3a6efad17c620c047288ac19f4f37118d6210edf37f" // buildid.py of test_buildid.py elf(seed=1)

func TestBuildGuardCanonicalIDOfEveryForm(t *testing.T) {
	bin := bgBuild(t)
	d := t.TempDir()
	e, ph := synthELF(1)
	forms := map[string][]byte{"elf": e, "fself": synthSELF(e, ph, "5414f5ee", 0x99, 0x77, []byte("FAKE")), "self": synthSELF(e, ph, "4f153d1d", 0x11, 0x22, nil)}
	for name, b := range forms {
		p := filepath.Join(d, name)
		writeF(t, p, b)
		out, _ := exec.Command(bin, "canon", p).Output()
		if strings.TrimSpace(string(out)) != synthCanon {
			t.Fatalf("%s: canon %s", name, out)
		}
	}
	e2, _ := synthELF(2)
	writeF(t, filepath.Join(d, "other"), e2)
	if out, _ := exec.Command(bin, "canon", filepath.Join(d, "other")).Output(); strings.TrimSpace(string(out)) == synthCanon {
		t.Fatal("another build: same canon")
	}
	// compressed segment: no canonical ID
	s := synthSELF(e, ph, "5414f5ee", 0x99, 0x77, nil)
	s[0x20+0x20] |= 1 << 3 // the first data entry's props: compressed
	writeF(t, filepath.Join(d, "comp"), s)
	if out, _ := exec.Command(bin, "canon", filepath.Join(d, "comp")).Output(); strings.TrimSpace(string(out)) != "none" {
		t.Fatalf("compressed SELF: %s", out)
	}
	writeF(t, filepath.Join(d, "junk"), bytesRepeat('x', 200))
	if out, _ := exec.Command(bin, "canon", filepath.Join(d, "junk")).Output(); strings.TrimSpace(string(out)) != "none" {
		t.Fatalf("junk: %s", out)
	}
}

// The game holds another dump form of the seal's build (the app built from the package's SELF, the player's folder holds
// the fake-signed SELF or the unwrapped ELF): the canonical build ID in the seal lets it start; another build still refuses.
func TestBuildGuardAnotherFormOfTheSealsBuildStarts(t *testing.T) {
	bin, f := bgBuild(t), newBgFix(t)
	e, ph := synthELF(1)
	retail := synthSELF(e, ph, "4f153d1d", 0x11, 0x22, nil)
	built := shaHex(retail)
	writeF(t, filepath.Join(f.app0, "eboot.bin"), synthSELF(e, ph, "5414f5ee", 0x99, 0x77, []byte("FAKE")))
	seal := fmt.Sprintf("nps5-seal 1\ntitle PPSA00001\neboot %s %d\ncanon %s\n", built, len(retail), synthCanon)
	writeF(t, f.seal, []byte(seal))
	if rc, _, msg := bgCheck(t, bin, built, f.app0, f.seal, f.cache, ""); rc != 0 {
		t.Fatalf("other form: rc %d %s", rc, msg)
	}
	writeF(t, filepath.Join(f.app0, "eboot.bin"), e) // the unwrapped ELF
	if rc, _, msg := bgCheck(t, bin, built, f.app0, f.seal, f.cache, ""); rc != 0 {
		t.Fatalf("unwrapped: rc %d %s", rc, msg)
	}
	e2, ph2 := synthELF(2)
	writeF(t, filepath.Join(f.app0, "eboot.bin"), synthSELF(e2, ph2, "5414f5ee", 0x99, 0x77, nil))
	if rc, _, msg := bgCheck(t, bin, built, f.app0, f.seal, f.cache, ""); rc != 78 || !strings.Contains(msg, "another build") {
		t.Fatalf("another build: rc %d %s", rc, msg)
	}
	// without a canon line in the seal the other form is refused (whole-file identity only)
	writeF(t, filepath.Join(f.app0, "eboot.bin"), e)
	writeF(t, f.seal, []byte(fmt.Sprintf("nps5-seal 1\ntitle PPSA00001\neboot %s %d\n", built, len(retail))))
	if rc, _, _ := bgCheck(t, bin, built, f.app0, f.seal, filepath.Join(f.dir, "c3"), ""); rc != 78 {
		t.Fatalf("no canon line: rc %d", rc)
	}
}
