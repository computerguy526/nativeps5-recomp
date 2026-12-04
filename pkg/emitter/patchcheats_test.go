package emitter

import (
	"fmt"
	"os"
	"path/filepath"
	"strconv"
	"strings"
	"testing"

	"ps4-recomp/pkg/elfloader"
	"ps4-recomp/pkg/lifter"

	"golang.org/x/arch/x86/x86asm"
)

// The ASTRO BOT playtest cheats of the shipped profiles (opt-in, shipped since v1.4.8): two on/off patches per build, off by default:
// cheat_jump a skip-store of "mov byte [rbx+0x158], 1", cheat_godmode a branch-always on the je whose taken target is the
// "cannot take damage" exit. 01.007 (PPSA21564) and 01.019 (PPSA21567, same functions, struct offsets moved).
type shippedCheat struct {
	env    string
	site   uint64
	target uint64 // taken successor of the game's branch (the path the cheat forces)
	fn     uint64
}

func TestShippedProfileCheats(t *testing.T) {
	type cheat = shippedCheat
	for _, tc := range []struct {
		file string
		want map[string]cheat
	}{
		{"PPSA21564.json", map[string]cheat{
			"cheat_jump":    {"NPS5_ASTRO_CHEAT_JUMP", 0x6161c9a, 0, 0x6161ba0},
			"cheat_godmode": {"NPS5_ASTRO_GODMODE", 0x6122047, 0x6122334, 0x6122020},
		}},
		{"PPSA21567.json", map[string]cheat{
			"cheat_jump":    {"NPS5_ASTRO_CHEAT_JUMP", 0x6134e6a, 0, 0x6134d70},
			"cheat_godmode": {"NPS5_ASTRO_GODMODE", 0x60f2ce7, 0x60f2fd4, 0x60f2cc0},
		}},
	} {
		t.Run(tc.file, func(t *testing.T) { checkShippedCheats(t, tc.file, tc.want) })
	}
}

func checkShippedCheats(t *testing.T, file string, want map[string]shippedCheat) {
	p, err := LoadPatchProfile(filepath.Join("..", "..", "profiles", "patches", file))
	if err != nil {
		t.Fatal(err)
	}
	seen := 0
	for _, pt := range p.Builds[0].Patches {
		w, ok := want[pt.Key]
		if !ok {
			if strings.HasPrefix(pt.Key, "cheat_") {
				t.Errorf("unexpected cheat %s", pt.Key)
			}
			continue
		}
		seen++
		if pt.Default || pt.Env != w.env || len(pt.Options) != 0 || pt.Title == "" || pt.On == "" || pt.Off == "" {
			t.Errorf("%s: must be an on/off patch, off by default, env %s: %+v", pt.Key, w.env, pt)
		}
		if len(pt.Sites) != 1 {
			t.Fatalf("%s: %d sites", pt.Key, len(pt.Sites))
		}
		s := pt.Sites[0]
		wantOp := PatchBranchAlways
		if pt.Key == "cheat_jump" {
			wantOp = PatchSkipStore // community Inf Jumps: never record the air jump (mov byte [rbx+0x158],1)
		}
		if s.Op != wantOp || len(s.Values) != 0 {
			t.Errorf("%s: op %s values %v", pt.Key, s.Op, s.Values)
		}
		a, err1 := parseHexAddr(s.Addr)
		fn, err2 := parseHexAddr(s.Func)
		if err1 != nil || err2 != nil || a != w.site || fn != w.fn || len(s.FuncSHA256) != 64 || a < fn || a >= fn+s.FuncSize {
			t.Errorf("%s: site %s in %s +%d (%v %v)", pt.Key, s.Addr, s.Func, s.FuncSize, err1, err2)
		}
		b, err := hexBytes(s.Bytes)
		if err != nil {
			t.Fatal(err)
		}
		inst, err := x86asm.Decode(b, 64)
		if pt.Key == "cheat_jump" {
			m, ok := inst.Args[0].(x86asm.Mem)
			if err != nil || inst.Len != len(b) || !isMemStore(inst) || !ok || m.Disp != 0x158 || m.Base != x86asm.RBX || inst.Args[1] != x86asm.Imm(1) {
				t.Fatalf("cheat_jump: %x is not mov byte [rbx+0x158], 1: %v %v", b, inst, err)
			}
			continue
		}
		if err != nil || inst.Len != len(b) || !isRelCondBranch(inst) || inst.Op != x86asm.JE {
			t.Fatalf("%s: %x is not one je: %v %v", pt.Key, b, inst, err)
		}
		rel, ok := inst.Args[0].(x86asm.Rel)
		if !ok || a+uint64(inst.Len)+uint64(int64(rel)) != w.target {
			t.Errorf("%s: je target %v, want 0x%x", pt.Key, inst.Args[0], w.target)
		}
		if !strings.Contains(s.Note, "0x"+strconv.FormatUint(w.target, 16)) {
			t.Errorf("%s: note does not name the forced target: %q", pt.Key, s.Note)
		}
	}
	if seen != len(want) {
		t.Errorf("%d of %d cheats in the profile", seen, len(want))
	}
}

