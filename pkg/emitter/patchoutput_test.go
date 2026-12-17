package emitter

import (
	"fmt"
	"path/filepath"
	"strconv"
	"testing"

	"golang.org/x/arch/x86/x86asm"
)

// ASTRO BOT 01.019 (PPSA21567) "Output size" (astro1440, 2026-12-13; p1440fix, 2026-12-14): a choice setting
// NPS5_OUTPUT=p2160|p1440 with two sites. The first is an override on the VideoOut start's 64-bit load of the packed
// display size ('mov rax, [rax+0x500]', handed to the display-buffer set-up only): "keep" (the game's 3840x2160) or
// 2560x1440. The display object itself keeps 3840x2160, because the game's text-texture builder refuses a text surface
// larger than it (the 3456x480 level title card became a white placeholder when astro1440 patched the "Display"
// property constant at 0x2b2deb instead). The second is the {3840, 2160} constant of the tonemap stage parameters.
// The game's own size is the default option, so a build without the word is the game as before.
var astroOutputSites = map[uint64]uint64{0x2a117d: 0x2a0bf0, 0x744de6f: 0x744d7b0} // site -> function (link-time)

// astroDisplayPropertySite is the "Display" property constant: it must not be an output site (p1440fix).
const astroDisplayPropertySite = 0x2b2deb

func checkOutputPatch(p *Patch) error {
	if p.Env != "NPS5_OUTPUT" || p.DefaultOption != "p2160" || len(p.Options) != 2 || p.Options[0].Name != "p2160" || p.Options[1].Name != "p1440" {
		return fmt.Errorf("env %q default %q options %+v", p.Env, p.DefaultOption, p.Options)
	}
	if def, err := checkPatchOptions(p); err != nil || def != 0 {
		return fmt.Errorf("options: %v (default %d)", err, def)
	}
	wantGuard := PatchFunctionGuard{"0x2b2520", 5216, "dc1ff607c6a57c2c7bec5d7ec5ac94e4ee239a09dd2390a030f71a9041549741"}
	if len(p.FunctionGuards) != 1 || p.FunctionGuards[0] != wantGuard {
		return fmt.Errorf("Display initializer guards: %+v", p.FunctionGuards)
	}
	if len(p.Sites) != len(astroOutputSites) {
		return fmt.Errorf("%d sites", len(p.Sites))
	}
	seen := map[uint64]bool{}
	for _, s := range p.Sites {
		a, err1 := parseHexAddr(s.Addr)
		fn, err2 := parseHexAddr(s.Func)
		if err1 != nil || err2 != nil || a == astroDisplayPropertySite || astroOutputSites[a] != fn || a < fn || a >= fn+s.FuncSize || len(s.FuncSHA256) != 64 || seen[a] {
			return fmt.Errorf("site %s in %s +%d", s.Addr, s.Func, s.FuncSize)
		}
		seen[a] = true
		if len(s.Values) != 2 {
			return fmt.Errorf("site %s: values %v", s.Addr, s.Values)
		}
		b, err := hexBytes(s.Bytes)
		if err != nil {
			return err
		}
		inst, err := x86asm.Decode(b, 64)
		if err != nil || inst.Op != x86asm.MOV || inst.Len != len(b) || inst.Args[0] != x86asm.RAX {
			return fmt.Errorf("site %s: %v %v", s.Addr, inst, err)
		}
		want := [2][2]uint64{{3840, 2160}, {2560, 1440}}
		size := func(i int) error {
			n, err := strconv.ParseUint(s.Values[i], 0, 64)
			if err != nil || n&0xffffffff != want[i][0] || n>>32 != want[i][1] {
				return fmt.Errorf("site %s option %d: %s is not %dx%d", s.Addr, i, s.Values[i], want[i][0], want[i][1])
			}
			return nil
		}
		if a == 0x2a117d {
			// override on mov rax, qword [rax+0x500]: p2160 keeps the game's load, p1440 is 2560x1440.
			mem, ok := inst.Args[1].(x86asm.Mem)
			if s.Bytes != "488b8000050000" || s.Op != PatchOverride || !ok || inst.MemBytes != 8 || mem.Base != x86asm.RAX || mem.Disp != 0x500 || s.KeepNegative {
				return fmt.Errorf("site %s: op %s %v: not an override on mov rax, [rax+0x500]", s.Addr, s.Op, inst)
			}
			if s.Values[0] != "keep" {
				return fmt.Errorf("site %s: the default option %q is not keep", s.Addr, s.Values[0])
			}
			if err := size(1); err != nil {
				return err
			}
			continue
		}
		own, ok := inst.Args[1].(x86asm.Imm)
		if s.Op != PatchValue || !ok {
			return fmt.Errorf("site %s: op %s: not a value site on mov rax, imm64: %v", s.Addr, s.Op, inst)
		}
		for i := range s.Values {
			if err := size(i); err != nil {
				return err
			}
		}
		if n, _ := strconv.ParseUint(s.Values[0], 0, 64); n != uint64(own) {
			return fmt.Errorf("site %s: the default option 0x%x is not the instruction's own 0x%x", s.Addr, n, uint64(own))
		}
	}
	return nil
}

