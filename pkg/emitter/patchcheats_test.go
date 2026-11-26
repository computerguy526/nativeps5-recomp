package emitter

import (
	"path/filepath"
	"strconv"
	"strings"
	"testing"

	"golang.org/x/arch/x86/x86asm"
)

// The ASTRO BOT playtest cheats of the shipped profile (LOCAL branch nps5-one-recomp-cheats): two on/off patches,
// off by default, each one branch-always site on a conditional jump whose taken target is the one the patch is about.
func TestShippedProfileCheats(t *testing.T) {
	p, err := LoadPatchProfile(filepath.Join("..", "..", "profiles", "patches", "PPSA21564.json"))
	if err != nil {
		t.Fatal(err)
	}
	want := map[string]struct {
		env    string
		site   uint64
		target uint64 // taken successor of the game's branch (the path the cheat forces)
		fn     uint64
	}{
		"cheat_jump":    {"NPS5_ASTRO_CHEAT_JUMP", 0x6161c62, 0x6161c81, 0x6161ba0},
		"cheat_godmode": {"NPS5_ASTRO_GODMODE", 0x6122047, 0x6122334, 0x6122020},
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
		if s.Op != PatchBranchAlways || len(s.Values) != 0 {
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
