package emitter

import (
	"encoding/json"
	"os"
	"slices"
	"strings"
	"testing"
)

// PPSA34056 (01.000.000): the [ryfog] table wraps the one shader-request job factory of the scattering calculate_volume
// shader (one caller, in the scattering shader-set builder) so that the runtime word NPS5_RY_FOG_INJECT can rewrite the
// request's define list before the guest factory copies it (nps5_ryfog.c); with the word off the shim runs the translated
// factory untouched. One entry, digest + size, a wrap; the profile loads it as the second table of its -hle-replace list.
func TestRyFogTablePPSA34056(t *testing.T) {
	set, err := LoadReplacementFile("../../profiles/funcrepl/PPSA34056-fog.json")
	if err != nil {
		t.Fatal(err)
	}
	if len(set.Funcs) != 1 || len(set.VTableChecks) != 0 || len(set.Params) != 0 {
		t.Fatalf("table: %d funcs, %d vtable checks, %d params; want exactly one function", len(set.Funcs), len(set.VTableChecks), len(set.Params))
	}
	f := set.Funcs[0]
	if f.Addr != 0x10a0f70 || f.Size != 230 || !f.Wrap || f.Shim != "nps5_ryfog_calc_job" ||
		f.SHA256 != "466ca8c588b4049570713d4bc62f5544e919b5c9f4af69e45ca433db8f7453ae" {
		t.Errorf("entry %+v", f)
	}
	src, err := os.ReadFile("../runtime/modules/libSceAnyPS5/nps5_ryfog.c")
	if err != nil {
		t.Fatal(err)
	}
	if !strings.Contains(string(src), "void "+f.Shim+"(GuestContext *ctx)") {
		t.Errorf("shim %s is not defined in the runtime", f.Shim)
	}
	if !strings.Contains(string(src), `nps5_repl_wrap_body("`+f.Shim+`"`) {
		t.Errorf("shim %s does not reach its own wrapped body", f.Shim)
	}
	var prof struct {
		Translate struct{ Args []string }
	}
	raw, err := os.ReadFile("../../profiles/PPSA34056.json")
	if err != nil {
		t.Fatal(err)
	}
	if err := json.Unmarshal(raw, &prof); err != nil {
		t.Fatal(err)
	}
	i := slices.Index(prof.Translate.Args, "-hle-replace")
	if i < 0 || i+1 >= len(prof.Translate.Args) {
		t.Fatal("profiles/PPSA34056.json has no -hle-replace")
	}
	files := ReplacementFiles(prof.Translate.Args[i+1])
	if !slices.Equal(files, []string{"profiles/funcrepl/PPSA34056-vp9.json", "profiles/funcrepl/PPSA34056-fog.json"}) {
		t.Errorf("profile tables %v, want the vp9 table then the fog table", files)
	}
	// the two tables of the title never bind the same function
	vp9, err := LoadReplacementFile("../../profiles/funcrepl/PPSA34056-vp9.json")
	if err != nil {
		t.Fatal(err)
	}
	for _, g := range vp9.Funcs {
		if g.Addr == f.Addr {
			t.Errorf("0x%x is in both tables", f.Addr)
		}
	}
}

// Two tables applied one after the other (an -hle-replace list): both sets bind, the wraps and params of both reach
// funcrepl_params.c's tables, and a function the first table bound cannot be bound by the second.
func TestTwoReplacementTables(t *testing.T) {
	set, fns := replTestSet()
	first := &ReplacementSet{Name: "first", Funcs: set.Funcs[:2], VTableChecks: set.VTableChecks[:1], Params: set.Params}
	second := &ReplacementSet{Name: "second", Funcs: []Replacement{set.Funcs[2]}}
	second.Funcs[0].Wrap = true
	e := replTestEmitter(fns, []uint64{0x1100, 0x1200}, []uint64{0x1000, 0x1100, 0x1200})
	if _, err := e.ApplyReplacements(first, false); err != nil {
		t.Fatal(err)
	}
	if _, err := e.ApplyReplacements(second, false); err != nil {
		t.Fatal(err)
	}
	if len(e.shimMap) != 3 || len(e.wrapMap) != 1 || e.wrapMap[0x1200+replBias] != set.Funcs[2].Shim || len(e.replParams) != 2 ||
		len(e.ReplReports()) != 2 {
		t.Fatalf("shims %v wraps %v params %v reports %d", e.shimMap, e.wrapMap, e.replParams, len(e.ReplReports()))
	}
	again := &ReplacementSet{Name: "again", Funcs: []Replacement{set.Funcs[0]}}
	if _, err := e.ApplyReplacements(again, false); err == nil || !strings.Contains(err.Error(), "already bound") {
		t.Errorf("a function bound by an earlier table: err %v, want 'already bound'", err)
	}
}

func TestReplacementFilesList(t *testing.T) {
	cases := map[string][]string{
		"":                   nil,
		"a.json":             {"a.json"},
		"a.json,b.json":      {"a.json", "b.json"},
		" a.json , ,b.json,": {"a.json", "b.json"},
		",":                  nil,
	}
	for in, want := range cases {
		if got := ReplacementFiles(in); !slices.Equal(got, want) {
			t.Errorf("ReplacementFiles(%q) = %v, want %v", in, got, want)
		}
	}
}
