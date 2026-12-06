package emitter

import (
	"os"
	"os/exec"
	"path/filepath"
	"strconv"
	"strings"
	"testing"

	"ps4-recomp/pkg/lifter"
)

// Start-time data sites ("data32" with at_start): a size table the game reads while it starts, so the
// runtime writes the chosen option's words after the image is loaded and before the guest's entry.
var startImg = map[uint64][]byte{
	// {u32 width[2], u32 height[2]} = {1920, 2432}, {1080, 1368}
	0x7200: {0x80, 0x07, 0, 0, 0x80, 0x09, 0, 0, 0x38, 0x04, 0, 0, 0x58, 0x05, 0, 0},
}

func startTestPatch() Patch {
	return Patch{Key: "upscaling", Title: "Upscaling", Description: "d", DefaultOption: "off", Env: "NPS5_TEST_UPSCALING",
		Options: []PatchOption{{Name: "off", Label: "Off"}, {Name: "p720", Label: "720p"}},
		Sites: []PatchSite{
			{Addr: "0x7200", Bytes: "80070000", Op: PatchData32, AtStart: true, Values: []string{"keep", "1280"}},
			{Addr: "0x7208", Bytes: "38040000", Op: PatchData32, AtStart: true, Values: []string{"keep", "720"}},
		}}
}

func startEmitter(t *testing.T, p Patch) (*AsmEmitter, error) {
	t.Helper()
	e := replTestEmitter(startImg, nil, nil)
	e.lifter = lifter.NewArm64LifterMode(nil, lifter.AddrBase)
	prof := &PatchProfile{TitleID: "TEST00001", Builds: []PatchBuild{{Version: "01.019", Patches: []Patch{p}}}}
	_, err := applyChoice(e, prof, startImg)
	return e, err
}

func TestPatchStartDataBinds(t *testing.T) {
	e, err := startEmitter(t, startTestPatch())
	if err != nil {
		t.Fatal(err)
	}
	d := e.patch.sites[0x7200+replBias]
	if d.kind != lifter.PatchValueData32 || !d.atStart || d.own != 1920 || d.vals[0] != lifter.PatchOverrideKeep || d.vals[1] != 1280 {
		t.Errorf("site %+v", d)
	}
	if err := e.CheckPatchSites(); err != nil {
		t.Errorf("a data site has no instruction to lower: %v", err)
	}
	c := e.patch.tableC()
	// kind 5 = written before the guest starts; the build's own word follows the options
	for _, w := range []string{"{0, 5, 0x", "{1, 5, 0x", "vals_0_0[] = {0xffffffffffffffffull, 0x500ull, 0x780ull};", "vals_0_1[] = {0xffffffffffffffffull, 0x2d0ull, 0x438ull};"} {
		if !strings.Contains(c, w) {
			t.Errorf("table lacks %q:\n%s", w, c)
		}
	}
	// A live data32 site (no at_start) keeps kind 3: the render-scale runtime owns it.
	p := startTestPatch()
	p.Sites[0].AtStart = false
	if e, err = startEmitter(t, p); err != nil || !strings.Contains(e.patch.tableC(), "{0, 3, 0x") || !strings.Contains(e.patch.tableC(), "{1, 5, 0x") {
		t.Errorf("mixed kinds: %v", err)
	}
	// Refusals: at_start on a code site; no option keeps the game; a word that is not the build's.
	liveP := liveTestPatch()
	liveP.Sites[0].AtStart = true
	le := replTestEmitter(liveImg, nil, nil)
	le.lifter = lifter.NewArm64LifterMode(nil, lifter.AddrBase)
	if _, err := applyChoice(le, &PatchProfile{TitleID: "TEST00001", Builds: []PatchBuild{{Version: "01.007", Patches: []Patch{liveP}}}}, liveImg); err == nil ||
		!strings.Contains(err.Error(), "at_start") {
		t.Errorf("at_start on an override site: %v", err)
	}
	for i, f := range []func(p *Patch){
		func(p *Patch) { p.Sites[0].Values = []string{"1600", "1280"} },
		func(p *Patch) { p.Sites[1].Bytes = "39040000" },
		func(p *Patch) { p.Sites[1].Addr = "0x720a" },
	} {
		p := startTestPatch()
		f(&p)
		if _, err := startEmitter(t, p); err == nil {
			t.Errorf("bad profile %d was accepted", i)
		}
	}
}

