package emitter

import (
	"fmt"
	"path/filepath"
	"strconv"
	"strings"
	"testing"

	"ps4-recomp/pkg/disasm"
	"ps4-recomp/pkg/lifter"
)

// Synthetic image, the two site shapes: a guarded conditional branch (vucomiss xmm6, xmm7 ; jb +0x13a
// at 0x7004, guarding a path that dereferences r15) and an override on an add (add r14d, [rbx+0x8] at 0x8000).
var guardImg = map[uint64][]byte{
	0x7000: {0xc5, 0xf8, 0x2e, 0xf7, 0x0f, 0x82, 0x3a, 0x01, 0x00, 0x00},
	0x8000: {0x44, 0x03, 0x73, 0x08},
}

func guardTestEmitter() *AsmEmitter {
	e := replTestEmitter(guardImg, nil, nil)
	e.lifter = lifter.NewArm64LifterMode(nil, lifter.AddrBase)
	return e
}

func guardProfile(ps ...Patch) *PatchProfile {
	return &PatchProfile{TitleID: "TEST00001", Builds: []PatchBuild{{Version: "01.019", Patches: ps}}}
}

func guardPatch() Patch {
	return Patch{Key: "null_guard", Title: "NULL guard", On: "On", Off: "Off", Default: true,
		Sites: []PatchSite{{Addr: "0x7004", Bytes: "0f823a010000", Op: PatchBranchNeverIfZero, Reg: "r15"}}}
}

func levelPatch() Patch {
	return Patch{Key: "level", Title: "Level", Description: "d", DefaultOption: "fixed",
		Options: []PatchOption{{Name: "game", Label: "Game"}, {Name: "fixed", Label: "Fixed"}},
		Sites:   []PatchSite{{Addr: "0x8000", Bytes: "44037308", Op: PatchOverride, KeepNegative: true, Values: []string{"keep", "0"}}}}
}

func TestPatchGuardAndAddOverrideBind(t *testing.T) {
	e := guardTestEmitter()
	rep, err := applyChoice(e, guardProfile(guardPatch(), levelPatch()), guardImg)
	if err != nil {
		t.Fatal(err)
	}
	if rep.Sites != 2 {
		t.Errorf("report %+v", rep)
	}
	g, o := e.patch.sites[0x7004+replBias], e.patch.sites[0x8000+replBias]
	if g.value || g.always || g.guard != "x15" || string(g.fact()) != "PP0,false,x15;" {
		t.Errorf("guard site %+v fact %q", g, g.fact())
	}
	if !o.value || o.kind != lifter.PatchValueOverride || !o.keepNeg || len(o.vals) != 2 || o.vals[0] != lifter.PatchOverrideKeep || o.vals[1] != 0 {
		t.Errorf("override site %+v", o)
	}
	// An unguarded branch site keeps its old fact (chunk hashes of existing profiles do not move).
	if f := (patchSiteBound{slot: 3, always: true}).fact(); string(f) != "PP3,true;" {
		t.Errorf("plain branch fact %q", f)
	}
	// The lowering of the add ends with the slot test and the register replacement.
	inst, err := disasm.Decode(guardImg[0x8000])
	if err != nil {
		t.Fatal(err)
	}
	lines, err := e.lifter.LiftInstructionToBuf(disasm.Instruction{Address: 0x8000 + replBias, Inst: inst}, 0x8004+replBias, nil, nil)
	if err != nil || !linesMention(lines, lifter.PatchValuesSymbol) || !linesMention(lines, "tbnz w14, #31") || !linesMention(lines, "mov w14, w16") {
		t.Errorf("lowering of the add site: %v\n%s", err, strings.Join(lines, "\n"))
	}
}

func TestPatchGuardAndAddOverrideRefusals(t *testing.T) {
	cases := []struct {
		name string
		ps   []Patch
		want string
	}{
		{"guard without reg", []Patch{func() Patch { p := guardPatch(); p.Sites[0].Reg = ""; return p }()}, "not a 64-bit general-purpose register"},
		{"guard on a 32-bit reg", []Patch{func() Patch { p := guardPatch(); p.Sites[0].Reg = "r15d"; return p }()}, "not a 64-bit general-purpose register"},
		{"reg on branch-always", []Patch{func() Patch { p := guardPatch(); p.Sites[0].Op = PatchBranchAlways; return p }()}, "reg at 0x7004 is for a branch-never-if-zero site"},
		{"guard on a non-branch", []Patch{func() Patch {
			p := guardPatch()
			p.Sites[0] = PatchSite{Addr: "0x7000", Bytes: "c5f82ef7", Op: PatchBranchNeverIfZero, Reg: "r15"}
			return p
		}()}, "not a relative conditional branch"},
		{"add without keep_negative", []Patch{func() Patch { p := levelPatch(); p.Sites[0].KeepNegative = false; return p }()}, "needs keep_negative"},
		{"add with a negative value", []Patch{func() Patch { p := levelPatch(); p.Sites[0].Values = []string{"keep", "0x80000000"}; return p }()}, "below 2^31"},
	}
	for _, c := range cases {
		_, err := applyChoice(guardTestEmitter(), guardProfile(c.ps...), guardImg)
		if err == nil || !strings.Contains(err.Error(), c.want) {
			t.Errorf("%s: %v, want %q", c.name, err, c.want)
		}
	}
}