// skip-store binding on a synthetic image: "mov byte [rbx+0x158],1" binds as a skip site (own fact, no branch),
// anything that is not a plain memory store is refused.
func TestSkipStoreSiteBinds(t *testing.T) {
	store := []byte{0xc6, 0x83, 0x58, 0x01, 0x00, 0x00, 0x01}
	e := replTestEmitter(map[uint64][]byte{0x1000: store, 0x2000: {0xb8, 0x01, 0, 0, 0}}, nil, nil)
	e.lifter = lifter.NewArm64LifterMode(nil, lifter.AddrBase)
	prof := func(addr uint64, b string, fb []byte) *PatchProfile {
		return &PatchProfile{TitleID: "TEST00002", Builds: []PatchBuild{{Version: "1", Patches: []Patch{
			{Key: "j", Title: "J", On: "a", Off: "b", Sites: []PatchSite{withFn(PatchSite{Addr: fmt.Sprintf("0x%x", addr), Bytes: b, Op: PatchSkipStore}, addr, fb)}}}}}}
	}
	if _, err := e.ApplyPatchProfile(prof(0x1000, "c6835801000001", store)); err != nil {
		t.Fatal(err)
	}
	s := e.patch.sites[0x1000+replBias]
	if !s.skip || s.always || s.slot != 0 || string(s.fact()) != "PS0;" {
		t.Errorf("site %+v fact %q", s, s.fact())
	}
	e2 := replTestEmitter(map[uint64][]byte{0x1000: store, 0x2000: {0xb8, 0x01, 0, 0, 0}}, nil, nil)
	e2.lifter = lifter.NewArm64LifterMode(nil, lifter.AddrBase)
	if _, err := e2.ApplyPatchProfile(prof(0x2000, "b801000000", []byte{0xb8, 0x01, 0, 0, 0})); err == nil || !strings.Contains(err.Error(), "not a plain store") {
		t.Errorf("mov eax,1 as skip-store: %v", err)
	}
}

// TestShippedProfile0119BindsTitle binds the shipped PPSA21567 profile to the 01.019 eboot.bin (NPS5_TEST_PPSA21567_EBOOT =
// path of the user's own dump, SELF or ELF; skipped without it): every site, with its function identity, matches the build,
// the two cheats included.
func TestShippedProfile0119BindsTitle(t *testing.T) {
	path := os.Getenv("NPS5_TEST_PPSA21567_EBOOT")
	if path == "" {
		t.Skip("NPS5_TEST_PPSA21567_EBOOT not set")
	}
	p, err := LoadPatchProfile(filepath.Join("..", "..", "profiles", "patches", "PPSA21567.json"))
	if err != nil {
		t.Fatal(err)
	}
	l, err := elfloader.LoadELF(path)
	if err != nil {
		t.Fatal(err)
	}
	e := &AsmEmitter{elf: l, shimMap: map[uint64]string{}}
	e.lifter = lifter.NewArm64LifterMode(nil, lifter.AddrBase)
	rep, err := e.ApplyPatchProfile(p)
	if err != nil {
		t.Fatal(err)
	}
	if !strings.HasSuffix(strings.Join(rep.Keys, ","), ",cheat_jump,cheat_godmode") {
		t.Errorf("report %+v", rep)
	}
	t.Logf("bound %d sites, keys %v", rep.Sites, rep.Keys)
}