// The generated table with the runtime: the chosen option's words are in the (read-only) image before the guest starts,
// "keep" leaves the game's words, a word that is neither the build's nor the option's refuses the whole setting.
func TestPatchStartDataWithRuntime(t *testing.T) {
	if _, err := exec.LookPath("clang"); err != nil {
		t.Skip("clang not found")
	}
	e, err := startEmitter(t, startTestPatch())
	if err != nil {
		t.Fatal(err)
	}
	dir := t.TempDir()
	table, err := e.WritePatchTable(dir)
	if err != nil || table == "" {
		t.Fatal(err)
	}
	main := filepath.Join(dir, "main.c")
	code := `#include "nps5_mem.h"
#include "nps5_patches.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
Nps5Arena g_nps5_arena;
int nps5_patchdata_apply(uint8_t *bias, uint64_t guest_lo, uint64_t guest_hi);
void nps5_patchdata_start(void);
#define CHECK(c) do { if (!(c)) { printf("line %d: %s\n", __LINE__, #c); return 1; } checks++; } while (0)
int main(int argc, char **argv) {
  int checks = 0;
  setvbuf(stdout, NULL, _IONBF, 0);
  const uint64_t site = nps5_choices_desc(0)->values[0].site; /* guest address of width[0] */
  const size_t len = 1 << 23;
  uint8_t *img = mmap(NULL, len, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
  CHECK(img != MAP_FAILED && site + 16 < len);
  uint32_t t[4] = {1920, 2432, 1080, 1368};
  if (!strcmp(argv[2], "foreign")) t[2] = 1081;
  memcpy(img + site, t, sizeof t);
  CHECK(mprotect(img, len, PROT_READ) == 0); /* constant data of the image */
  nps5_patches_resolve();
  CHECK(nps5_choices_get(0) == atoi(argv[1]));
  memcpy(t, img + site, sizeof t);
  CHECK(t[0] == 1920 && t[2] != 720); /* resolving alone writes nothing: the image is not loaded yet */
  g_nps5_arena.bias = img; g_nps5_arena.guest_lo = 0x1000; g_nps5_arena.guest_hi = len;
  if (!strcmp(argv[2], "outside")) g_nps5_arena.guest_hi = site + 2;
  nps5_patchdata_start();
  memcpy(t, img + site, sizeof t);
  printf("words %u %u %u %u\n", t[0], t[1], t[2], t[3]);
  nps5_patchdata_start(); /* once */
  if (strcmp(argv[2], "outside")) CHECK(nps5_patchdata_apply(img, 0x1000, len) == (strcmp(argv[2], "foreign") ? 0 : -1));
  uint32_t u[4]; memcpy(u, img + site, sizeof u);
  CHECK(!memcmp(t, u, sizeof t)); /* a second apply finds the option's words and changes nothing */
  img[0] = 1; /* the page is read-only again: this must fault unless nothing was protected */
  printf("ok %d\n", checks);
  return 0; }`
	if err := os.WriteFile(main, []byte(code), 0o644); err != nil {
		t.Fatal(err)
	}
	core := filepath.Join("..", "runtime", "core")
	bin := filepath.Join(dir, "t")
	if out, err := exec.Command("clang", "-Wall", "-Werror", "-I"+core, main, table, filepath.Join(core, "nps5_patches.c"), filepath.Join(core, "nps5_patchdata.c"),
		"-o", bin).CombinedOutput(); err != nil {
		t.Fatalf("clang: %v\n%s", err, out)
	}
	// A table word whose site is not 4-byte aligned (the profile loader refuses one; the runtime refuses it too): the same table with
	// the second site moved by 2 is compiled into a second program.
	tsrc, err := os.ReadFile(table)
	if err != nil {
		t.Fatal(err)
	}
	from, to := "0x"+strconv.FormatUint(0x7208+replBias, 16), "0x"+strconv.FormatUint(0x720a+replBias, 16)
	if !strings.Contains(string(tsrc), from) {
		t.Fatalf("table lacks %s", from)
	}
	utable := filepath.Join(dir, "unaligned_table.c")
	if err := os.WriteFile(utable, []byte(strings.Replace(string(tsrc), from, to, 1)), 0o644); err != nil {
		t.Fatal(err)
	}
	ubin := filepath.Join(dir, "tu")
	if out, err := exec.Command("clang", "-Wall", "-Werror", "-I"+core, main, utable, filepath.Join(core, "nps5_patches.c"), filepath.Join(core, "nps5_patchdata.c"),
		"-o", ubin).CombinedOutput(); err != nil {
		t.Fatalf("clang: %v\n%s", err, out)
	}
	ucmd := exec.Command(ubin, "1", "plain")
	ucmd.Env = append(os.Environ(), "NPS5_TEST_UPSCALING=p720")
	uout, _ := ucmd.CombinedOutput()
	if s := string(uout); !strings.Contains(s, "is not 4-byte aligned: nothing written") || !strings.Contains(s, "words 1920 2432 1080 1368") {
		t.Errorf("unaligned site was not refused:\n%s", s)
	}
	for _, m := range []struct {
		env, mode string
		opt       int
		words     string
		log       string
		fault     bool
	}{
		{"", "plain", 0, "words 1920 2432 1080 1368", "", true},
		{"p720", "plain", 1, "words 1280 2432 720 1368", "2 table words set before the game starts (p720; first guest 0x" + strconv.FormatUint(0x7200+replBias, 16) + ": 1920 -> 1280)", true},
		{"p720", "foreign", 1, "words 1920 2432 1081 1368", "holds 1081, not 1080: nothing written", true},
		{"p720", "outside", 1, "words 1920 2432 1080 1368", "is outside the guest image: nothing written", true},
	} {
		cmd := exec.Command(bin, strconv.Itoa(m.opt), m.mode)
		cmd.Env = append(os.Environ(), "NPS5_TEST_UPSCALING="+m.env)
		out, err := cmd.CombinedOutput()
		s := string(out)
		if !strings.Contains(s, m.words) || (m.log != "" && !strings.Contains(s, m.log)) || (m.log == "" && strings.Contains(s, "table word")) {
			t.Errorf("%s/%s: want %q and %q:\n%s", m.env, m.mode, m.words, m.log, s)
		}
		// the final write to the read-only page must kill the program: the protection was restored
		if (err == nil) == m.fault || strings.Contains(s, "ok ") || strings.Contains(s, "line ") {
			t.Errorf("%s/%s: err %v:\n%s", m.env, m.mode, err, s)
		}
	}
}