// The shipped 01.019 profile's AstroHybrid ports: keys, defaults, and every site binds on an image
// that has the asserted bytes (moved to small addresses: the test image is 8 MiB; the function
// identity is the synthetic image's, the real one is checked against the game at translation time).
func TestShippedProfile0119Ports(t *testing.T) {
	q, err := LoadPatchProfile(filepath.Join("..", "..", "profiles", "patches", "PPSA21567.json"))
	if err != nil {
		t.Fatal(err)
	}
	want := map[string]string{"fast_lighting": "", "garlic_pool": "game", "havok_contact_guard": "", "gi_probes": "", "dynres": "game", "soft_cmdbuf_assert": "",
		"upscaling": "gameres720", "render_scale": "auto", // v1.4.9: the game's own temporal upscale + sharpen (USER 2026-12-06); render scale as on 01.007
		"cheat_jump": "", "cheat_godmode": "", // the opt-in cheats (off by default): the 01.007 cheats at their 01.019 sites
		"output": "p2160"} // astro1440: the display size, the game's own 3840x2160 by default (NPS5_OUTPUT=p1440 in the Metal profile)
	ours := map[string]bool{"upscaling": true, "render_scale": true, "cheat_jump": true, "cheat_godmode": true, "output": true} // the 01.007 settings re-found on 01.019: not AstroHybrid sites
	img := map[uint64][]byte{}
	at := map[string]uint64{}
	for pi, p := range q.Builds[0].Patches {
		def, ok := want[p.Key]
		if !ok || p.DefaultOption != def {
			t.Errorf("patch %s: default option %q", p.Key, p.DefaultOption)
		}
		delete(want, p.Key)
		// Give validation-only functions their own synthetic image bytes, separate from sites.
		for i := range p.FunctionGuards {
			a := uint64(0x10000 + 0x1000*len(img))
			img[a] = []byte{0x90, 0xc3}
			p.FunctionGuards[i] = PatchFunctionGuard{fmt.Sprintf("0x%x", a), uint64(len(img[a])), hexSHA(img[a])}
		}
		for si, s := range p.Sites {
			_, err := strconv.ParseUint(strings.TrimPrefix(s.Addr, "0x"), 16, 64)
			if err != nil || len(s.FuncSHA256) != 64 || (!ours[p.Key] && !strings.Contains(s.Note, "AstroHybrid")) || (ours[p.Key] && s.Note == "") {
				t.Errorf("%s site %s: %v, no identity or no credit", p.Key, s.Addr, err)
			}
			b, err := hexBytes(s.Bytes)
			if err != nil {
				t.Fatal(err)
			}
			a := uint64(0x10000 + 0x1000*len(img))
			at[s.Addr] = a
			img[a] = b
			q.Builds[0].Patches[pi].Sites[si].Addr = fmt.Sprintf("0x%x", a)
		}
	}
	if len(want) != 0 {
		t.Errorf("missing patches %v", want)
	}
	e := replTestEmitter(img, nil, nil)
	e.lifter = lifter.NewArm64LifterMode(nil, lifter.AddrBase)
	if _, err := applyChoice(e, q, img); err != nil {
		t.Fatal(err)
	}
	g := e.patch.sites[at["0x86d94b"]+replBias]
	if g.guard != "x15" || g.always {
		t.Errorf("havok guard %+v", g)
	}
	if o := e.patch.sites[at["0x73e5ab1"]+replBias]; !o.keepNeg || o.vals[0] != lifter.PatchOverrideKeep || o.vals[1] != 0 {
		t.Errorf("dynres %+v", o)
	}
	if b := e.patch.sites[at["0x4a0c3c"]+replBias]; b.value || !b.always || b.guard != "" {
		t.Errorf("soft assert %+v", b)
	}
	if j := e.patch.sites[at["0x6134e6a"]+replBias]; !j.skip || j.always || j.value {
		t.Errorf("cheat_jump %+v", j)
	}
	if z := e.patch.sites[at["0x70ce313"]+replBias]; z.zero != "w19" || z.skip || z.always || z.value {
		t.Errorf("gi_probes %+v", z)
	}
	if v := e.patch.sites[at["0x2a118e"]+replBias]; !v.value || v.vals[0] != 0x87c00000 || v.vals[1] != 0x97c00000 {
		t.Errorf("garlic %+v", v)
	}
	// p1440fix: the output size is an override on the VideoOut start's 64-bit load (the display object keeps 3840x2160).
	if o := e.patch.sites[at["0x2a117d"]+replBias]; !o.value || o.kind != lifter.PatchValueOverride || o.keepNeg || len(o.vals) != 2 ||
		o.vals[0] != lifter.PatchOverrideKeep || o.vals[1] != 0x5a000000a00 {
		t.Errorf("output %+v", o)
	}
	if _, ok := at["0x2b2deb"]; ok {
		t.Errorf("output: the Display property constant 0x2b2deb is a site again (white level title card under p1440)")
	}
}