func astroOutputPatch(t *testing.T) Patch {
	p, err := LoadPatchProfile(filepath.Join("..", "..", "profiles", "patches", "PPSA21567.json"))
	if err != nil {
		t.Fatal(err)
	}
	for _, pt := range p.Builds[0].Patches {
		if pt.Key == "output" {
			return pt
		}
	}
	t.Fatal("PPSA21567 has no output patch")
	return Patch{}
}

func TestAstroOutputPatch(t *testing.T) {
	if err := checkOutputPatch(func() *Patch { p := astroOutputPatch(t); return &p }()); err != nil {
		t.Fatal(err)
	}
}

// Negative controls: each broken copy must be refused by the same check.
func TestAstroOutputPatchNegative(t *testing.T) {
	for name, edit := range map[string]func(p *Patch){
		"1440 default":   func(p *Patch) { p.DefaultOption = "p1440" },
		"numeric option": func(p *Patch) { p.Options[1].Name = "1440" },
		"swapped values": func(p *Patch) {
			p.Sites[0].Values[0], p.Sites[0].Values[1] = p.Sites[0].Values[1], p.Sites[0].Values[0]
		},
		"wrong size":            func(p *Patch) { p.Sites[1].Values[1] = "0x5a000000a01" },
		"wrong override size":   func(p *Patch) { p.Sites[0].Values[1] = "0x5a000000a01" },
		"override not keep":     func(p *Patch) { p.Sites[0].Values[0] = "0x87000000f00" },
		"missing display guard": func(p *Patch) { p.FunctionGuards = nil },
		"indexed load":          func(p *Patch) { p.Sites[0].Bytes = "488b840800050000" },
		"FS load":               func(p *Patch) { p.Sites[0].Bytes = "64488b8000050000" },
		"wrong bytes":           func(p *Patch) { p.Sites[0].Bytes = "488b8004050000" },
		"value op":              func(p *Patch) { p.Sites[0].Op = PatchValue },
		"keep negative":         func(p *Patch) { p.Sites[0].KeepNegative = true },
		"site moved":            func(p *Patch) { p.Sites[0].Addr = "0x2a1181" },
		"one site":              func(p *Patch) { p.Sites = p.Sites[:1] },
		"same site twice":       func(p *Patch) { p.Sites[1] = p.Sites[0] },
		// the astro1440 form: the "Display" property constant (white level title card under p1440)
		"display property site": func(p *Patch) {
			p.Sites[0] = PatchSite{Addr: "0x2b2deb", Bytes: "48b8000f000070080000", Op: PatchValue, Func: "0x2b2520", FuncSize: 5216,
				FuncSHA256: "dc1ff607c6a57c2c7bec5d7ec5ac94e4ee239a09dd2390a030f71a9041549741", Values: []string{"0x87000000f00", "0x5a000000a00"}}
		},
	} {
		p := astroOutputPatch(t)
		p.Options = append([]PatchOption(nil), p.Options...)
		sites := make([]PatchSite, len(p.Sites))
		for i, s := range p.Sites {
			s.Values = append([]string(nil), s.Values...)
			sites[i] = s
		}
		p.Sites = sites
		edit(&p)
		if err := checkOutputPatch(&p); err == nil {
			t.Errorf("%s: accepted", name)
		}
	}
}