// The 01.019 profile (PPSA21567): the 01.007 Upscaling and Render scale settings on the 01.019 build. Its per-level sizes
// are two tables {u32 width[5], u32 height[5], f32 width[5]} (01.007: constants in the two functions), so the size sites
// are start-time data words; the selector and getter overrides are the 01.007 instructions at their 01.019 addresses.
// The two 01.019 upscaling options added for the edge-shimmer fix: gameres720 = 720p size tables, no KYTY_METALFX (the game's own
// temporal resolve) and the Kyty sharpen of that pass's output (KYTY_SHARPEN=cas:<strength>), the default since v1.4.9 (USER
// 2026-12-06); metalfx720t = KYTY_METALFX=temporal. 01.007 (PPSA21564) keeps its three options and its metalfx720 default.
func TestShippedProfile0119UpscalingGameResAndTemporal(t *testing.T) {
	load := func(id string) *Patch {
		p, err := LoadPatchProfile(filepath.Join("..", "..", "profiles", "patches", id+".json"))
		if err != nil {
			t.Fatal(err)
		}
		for i := range p.Builds[0].Patches {
			if p.Builds[0].Patches[i].Key == "upscaling" {
				return &p.Builds[0].Patches[i]
			}
		}
		t.Fatalf("%s: no upscaling patch", id)
		return nil
	}
	up := load("PPSA21567")
	def, err := checkPatchOptions(up)
	if err != nil || def != 3 || up.DefaultOption != "gameres720" {
		t.Fatalf("default option %q (%d) %v: must be gameres720 (v1.4.9)", up.DefaultOption, def, err)
	}
	want := map[string]map[string]string{
		"off":         {},
		"metalfx900":  {"KYTY_METALFX": "spatial", "NPS5_ASTRO_DYNRES": "fixed"},
		"metalfx720":  {"KYTY_METALFX": "spatial", "NPS5_ASTRO_DYNRES": "fixed"},
		"gameres720":  {"KYTY_SHARPEN": "cas:0.8", "NPS5_ASTRO_DYNRES": "fixed"},
		"metalfx720t": {"KYTY_METALFX": "temporal", "NPS5_ASTRO_DYNRES": "fixed"},
	}
	if len(up.Options) != len(want) {
		t.Fatalf("%d options", len(up.Options))
	}
	for _, o := range up.Options {
		w, ok := want[o.Name]
		if !ok || len(o.Setenv) != len(w) {
			t.Errorf("option %s setenv %v, want %v", o.Name, o.Setenv, w)
			continue
		}
		for k, v := range w {
			if o.Setenv[k] != v {
				t.Errorf("option %s %s=%q want %q", o.Name, k, o.Setenv[k], v)
			}
		}
	}
	// size sites: one value per option; the two new 720p options carry exactly the metalfx720 values, off keeps the game
	for _, s := range up.Sites {
		if len(s.Values) != len(up.Options) || s.Values[0] != "keep" || s.Values[2] != s.Values[3] || s.Values[2] != s.Values[4] {
			t.Errorf("site %s values %v", s.Addr, s.Values)
		}
	}
	// PPSA21564 (01.007) unchanged: three options, spatial, default metalfx720
	old := load("PPSA21564")
	if def, err := checkPatchOptions(old); err != nil || def != 2 || len(old.Options) != 3 || old.Options[2].Name != "metalfx720" {
		t.Errorf("PPSA21564 upscaling %+v %d %v", old.Options, def, err)
	}
	for _, o := range old.Options[1:] {
		if o.Setenv["KYTY_METALFX"] != "spatial" {
			t.Errorf("PPSA21564 option %s setenv %v", o.Name, o.Setenv)
		}
	}
}

