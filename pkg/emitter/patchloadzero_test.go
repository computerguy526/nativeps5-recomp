package emitter

import (
	"encoding/json"
	"fmt"
	"os"
	"path/filepath"
	"strings"
	"testing"

	"ps4-recomp/pkg/lifter"
)

// load-zero binding on a synthetic image: "movzx eax, byte [rdx+0x7a0]" binds as a zero site with its own fact and the
// host register of eax; anything else (a plain 32-bit load, a word load, a choice setting) is refused.
func TestLoadZeroSiteBinds(t *testing.T) {
	movzx := []byte{0x0f, 0xb6, 0x82, 0xa0, 0x07, 0, 0}  // movzx eax, byte [rdx+0x7a0]
	movzxw := []byte{0x0f, 0xb7, 0x82, 0xa0, 0x07, 0, 0} // movzx eax, word [rdx+0x7a0]
	mov32 := []byte{0x8b, 0x82, 0xa0, 0x07, 0, 0}        // mov eax, [rdx+0x7a0]
	newE := func() *AsmEmitter {
		e := replTestEmitter(map[uint64][]byte{0x1000: movzx, 0x2000: movzxw, 0x3000: mov32}, nil, nil)
		e.lifter = lifter.NewArm64LifterMode(nil, lifter.AddrBase)
		return e
	}
	prof := func(addr uint64, b string, fb []byte) *PatchProfile {
		return &PatchProfile{TitleID: "TEST00003", Builds: []PatchBuild{{Version: "1", Patches: []Patch{
			{Key: "z", Title: "Z", On: "a", Off: "b", Sites: []PatchSite{withFn(PatchSite{Addr: fmt.Sprintf("0x%x", addr), Bytes: b, Op: PatchLoadZero}, addr, fb)}}}}}}
	}
	e := newE()
	if _, err := e.ApplyPatchProfile(prof(0x1000, "0fb682a0070000", movzx)); err != nil {
		t.Fatal(err)
	}
	s := e.patch.sites[0x1000+replBias]
	if s.zero != "w19" || s.skip || s.always || s.guard != "" || string(s.fact()) != "PZ0,w19;" {
		t.Errorf("site %+v fact %q", s, s.fact())
	}
	for _, c := range []struct {
		addr uint64
		hex  string
		fb   []byte
	}{{0x2000, "0fb782a0070000", movzxw}, {0x3000, "8b82a0070000", mov32}} {
		if _, err := newE().ApplyPatchProfile(prof(c.addr, c.hex, c.fb)); err == nil || !strings.Contains(err.Error(), "not a movzx r32, byte") {
			t.Errorf("%s as load-zero: %v", c.hex, err)
		}
	}
	// default flag stays off: a default-on profile is the only way to change the picture without a user choice
	p := prof(0x1000, "0fb682a0070000", movzx)
	p.Builds[0].Patches[0].Sites[0].Values = []string{"1"}
	if _, err := newE().ApplyPatchProfile(p); err == nil || !strings.Contains(err.Error(), "no values") {
		t.Errorf("load-zero with values: %v", err)
	}
}

// The shipped 01.019 profile carries gi_probes default ON since v1.4.9 (probe flag read as 0; owner decision 2026-12-05),
// opt-out env NPS5_ASTRO_GI_PROBES_OFF=0, one load-zero site at the AstroHybrid site with a function identity.
func TestShippedProfile0119GIProbes(t *testing.T) {
	raw, err := os.ReadFile(filepath.Join("..", "..", "profiles", "patches", "PPSA21567.json"))
	if err != nil {
		t.Fatal(err)
	}
	var p PatchProfile
	if err := json.Unmarshal(raw, &p); err != nil {
		t.Fatal(err)
	}
	found := false
	for _, b := range p.Builds {
		if b.Version != "01.019" {
			continue
		}
		for _, pt := range b.Patches {
			if pt.Key != "gi_probes" {
				continue
			}
			found = true
			if !pt.Default || pt.Env != "NPS5_ASTRO_GI_PROBES_OFF" || len(pt.Sites) != 1 {
				t.Errorf("gi_probes: default %v env %q sites %d", pt.Default, pt.Env, len(pt.Sites))
			}
			// The in-game key (Kyty NPS5_PATCH_LIVE_KEY=gi_probes) finds it through nps5_patches_desc and flips it with
			// nps5_patches_live_set: both list boolean settings only, so it must not be a choice setting.
			if len(pt.Options) != 0 || pt.Title == "" || pt.On == "" || pt.Off == "" {
				t.Errorf("gi_probes must be a plain on/off setting with texts (options %d)", len(pt.Options))
			}
			s := pt.Sites[0]
			if s.Op != PatchLoadZero || s.Addr != "0x70ce313" || s.Bytes != "0fb682a0070000" || s.Func != "0x70ce2f0" || len(s.FuncSHA256) != 64 {
				t.Errorf("gi_probes site %+v", s)
			}
		}
	}
	if !found {
		t.Error("no gi_probes patch in the 01.019 build")
	}
}
