package emitter

import (
	"encoding/json"
	"os"
	"regexp"
	"strings"
	"testing"
)

// PPSA01325 (01.905.000) runs its frame at the measured real-time dt (timestep shims, up to 1/30 s). Two per-frame object
// updates that were only ever run at 1/60 s on the PS5 take that dt in xmm0 and feed a spring through it: the big-leaf
// plant (flowers), the dynamic grass mover and the fan lift (WindMillRift: the USER sank into it at ~30 fps and could not get
// off, the ASTRO BOT wood-sink symptom). At 1/30 s the plant overshoots every frame (two-pose ABAB flicker, the ASTRO
// BOT BigLeafPlant case, D84/upflower) and the grass shakes. The table wraps both with the generic per-object dt clamp
// (nps5_physsub_dtclamp_*, named slot 0 "bigleafplant", auto slots 8 = "acf7910" and 9 = "a248920"), the profile selects them, and the
// title's own timestep entries stay as they were. Addresses were found in the 01.905.000 image by the class registry
// record (name + base class) before each vtable and its dt-taking update override (the base's slot is a 16-byte no-op),
// see the nps5 research note prphys-2026-12-04.
func TestPhyssubTablePPSA01325(t *testing.T) {
	type fn struct {
		Name, Addr, Shim, Sha256 string
		Size                     int
		Wrap                     bool
	}
	var tab struct {
		Funcs  []fn
		Params []struct{ Key, Value string }
	}
	raw, err := os.ReadFile("../../profiles/funcrepl/PPSA01325-timestep.json")
	if err != nil {
		t.Fatal(err)
	}
	if err := json.Unmarshal(raw, &tab); err != nil {
		t.Fatal(err)
	}
	src, err := os.ReadFile("../runtime/modules/libSceAnyPS5/nps5_physsub.c")
	if err != nil {
		t.Fatal(err)
	}
	gen, err := os.ReadFile("../runtime/modules/libSceAnyPS5/nps5_physprobe_shims.h")
	if err != nil {
		t.Fatal(err)
	}
	src = append(src, gen...)
	byShim, addrs := map[string]fn{}, map[string]bool{}
	for _, f := range tab.Funcs {
		if addrs[f.Addr] {
			t.Errorf("address %s wrapped twice", f.Addr)
		}
		addrs[f.Addr] = true
		byShim[f.Shim] = f
		if len(f.Sha256) != 64 || f.Size <= 0 {
			t.Errorf("entry %+v has no identity (sha256 + size)", f)
		}
		if m := regexp.MustCompile(`^nps5_physsub_dtclamp_(\d+)$`).FindStringSubmatch(f.Shim); m != nil {
			if !f.Wrap {
				t.Errorf("dt clamp entry %s must be a wrap (the shim calls the translated body)", f.Name)
			}
			if !regexp.MustCompile(`PS_DC_SHIM\(` + m[1] + `\)`).Match(src) {
				t.Errorf("shim %s is not defined in the runtime", f.Shim)
			}
		}
	}
	// the timestep pair is untouched
	if f, ok := byShim["nps5_timestep_frame"]; !ok || f.Addr != "0x1842eb0" || !f.Wrap {
		t.Errorf("timestep frame entry changed or missing: %+v", f)
	}
	if f, ok := byShim["nps5_timestep_getter"]; !ok || f.Addr != "0x1b4b930" || f.Wrap {
		t.Errorf("timestep getter entry changed or missing: %+v", f)
	}
	if f := byShim["nps5_physsub_dtclamp_0"]; f.Addr != "0x2cd490" || !strings.Contains(f.Name, "BigLeafPlant") {
		t.Errorf("slot 0 (bigleafplant) must wrap the 01.905.000 plant update 0x2cd490, got %+v", f)
	}
	g := byShim["nps5_physsub_dtclamp_8"]
	if g.Addr != "0xcf7910" || !strings.Contains(g.Name, "DynamicGrass") {
		t.Errorf("auto slot 8 must wrap the grass mover update 0xcf7910, got %+v", g)
	}
	lift := byShim["nps5_physsub_dtclamp_9"]
	if lift.Addr != "0x248920" || !strings.Contains(lift.Name, "WindMillRift") {
		t.Errorf("auto slot 9 must wrap the fan lift update 0x248920, got %+v", lift)
	}
	// prwind: auto slot 10 = the weather wind update (selectable, not in the profile default), and the render-stage scope
	// of the [timestep] render dt cap (NPS5_RENDER_DT_MAX_US, default off)
	wind := byShim["nps5_physsub_dtclamp_10"]
	if wind.Addr != "0x15446b0" || !wind.Wrap || !strings.Contains(wind.Name, "wind") {
		t.Errorf("auto slot 10 must wrap the weather wind update 0x15446b0, got %+v", wind)
	}
	// prlift: auto slot 11 = the PFX rigid-body world step (PhysicsWorldImplV3 vtable slot 6, dt in xmm0, one simulate per
	// call). Selected with NPS5_PHYS_DTCLAMP_OBJ=+a1919e80 NPS5_PHYS_DTSUB_OBJ=a1919e80 it runs n x dt/n (<= 1/60 s, real
	// time), the generic dt substep of the object slots; not in the profile default.
	world := byShim["nps5_physsub_dtclamp_11"]
	if world.Addr != "0x1919e80" || world.Size != 512 || !world.Wrap || !strings.Contains(world.Name, "PFX") {
		t.Errorf("auto slot 11 must wrap the PFX world step 0x1919e80, got %+v", world)
	}
	if f, ok := byShim["nps5_timestep_rdt_scope"]; !ok || f.Addr != "0x1d73f80" || !f.Wrap {
		t.Errorf("render-stage scope entry missing or not a wrap: %+v", f)
	}
	ts, err := os.ReadFile("../runtime/modules/libSceAnyPS5/nps5_timestep.c")
	if err != nil {
		t.Fatal(err)
	}
	if !strings.Contains(string(ts), "void nps5_timestep_rdt_scope(GuestContext *ctx)") {
		t.Error("nps5_timestep_rdt_scope is not defined in the runtime")
	}
	// auto slot 8 is physsub.dtclamp.addr.0 (its env name a<hex> comes from this param, which must equal the wrapped address)
	p := map[string]string{}
	for _, x := range tab.Params {
		p[x.Key] = x.Value
	}
	if p["physsub.dtclamp.addr.0"] != g.Addr || p["physsub.dtclamp.hz.0"] != "60" ||
		p["physsub.dtclamp.addr.1"] != lift.Addr || p["physsub.dtclamp.hz.1"] != "60" ||
		p["physsub.dtclamp.addr.2"] != wind.Addr || p["physsub.dtclamp.hz.2"] != "60" ||
		p["physsub.dtclamp.addr.3"] != world.Addr || p["physsub.dtclamp.hz.3"] != "60" {
		t.Errorf("auto slot params %v do not name the grass and lift wraps at 60 Hz", p)
	}
	// no Havok in this title: none of the world / cloth / spring shims may be bound by this table
	for s := range byShim {
		if strings.HasPrefix(s, "nps5_physsub_") && !strings.HasPrefix(s, "nps5_physsub_dtclamp_") {
			t.Errorf("unexpected physics shim %s in the PPSA01325 table", s)
		}
	}
	var prof struct {
		Translate struct{ Args []string }
		Env       map[string]string
	}
	raw, err = os.ReadFile("../../profiles/PPSA01325.json")
	if err != nil {
		t.Fatal(err)
	}
	if err := json.Unmarshal(raw, &prof); err != nil {
		t.Fatal(err)
	}
	if !strings.Contains(strings.Join(prof.Translate.Args, " "), "-hle-replace profiles/funcrepl/PPSA01325-timestep.json") {
		t.Error("profiles/PPSA01325.json does not load its table")
	}
	// the selection names exactly the three wrapped slots: "all" would also select six named ASTRO slots with no entry here
	if prof.Env["NPS5_PHYS_DTCLAMP_OBJ"] != "bigleafplant,acf7910,a248920" {
		t.Errorf("NPS5_PHYS_DTCLAMP_OBJ = %q, want bigleafplant,acf7910,a248920", prof.Env["NPS5_PHYS_DTCLAMP_OBJ"])
	}
	if _, ok := prof.Env["NPS5_PHYS_SUBSTEP_WORLD_CLAMP"]; ok {
		t.Error("PPSA01325 has no Havok world step to clamp")
	}
	// The live physics key (NPS5_PHYS_LIVE_KEY=1, off unless a playtest sets it) must cycle the object clamps on / off on
	// a double-clicked .app too, as on the nps5 run path (games/PPSA01325/game.tsv): without the word Kyty offers the
	// four world modes this title has no shim for.
	if prof.Env["NPS5_PHYS_LIVE_OBJONLY"] != "1" {
		t.Errorf("NPS5_PHYS_LIVE_OBJONLY = %q, want 1 (no world step shim on this title)", prof.Env["NPS5_PHYS_LIVE_OBJONLY"])
	}
	if _, ok := prof.Env["NPS5_PHYS_LIVE_KEY"]; ok {
		t.Error("the live physics key is a playtest switch: never on in the profile")
	}
}
