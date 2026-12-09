package emitter

import (
	"encoding/json"
	"os"
	"regexp"
	"strconv"
	"strings"
	"testing"
)

// The v1.3 flower fix shipped without its wraps once: NPS5_PHYS_DTCLAMP_OBJ=all was in the profile env but the committed physsub table had no
// nps5_physsub_dtclamp_* entry, so nothing was wrapped ("no table entry in this build"). This keeps the table and the runtime's named slots in step.
// A named slot without an entry must be listed in dtclampNoAddress (its function address is not known yet: such a slot has no effect).
var dtclampNoAddress = map[string]bool{"slingshot": true, "stretchplatform": true}

func TestPhyssubTableWrapsEveryNamedDtclampSlot(t *testing.T) {
	src, err := os.ReadFile("../runtime/modules/libSceAnyPS5/nps5_physsub.c")
	if err != nil {
		t.Fatal(err)
	}
	m := regexp.MustCompile(`(?s)static const char \*(?:const )?g_dc_names\[PS_DC_SLOTS\] = \{([^}]*)\}`).FindSubmatch(src)
	if m == nil {
		t.Fatal("g_dc_names initializer not found in nps5_physsub.c")
	}
	names := regexp.MustCompile(`"([^"]+)"`).FindAllSubmatch(m[1], -1)
	nm := regexp.MustCompile(`#define PS_DC_(?:NAMED|SLOTS) (\d+)`).FindSubmatch(src)
	if nm == nil {
		t.Fatal("PS_DC_SLOTS not found")
	}
	if n, _ := strconv.Atoi(string(nm[1])); n != len(names) {
		t.Fatalf("PS_DC_SLOTS=%d but %d names listed", n, len(names))
	}
	raw, err := os.ReadFile("../../profiles/funcrepl/PPSA21564-physsub.json")
	if err != nil {
		t.Fatal(err)
	}
	var tab struct {
		Funcs []struct{ Name, Addr, Shim string } `json:"funcs"`
	}
	if err := json.Unmarshal(raw, &tab); err != nil {
		t.Fatal(err)
	}
	byShim, addrs := map[string]string{}, map[string]bool{}
	for _, f := range tab.Funcs {
		if addrs[f.Addr] {
			t.Errorf("address %s wrapped twice", f.Addr)
		}
		addrs[f.Addr] = true
		byShim[f.Shim] = f.Name
	}
	for i, n := range names {
		shim := "nps5_physsub_dtclamp_" + strconv.Itoa(i)
		if _, ok := byShim[shim]; !ok && !dtclampNoAddress[string(n[1])] {
			t.Errorf("NPS5_PHYS_DTCLAMP_OBJ=all selects %q (%s) but profiles/funcrepl/PPSA21564-physsub.json has no wrap entry for it", n[1], shim)
		}
		if !regexp.MustCompile(`PS_DC_SHIM\(` + strconv.Itoa(i) + `\)`).Match(src) {
			t.Errorf("shim %s is not defined in nps5_physsub.c", shim)
		}
	}
	// the profile turns the clamp on, so the table must carry at least the verified plant (slot 0)
	if _, ok := byShim["nps5_physsub_dtclamp_0"]; !ok {
		t.Error("BigLeafPlant dt clamp (slot 0) missing from the table")
	}
}