// The Playroom (PPSA01325 01.905) cheats: the same two on/off keys the Kyty cheat keys look for, off by default.
// cheat_jump = skip-store of the second-jump record "mov byte [r14+0x72], 1" + branch-always of "je" (type 2 = double jump)
// in the same function; cheat_godmode = branch-always of the first "je" of the hero's can-take-damage test, to its
// "xor eax, eax" exit.
func TestShippedProfilePlayroomCheats(t *testing.T) {
	p, err := LoadPatchProfile(filepath.Join("..", "..", "profiles", "patches", "PPSA01325.json"))
	if err != nil {
		t.Fatal(err)
	}
	type want struct {
		op     string
		site   uint64
		target uint64 // branch sites: the forced taken target
	}
	cheats := map[string]struct {
		env   string
		fn    uint64
		sites []want
	}{
		"cheat_jump":    {"NPS5_PLAYROOM_CHEAT_JUMP", 0xf0a1b0, []want{{PatchSkipStore, 0xf0a230, 0}, {PatchBranchAlways, 0xf0a25a, 0xf0a2c9}}},
		"cheat_godmode": {"NPS5_PLAYROOM_GODMODE", 0xedc080, []want{{PatchBranchAlways, 0xedc0a7, 0xedc319}}},
	}
	seen := 0
	for _, pt := range p.Builds[0].Patches {
		c, ok := cheats[pt.Key]
		if !ok {
			continue
		}
		seen++
		if pt.Default || pt.Env != c.env || len(pt.Options) != 0 || pt.Title == "" || pt.On == "" || pt.Off == "" || len(pt.Sites) != len(c.sites) {
			t.Fatalf("%s: must be an on/off patch, off by default, env %s, %d sites: %+v", pt.Key, c.env, len(c.sites), pt)
		}
		for i, s := range pt.Sites {
			w := c.sites[i]
			a, err1 := parseHexAddr(s.Addr)
			fn, err2 := parseHexAddr(s.Func)
			if err1 != nil || err2 != nil || s.Op != w.op || a != w.site || fn != c.fn || len(s.FuncSHA256) != 64 || a < fn || a >= fn+s.FuncSize {
				t.Errorf("%s site %d: %+v", pt.Key, i, s)
			}
			b, err := hexBytes(s.Bytes)
			if err != nil {
				t.Fatal(err)
			}
			inst, err := x86asm.Decode(b, 64)
			if err != nil || inst.Len != len(b) {
				t.Fatalf("%s site %d: %x %v", pt.Key, i, b, err)
			}
			if w.op == PatchSkipStore {
				m, ok := inst.Args[0].(x86asm.Mem)
				if !isMemStore(inst) || !ok || m.Disp != 0x72 || m.Base != x86asm.R14 || inst.Args[1] != x86asm.Imm(1) {
					t.Errorf("%s: %x is not mov byte [r14+0x72], 1 (%v)", pt.Key, b, inst)
				}
				continue
			}
			rel, ok := inst.Args[0].(x86asm.Rel)
			if !isRelCondBranch(inst) || inst.Op != x86asm.JE || !ok || a+uint64(inst.Len)+uint64(int64(rel)) != w.target {
				t.Errorf("%s site %d: %v, want je 0x%x", pt.Key, i, inst, w.target)
			}
		}
	}
	if seen != 2 {
		t.Errorf("%d of 2 cheats", seen)
	}
}

// TestShippedProfilePlayroomBindsTitle binds the shipped PPSA01325 profile to the 01.905 eboot.bin (NPS5_TEST_PPSA01325_EBOOT,
// the user's own dump; skipped without it): every site and function identity matches, the cheats included.
func TestShippedProfilePlayroomBindsTitle(t *testing.T) {
	path := os.Getenv("NPS5_TEST_PPSA01325_EBOOT")
	if path == "" {
		t.Skip("NPS5_TEST_PPSA01325_EBOOT not set")
	}
	p, err := LoadPatchProfile(filepath.Join("..", "..", "profiles", "patches", "PPSA01325.json"))
	if err != nil {
		t.Fatal(err)
	}
	l, err := elfloader.LoadELF(path)
	if err != nil {
		t.Fatal(err)
	}
	e := &AsmEmitter{elf: l, shimMap: map[uint64]string{}}
	e.lifter = lifter.NewArm64LifterMode(nil, lifter.AddrBase)
	rep, err := e.ApplyPatchProfile(p)
	if err != nil {
		t.Fatal(err)
	}
	if strings.Join(rep.Keys, ",") != "render_scale,cheat_jump,cheat_godmode" {
		t.Errorf("report %+v", rep)
	}
	t.Logf("bound %d sites, keys %v", rep.Sites, rep.Keys)
}