func TestShippedProfile0119MetalFX(t *testing.T) {
	p, err := LoadPatchProfile(filepath.Join("..", "..", "profiles", "patches", "PPSA21567.json"))
	if err != nil {
		t.Fatal(err)
	}
	idx := map[string]int{}
	for i, x := range p.Builds[0].Patches {
		idx[x.Key] = i + 1
	}
	if idx["upscaling"] == 0 || idx["render_scale"] == 0 || idx["dynres"] == 0 {
		t.Fatalf("settings %v", idx)
	}
	// the MetalFX options lock the dynamic resolution through the environment: upscaling must be resolved before dynres
	if idx["upscaling"] > idx["dynres"] {
		t.Error("upscaling must come before dynres (its options set NPS5_ASTRO_DYNRES)")
	}
	up, rs := &p.Builds[0].Patches[idx["upscaling"]-1], &p.Builds[0].Patches[idx["render_scale"]-1]
	// defaults: upscaling gameres720 since v1.4.9 (USER 2026-12-06; metalfx720 from v1.4.6 as on 01.007), render_scale auto
	if def, err := checkPatchOptions(up); err != nil || def != 3 || len(up.Options) != 5 || up.Options[0].Name != "off" || up.Options[1].Name != "metalfx900" ||
		up.Options[2].Name != "metalfx720" || up.Options[3].Name != "gameres720" || up.Options[4].Name != "metalfx720t" || up.Env != "NPS5_ASTRO_UPSCALING" || len(up.Options[0].Setenv) != 0 {
		t.Errorf("upscaling options %+v %d %v", up.Options, def, err)
	}
	for _, o := range up.Options[1:3] {
		if o.Setenv["KYTY_METALFX"] != "spatial" || o.Setenv["NPS5_ASTRO_DYNRES"] != "fixed" || o.Setenv["KYTY_ASTRO_TILE_GRID"] != "" {
			t.Errorf("option %s setenv %v (the tile grid is a table word here, not the GPU backend's 01.007 writer)", o.Name, o.Setenv)
		}
	}
	if def, err := checkPatchOptions(rs); err != nil || def != 0 || len(rs.Options) != 3 || rs.Options[0].Name != "auto" || rs.Options[1].Name != "p540" ||
		rs.Options[2].Name != "p720" {
		t.Errorf("render_scale options %+v %d %v", rs.Options, def, err)
	}
	word := func(s PatchSite) uint64 {
		b, err := hexBytes(s.Bytes)
		if err != nil || len(b) != 4 {
			t.Fatalf("site %s bytes %q", s.Addr, s.Bytes)
		}
		return uint64(b[0]) | uint64(b[1])<<8 | uint64(b[2])<<16 | uint64(b[3])<<24
	}
	// upscaling: level 0 of both size tables (width, height, float width) and of the light-tile grid; "off" keeps the game
	got := map[string]int{}
	for _, s := range up.Sites {
		if s.Op != PatchData32 || !s.AtStart || s.Values[0] != "keep" {
			t.Errorf("upscaling site %s: %s at_start=%v %v", s.Addr, s.Op, s.AtStart, s.Values)
		}
		got[strconv.FormatUint(word(s), 10)+":"+strings.Join(s.Values[1:], ",")]++
	}
	for k, n := range map[string]int{"1920:1600,1280,1280,1280": 2, "1080:900,720,720,720": 2, "1156579328:1153957888,1151336448,1151336448,1151336448": 2, "68:57,45,45,45": 1, "120:100,80,80,80": 1} {
		if got[k] != n {
			t.Errorf("upscaling: %d sites %q, want %d (all %v)", got[k], k, n, got)
		}
	}
	if len(up.Sites) != 8 {
		t.Errorf("%d upscaling sites", len(up.Sites))
	}
	// render_scale: three overrides (level 0 until the runtime switches) + level 1 of the same tables; p720 keeps the game
	got = map[string]int{}
	nover := 0
	for _, s := range rs.Sites {
		if s.Values[2] != "keep" || s.Values[0] != s.Values[1] {
			t.Errorf("render_scale site %s values %v", s.Addr, s.Values)
		}
		switch s.Op {
		case PatchOverride:
			nover++
			if s.Values[0] != "0" || s.AtStart {
				t.Errorf("override %s %v", s.Addr, s.Values)
			}
		case PatchData32:
			if !s.AtStart {
				t.Errorf("render_scale data site %s must be written at start (the pipeline sets are built once)", s.Addr)
			}
			got[strconv.FormatUint(word(s), 10)+":"+s.Values[0]]++
		default:
			t.Errorf("site %s op %s", s.Addr, s.Op)
		}
	}
	for k, n := range map[string]int{"2432:960": 2, "1368:540": 2, "1159200768:1148190720": 2, "86:34": 1, "152:60": 1} {
		if got[k] != n {
			t.Errorf("render_scale: %d sites %q, want %d (all %v)", got[k], k, n, got)
		}
	}
	if nover != 3 || len(rs.Sites) != 11 {
		t.Errorf("%d overrides, %d sites", nover, len(rs.Sites))
	}
	// a level's words sit at the same index of each array of one table: width[i], height[i] = +20, float width[i] = +40
	old, err := LoadPatchProfile(filepath.Join("..", "..", "profiles", "patches", "PPSA21564.json"))
	if err != nil {
		t.Fatal(err)
	}
	oldAddr := map[string]bool{}
	for _, x := range old.Builds[0].Patches {
		for _, s := range x.Sites {
			oldAddr[s.Addr] = true
		}
	}
	for _, x := range []*Patch{up, rs} {
		for _, s := range x.Sites {
			a, err1 := strconv.ParseUint(strings.TrimPrefix(s.Addr, "0x"), 16, 64)
			fn, err2 := strconv.ParseUint(strings.TrimPrefix(s.Func, "0x"), 16, 64)
			if err1 != nil || err2 != nil || len(s.FuncSHA256) != 64 || a < fn || a >= fn+s.FuncSize || oldAddr[s.Addr] {
				t.Errorf("%s site %s: identity %q +%d, or a 01.007 address", x.Key, s.Addr, s.Func, s.FuncSize)
			}
		}
	}
}
