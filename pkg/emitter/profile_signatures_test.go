// SPDX-License-Identifier: GPL-2.0-or-later

package emitter

import (
	"encoding/json"
	"os"
	"path/filepath"
	"regexp"
	"testing"
)

// Every game-specific change the translator makes carries a signature of the bytes it was written for, so a build of the
// game other than the one a profile was made for is refused at translation and reported by `nps5 verify-app` (nativeps5
// scripts/nps5lib/verifyapp.py) for an app that is pointed at another build: patch sites name their function's address,
// size and SHA-256 and the instruction bytes; replaced functions carry a SHA-256 or a vtable check. Hashes, not code.
var sha256RE = regexp.MustCompile(`^[0-9a-f]{64}$`)

func TestEveryProfileChangeIsSigned(t *testing.T) {
	root := filepath.Join("..", "..", "profiles")
	pats, _ := filepath.Glob(filepath.Join(root, "patches", "*.json"))
	reps, _ := filepath.Glob(filepath.Join(root, "funcrepl", "*.json"))
	if len(pats) == 0 || len(reps) == 0 {
		t.Fatal("no profiles found")
	}
	for _, p := range pats {
		pp, err := LoadPatchProfile(p)
		if err != nil {
			t.Fatal(err)
		}
		for _, b := range pp.Builds {
			for _, pt := range b.Patches {
				for _, s := range pt.Sites {
					if s.Func == "" || s.FuncSize == 0 || !sha256RE.MatchString(s.FuncSHA256) || s.Bytes == "" {
						t.Errorf("%s %s %s site %s: unsigned (func/func_size/func_sha256/bytes)", filepath.Base(p), b.Version, pt.Key, s.Addr)
					}
				}
			}
		}
	}
	for _, p := range reps {
		var f struct {
			Funcs []struct {
				Addr   string `json:"addr"`
				SHA256 string `json:"sha256"`
				Size   uint64 `json:"size"`
			} `json:"funcs"`
			VTableChecks []struct {
				Func string `json:"func"`
			} `json:"vtable_checks"`
		}
		b, err := os.ReadFile(p)
		if err != nil {
			t.Fatal(err)
		}
		if err := json.Unmarshal(b, &f); err != nil {
			t.Fatalf("%s: %v", p, err)
		}
		vt := map[string]bool{}
		for _, c := range f.VTableChecks {
			vt[c.Func] = true
		}
		for _, fn := range f.Funcs {
			if !(sha256RE.MatchString(fn.SHA256) && fn.Size > 0) && !vt[fn.Addr] {
				t.Errorf("%s function %s: neither sha256+size nor a vtable check", filepath.Base(p), fn.Addr)
			}
		}
	}
}