// The 01.019 table (PPSA21567): its own addresses (none of the 01.007 ones), every shim defined in the
// runtime, the cloth step wrapped with its posed-cloth skip flag (cmp byte [rdi+0x195],0 at the entry of 01.019's
// ApCloth::Step too; the AstroHybrid 01.019 cloth dt clamp, ours via the cloth shim), and the title profile loads it.
func TestPhyssubTable0119(t *testing.T) {
	src, err := os.ReadFile("../runtime/modules/libSceAnyPS5/nps5_physsub.c")
	if err != nil {
		t.Fatal(err)
	}
	// the auto dt clamp shims (slots 8..39) and the probe shims are defined in the generated header nps5_physsub.c includes
	gen, err := os.ReadFile("../runtime/modules/libSceAnyPS5/nps5_physprobe_shims.h")
	if err != nil {
		t.Fatal(err)
	}
	src = append(src, gen...)
	type tab struct {
		Funcs []struct {
			Name, Addr, Shim, Sha256 string
			Size                     int
			Wrap                     bool
		} `json:"funcs"`
		Params []struct{ Key, Value string } `json:"params"`
	}
	load := func(p string) tab {
		raw, err := os.ReadFile(p)
		if err != nil {
			t.Fatal(err)
		}
		var x tab
		if err := json.Unmarshal(raw, &x); err != nil {
			t.Fatal(err)
		}
		return x
	}
	old, eu := load("../../profiles/funcrepl/PPSA21564-physsub.json"), load("../../profiles/funcrepl/PPSA21567-physsub.json")
	oldAddr := map[string]bool{}
	for _, f := range old.Funcs {
		oldAddr[f.Addr] = true
	}
	cloth := false
	for _, f := range eu.Funcs {
		if oldAddr[f.Addr] || len(f.Sha256) != 64 || f.Size <= 0 || !f.Wrap {
			t.Errorf("01.019 entry %+v: 01.007 address, no identity or not a wrap", f)
		}
		def := `void ` + f.Shim + `\(GuestContext \*ctx\)`
		if m := regexp.MustCompile(`^nps5_physsub_dtclamp_(\d+)$`).FindStringSubmatch(f.Shim); m != nil {
			def = `PS_DC_SHIM\(` + m[1] + `\)` // the dt clamp slots are defined through this macro
		}
		if !regexp.MustCompile(def).Match(src) {
			t.Errorf("shim %s is not defined in nps5_physsub.c", f.Shim)
		}
		cloth = cloth || (f.Shim == "nps5_physsub_cloth_step" && f.Addr == "0x10e08b0")
	}
	if !cloth {
		t.Error("ApCloth::Step (0x10e08b0) is not wrapped")
	}
	skip := false
	for _, p := range eu.Params {
		skip = skip || (p.Key == "physsub.cloth.skip_flag" && p.Value == "0x195")
	}
	if !skip {
		t.Error("physsub.cloth.skip_flag 0x195 missing")
	}
	raw, err := os.ReadFile("../../profiles/PPSA21567.json")
	if err != nil {
		t.Fatal(err)
	}
	if !regexp.MustCompile(`"-hle-replace",\s*"profiles/funcrepl/PPSA21567-physsub.json"`).Match(raw) {
		t.Error("profiles/PPSA21567.json does not load the 01.019 physsub table")
	}
}

// The texture-name crash guard (1c7e4fd; NULL name on rare level transitions) wraps a 26-byte std::function invoker that
// 01.019 carries byte-identical (same size and SHA-256 as 01.007, new address): the 01.019 entry must be that same function.
func TestPhyssubTable0119TexnameGuardIsThe0107Function(t *testing.T) {
	type fn struct {
		Name, Addr, Shim, Sha256 string
		Size                     int
		Wrap                     bool
	}
	load := func(p string) []fn {
		raw, err := os.ReadFile(p)
		if err != nil {
			t.Fatal(err)
		}
		var x struct {
			Funcs []fn `json:"funcs"`
		}
		if err := json.Unmarshal(raw, &x); err != nil {
			t.Fatal(err)
		}
		return x.Funcs
	}
	pick := func(fs []fn) *fn {
		for i := range fs {
			if fs[i].Shim == "nps5_astro_texname_guard" {
				return &fs[i]
			}
		}
		return nil
	}
	old, eu := pick(load("../../profiles/funcrepl/PPSA21564-physsub.json")), pick(load("../../profiles/funcrepl/PPSA21567-physsub.json"))
	if old == nil || eu == nil {
		t.Fatalf("texname guard entry missing (01.007 %v, 01.019 %v)", old != nil, eu != nil)
	}
	if eu.Sha256 != old.Sha256 || eu.Size != old.Size || !eu.Wrap || eu.Addr == old.Addr || eu.Addr != "0x70081d0" {
		t.Errorf("01.019 texname guard %+v is not the 01.007 function %+v at its 01.019 address", *eu, *old)
	}
}

