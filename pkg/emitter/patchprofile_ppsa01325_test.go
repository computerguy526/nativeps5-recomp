package emitter

import (
	"strconv"
	"strings"
	"testing"
)

// The PPSA01325 render_scale choice: every option well-formed (checkPatchOptions), the MetalFX
// options give the same scene sizes as their plain counterparts and turn on the Kyty input layout
// at the final colour pass, and render_sizes agrees with the {width, height} sites.
func TestPPSA01325RenderScaleMetalFxOptions(t *testing.T) {
	p, err := LoadPatchProfile("../../profiles/patches/PPSA01325.json")
	if err != nil {
		t.Fatal(err)
	}
	// render_scale + the opt-in cheats (off by default) cheat_jump, cheat_godmode
	if len(p.Builds) != 1 || len(p.Builds[0].Patches) != 3 || p.Builds[0].Patches[1].Key != "cheat_jump" || p.Builds[0].Patches[2].Key != "cheat_godmode" {
		t.Fatalf("builds/patches: %+v", p.Builds)
	}
	rs := &p.Builds[0].Patches[0]
	if rs.Key != "render_scale" {
		t.Fatalf("key %q", rs.Key)
	}
	if _, err := checkPatchOptions(rs); err != nil {
		t.Fatalf("checkPatchOptions: %v", err)
	}
	if len(rs.Options) > MaxPatchOptions {
		t.Fatalf("%d options > %d", len(rs.Options), MaxPatchOptions)
	}
	index := map[string]int{}
	for i, o := range rs.Options {
		index[o.Name] = i
	}
	pairs := map[string]string{"mfx1440": "p1440", "mfx1080": "p1080", "mfx720": "p720"}
	for mfx, plain := range pairs {
		mi, ok1 := index[mfx]
		pi, ok2 := index[plain]
		if !ok1 || !ok2 {
			t.Fatalf("missing option %s or %s", mfx, plain)
		}
		env := rs.Options[mi].Setenv
		if env["KYTY_METALFX"] != "spatial" || !strings.HasSuffix(env["KYTY_METALFX_PASS"], ":input") {
			t.Errorf("%s setenv %v", mfx, env)
		}
		if len(rs.Options[pi].Setenv) != 0 {
			t.Errorf("%s must not set host environment: %v", plain, rs.Options[pi].Setenv)
		}
		for _, s := range rs.Sites {
			if len(s.Values) != len(rs.Options) {
				t.Fatalf("site %s: %d values for %d options", s.Addr, len(s.Values), len(rs.Options))
			}
			if s.Values[mi] != s.Values[pi] {
				t.Errorf("site %s: %s=%s but %s=%s", s.Addr, mfx, s.Values[mi], plain, s.Values[pi])
			}
		}
	}
	if len(rs.RenderSizes) != len(rs.Options) {
		t.Fatalf("render_sizes %d for %d options", len(rs.RenderSizes), len(rs.Options))
	}
	// Each option's sizes as the sites give them: widths are the 3840-class values, heights the 2160-class.
	for i := range rs.Options {
		var w, h string
		for _, s := range rs.Sites {
			if s.Values[0] == "3840" {
				w = s.Values[i]
			} else if s.Values[0] == "2160" {
				h = s.Values[i]
			}
		}
		if _, err := strconv.Atoi(w); err != nil {
			t.Fatalf("option %d width %q", i, w)
		}
		if rs.RenderSizes[i] != w+"x"+h {
			t.Errorf("option %s: render_sizes %s, sites %sx%s", rs.Options[i].Name, rs.RenderSizes[i], w, h)
		}
	}
}