// The 01.019 physics wraps (re-found in the 01.019 executable by instruction shape + call graph, two confirmations per function; none is at a
// 01.007 address). Every physics shim the 01.007 table binds has a 01.019 entry on the same shim, so the same switches drive both builds.
// Struct offsets that moved in 01.019 are pinned here: the world lock field (0x608 -> 0x690: `mov esi, 0x690; add rsi, [world+8]` in the world
// step and in its caller) and the SuspentionBridge node vector (0x988 -> 0x908). The inner-split params (physsub.inner.*) are left out on
// purpose: the 01.019 world step calls one more function after the second simulation and after the particle collide, which the inner drain does
// not model, so NPS5_PHYS_SUBSTEP_INNER=1 must fall back to the whole-step split there (the runtime does that when a param is missing).
func TestPhyssubTable0119Physics(t *testing.T) {
	type tab struct {
		Funcs []struct {
			Name, Addr, Shim, Sha256 string
			Size                     int
			Wrap                     bool
		} `json:"funcs"`
		Params []struct{ Key, Value string } `json:"params"`
	}
	load := func(p string) tab {
		raw, err := os.ReadFile(p)
		if err != nil {
			t.Fatal(err)
		}
		var x tab
		if err := json.Unmarshal(raw, &x); err != nil {
			t.Fatal(err)
		}
		return x
	}
	old, eu := load("../../profiles/funcrepl/PPSA21564-physsub.json"), load("../../profiles/funcrepl/PPSA21567-physsub.json")
	want := map[string]string{
		"nps5_physsub_world_step":    "0xa32d50",
		"nps5_physsub_attach_step":   "0xa0c3a0",
		"nps5_physsub_sim_step":      "0xa32240",
		"nps5_physsub_pcollide_step": "0xa98720",
		"nps5_physsub_spring_step_a": "0x5a999a0",
		"nps5_physsub_spring_step_b": "0x4da7500",
		"nps5_physsub_dtclamp_0":     "0x5364620",
		"nps5_physsub_dtclamp_1":     "0x222d280",
		"nps5_physsub_dtclamp_2":     "0x10f9420",
		"nps5_physsub_dtclamp_3":     "0x10fc110",
		"nps5_physsub_dtclamp_4":     "0x110d070",
		"nps5_physsub_dtclamp_5":     "0x1102250",
		"nps5_physsub_pupdate_step":  "0xaaa390", // 01.019 only: the world step's new particle-system update call
	}
	euBy, addrs := map[string]string{}, map[string]bool{}
	for _, f := range eu.Funcs {
		if addrs[f.Addr] {
			t.Errorf("01.019 address %s wrapped twice", f.Addr)
		}
		addrs[f.Addr] = true
		if _, dup := euBy[f.Shim]; dup {
			t.Errorf("01.019 shim %s bound twice", f.Shim)
		}
		euBy[f.Shim] = f.Addr
	}
	for shim, addr := range want {
		if euBy[shim] != addr {
			t.Errorf("01.019 %s at %q, want %s", shim, euBy[shim], addr)
		}
	}
	// same switches as 01.007: every physsub shim of the 01.007 table is bound in the 01.019 table too
	for _, f := range old.Funcs {
		if regexp.MustCompile(`^nps5_physsub_`).MatchString(f.Shim) && euBy[f.Shim] == "" {
			t.Errorf("01.007 binds %s (%s) but the 01.019 table has no entry for it", f.Shim, f.Name)
		}
	}
	par := map[string]string{}
	for _, p := range eu.Params {
		if _, dup := par[p.Key]; dup {
			t.Errorf("01.019 param %s listed twice", p.Key)
		}
		par[p.Key] = p.Value
	}
	for k, v := range map[string]string{
		"physsub.cloth.skip_flag": "0x195", "physsub.spring.a.nodes": "0x5e0", "physsub.spring.b.nodes": "0x908",
		"physsub.spring.stride": "0xc0", "physsub.spring.pos": "0x10", "physsub.spring.vel": "0x70", "physsub.spring.fixed": "0x4",
		"physsub.world.stepdt": "0x240", "physsub.world.lock_obj": "0x8", "physsub.world.lock_field": "0x690",
		"physsub.world.lock_var": "0x8", "physsub.world.engine": "0x30", "physsub.engine.solver_dt": "0x560",
	} {
		if par[k] != v {
			t.Errorf("01.019 param %s = %q, want %s", k, par[k], v)
		}
	}
	oldPar := map[string]string{}
	for _, p := range old.Params {
		oldPar[p.Key] = p.Value
	}
	// the inner split (opt-in, as on 01.007): the nine consumer params at their 01.019 values, plus the two the
	// particle-system update needs (01.019 only; the runtime refuses the inner split when its wrap is bound without them)
	for k, v := range map[string]string{
		"physsub.inner.trigger_fn": "0xf29040", "physsub.inner.contact_fn": "0xf29770", "physsub.inner.contacts": "0x220",
		"physsub.inner.pinfo_fn": "0xe98f90", "physsub.inner.particles": "0x88", "physsub.inner.pinfo_obj": "0x8",
		"physsub.inner.pinfo_flag": "0x668", "physsub.inner.cfg": "0x18", "physsub.inner.cfg_pcollide": "0xcb",
		"physsub.inner.pupd_list": "0xd0", "physsub.inner.pupd_count": "0xd8",
	} {
		if par[k] != v {
			t.Errorf("01.019 param %s = %q, want %s", k, par[k], v)
		}
	}
	for k := range par {
		if _, ok := oldPar[k]; !ok && k != "physsub.inner.pupd_list" && k != "physsub.inner.pupd_count" &&
			!regexp.MustCompile(`^physsub\.dtclamp\.(addr|hz)\.\d+$`).MatchString(k) { // 01.019-only auto dt clamp slots: TestPhyssubTable0119AutoDtclamp
			t.Errorf("01.019 param %s has no 01.007 counterpart", k)
		}
	}
	for k := range oldPar {
		if regexp.MustCompile(`^physsub\.inner\.`).MatchString(k) && par[k] == "" {
			t.Errorf("01.007 inner param %s has no 01.019 value", k)
		}
	}
	// 01.007 has no particle-system update call in its world step: no wrap, no params
	for _, f := range old.Funcs {
		if f.Shim == "nps5_physsub_pupdate_step" {
			t.Error("01.007 table binds the particle-system update")
		}
	}
	if oldPar["physsub.inner.pupd_list"] != "" || oldPar["physsub.inner.pupd_count"] != "" {
		t.Error("01.007 table has particle-system update params")
	}
	// the profile turns the same two switches on as 01.007, and the dt clamp it selects has its wraps
	for _, id := range []string{"PPSA21564", "PPSA21567"} {
		raw, err := os.ReadFile("../../profiles/" + id + ".json")
		if err != nil {
			t.Fatal(err)
		}
		var p struct {
			Env map[string]string `json:"env"`
		}
		if err := json.Unmarshal(raw, &p); err != nil {
			t.Fatal(err)
		}
		// "all" first (the named slots); 01.019 adds its own auto slots by name (TestPhyssubProfileAutoDtclampGated)
		if p.Env["NPS5_PHYS_SUBSTEP_WORLD_CLAMP"] != "1" || strings.Split(p.Env["NPS5_PHYS_DTCLAMP_OBJ"], ",")[0] != "all" {
			t.Errorf("%s env %v: want NPS5_PHYS_SUBSTEP_WORLD_CLAMP=1 and NPS5_PHYS_DTCLAMP_OBJ=all[,a<hex>...]", id, p.Env)
		}
	}
}

// The 01.019 auto dt clamp slots (nps5_physsub_dtclamp_8..39): per-object updates found by the counting probe that take the frame dt in xmm0
// and are not in the named set. Each wrap must carry its slot's params (physsub.dtclamp.addr.<k> = its own address, physsub.dtclamp.hz.<k>
// in 5..240), the shim must exist, and no address may be wrapped twice. They stay OFF unless NPS5_PHYS_DTCLAMP_OBJ names them (a<hex addr>),
// so the profile's "all" (named slots only) does not change behaviour.
func TestPhyssubTable0119AutoDtclamp(t *testing.T) {
	shims, err := os.ReadFile("../runtime/modules/libSceAnyPS5/nps5_physprobe_shims.h")
	if err != nil {
		t.Fatal(err)
	}
	raw, err := os.ReadFile("../../profiles/funcrepl/PPSA21567-physsub.json")
	if err != nil {
		t.Fatal(err)
	}
	var tab struct {
		Funcs []struct {
			Name, Addr, Shim, Sha256 string
			Size                     int
			Wrap                     bool
		} `json:"funcs"`
		Params []struct{ Key, Value string } `json:"params"`
	}
	if err := json.Unmarshal(raw, &tab); err != nil {
		t.Fatal(err)
	}
	par := map[string]string{}
	for _, p := range tab.Params {
		par[p.Key] = p.Value
	}
	seen, auto := map[string]bool{}, 0
	re := regexp.MustCompile(`^nps5_physsub_dtclamp_(\d+)$`)
	for _, f := range tab.Funcs {
		if seen[f.Addr] {
			t.Errorf("address %s wrapped twice", f.Addr)
		}
		seen[f.Addr] = true
		m := re.FindStringSubmatch(f.Shim)
		if m == nil {
			continue
		}
		n, _ := strconv.Atoi(m[1])
		if n < 8 {
			continue
		}
		auto++
		if n > 39 {
			t.Errorf("%s: auto slot %d beyond PS_DC_SLOTS", f.Name, n)
		}
		k := strconv.Itoa(n - 8)
		if par["physsub.dtclamp.addr."+k] != f.Addr {
			t.Errorf("%s (%s): physsub.dtclamp.addr.%s = %q, want its own address", f.Name, f.Shim, k, par["physsub.dtclamp.addr."+k])
		}
		if hz, err := strconv.Atoi(par["physsub.dtclamp.hz."+k]); err != nil || hz < 5 || hz > 240 {
			t.Errorf("%s: physsub.dtclamp.hz.%s = %q, want 5..240", f.Name, k, par["physsub.dtclamp.hz."+k])
		}
		if f.Name != "dtclamp auto a"+f.Addr[2:] {
			t.Errorf("%s: name must be \"dtclamp auto a<hex addr>\" (the selector name the runtime gives the slot)", f.Name)
		}
		if !f.Wrap || len(f.Sha256) != 64 || f.Size <= 0 {
			t.Errorf("%s: not a sha-checked wrap", f.Name)
		}
		if !regexp.MustCompile(`PS_DC_SHIM\(` + m[1] + `\)`).Match(shims) {
			t.Errorf("shim %s is not defined", f.Shim)
		}
	}
	for k := range par {
		if m := regexp.MustCompile(`^physsub\.dtclamp\.addr\.(\d+)$`).FindStringSubmatch(k); m != nil {
			n, _ := strconv.Atoi(m[1])
			if n >= auto {
				t.Errorf("param %s has no wrap entry (slots must be dense from 0)", k)
			}
		}
	}
	if auto == 0 {
		t.Error("no auto dt clamp slot in the 01.019 table")
	}
}

// v1.4.7 hair fix (USER-confirmed 12-03, release_play_bigset019_9): the 01.019 profile selects six of the auto dt clamp slots by name
// (skin component update pairs, the hair attachment update, the generic model sub-update). The selection is profile-gated: every name the
// 01.019 profile adds after "all" must be an auto slot wrap of the 01.019 table (else the runtime ignores it with a warning and the fix is
// silently lost), and no other profile may name an auto slot of another build: a name another profile selects must be an auto slot
// param (physsub.dtclamp.addr.<k>) of the table that profile itself loads (PPSA01325 01.905.000: its grass mover, prphys 2026-12-04).
func TestPhyssubProfileAutoDtclampGated(t *testing.T) {
	want := []string{"a4502f90", "a4502150", "a454d6f0", "a454cb30", "a451d4c0", "a109bb60"}
	env := func(id string) string {
		raw, err := os.ReadFile("../../profiles/" + id + ".json")
		if err != nil {
			t.Fatal(err)
		}
		var p struct {
			Env map[string]string `json:"env"`
		}
		if err := json.Unmarshal(raw, &p); err != nil {
			t.Fatal(err)
		}
		return p.Env["NPS5_PHYS_DTCLAMP_OBJ"]
	}
	raw, err := os.ReadFile("../../profiles/funcrepl/PPSA21567-physsub.json")
	if err != nil {
		t.Fatal(err)
	}
	var tab struct {
		Funcs []struct{ Name, Addr, Shim string } `json:"funcs"`
	}
	if err := json.Unmarshal(raw, &tab); err != nil {
		t.Fatal(err)
	}
	auto := map[string]bool{}
	for _, f := range tab.Funcs {
		if strings.HasPrefix(f.Name, "dtclamp auto ") {
			auto[strings.TrimPrefix(f.Name, "dtclamp auto ")] = true
		}
	}
	items := strings.Split(env("PPSA21567"), ",")
	if items[0] != "all" {
		t.Fatalf("PPSA21567 NPS5_PHYS_DTCLAMP_OBJ=%q: want \"all\" first", env("PPSA21567"))
	}
	got := map[string]bool{}
	for _, n := range items[1:] {
		if !auto[n] {
			t.Errorf("PPSA21567 selects %q, which is not an auto dt clamp slot of profiles/funcrepl/PPSA21567-physsub.json", n)
		}
		if got[n] {
			t.Errorf("PPSA21567 selects %q twice", n)
		}
		got[n] = true
	}
	for _, n := range want {
		if !got[n] {
			t.Errorf("PPSA21567 lost the hair-fix slot %s", n)
		}
	}
	if len(got) != len(want) {
		t.Errorf("PPSA21567 selects %d auto slots, the USER-confirmed set has %d (a new slot needs its own playtest)", len(got), len(want))
	}
	ents, err := os.ReadDir("../../profiles")
	if err != nil {
		t.Fatal(err)
	}
	for _, e := range ents {
		id := strings.TrimSuffix(e.Name(), ".json")
		if e.IsDir() || id == e.Name() || id == "PPSA21567" {
			continue
		}
		own := ownAutoSlots(t, "../../profiles/"+e.Name())
		for _, n := range strings.Split(env(id), ",") {
			if regexp.MustCompile(`^a[0-9a-f]+$`).MatchString(n) && !own[n] {
				t.Errorf("%s selects the auto slot name %q, which its own table does not define (another build's guest address)", id, n)
			}
		}
	}
}

// ownAutoSlots: the auto dt clamp slot names ("a<hex>" of each physsub.dtclamp.addr.<k> param) of the -hle-replace table a profile loads.
func ownAutoSlots(t *testing.T, profile string) map[string]bool {
	t.Helper()
	raw, err := os.ReadFile(profile)
	if err != nil {
		t.Fatal(err)
	}
	var p struct {
		Translate struct{ Args []string } `json:"translate"`
	}
	if err := json.Unmarshal(raw, &p); err != nil {
		t.Fatal(err)
	}
	out := map[string]bool{}
	for i, a := range p.Translate.Args {
		if a != "-hle-replace" || i+1 >= len(p.Translate.Args) {
			continue
		}
		for _, path := range ReplacementFiles(p.Translate.Args[i+1]) { // one table or a comma list
			raw, err := os.ReadFile("../../" + path)
			if err != nil {
				t.Fatal(err)
			}
			var tab struct {
				Params []struct{ Key, Value string } `json:"params"`
			}
			if err := json.Unmarshal(raw, &tab); err != nil {
				t.Fatal(err)
			}
			for _, x := range tab.Params {
				if strings.HasPrefix(x.Key, "physsub.dtclamp.addr.") {
					out["a"+strings.TrimPrefix(strings.ToLower(x.Value), "0x")] = true
				}
			}
		}
	}
	return out
}
