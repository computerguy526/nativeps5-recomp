// SPDX-License-Identifier: GPL-2.0-or-later

package pack

import (
	"os"
	"path/filepath"
	"reflect"
	"strings"
	"testing"
)

func writeProfile(t *testing.T, dir, name, body string) {
	t.Helper()
	p := filepath.Join(dir, name)
	if err := os.MkdirAll(filepath.Dir(p), 0o755); err != nil {
		t.Fatal(err)
	}
	if err := os.WriteFile(p, []byte(body), 0o644); err != nil {
		t.Fatal(err)
	}
}

func TestLoadProfileBase(t *testing.T) {
	repo := t.TempDir()
	dir := filepath.Join(repo, "profiles")
	writeProfile(t, dir, "engines/fam.json", `{"name":"fam","notes":["base note"],
		"translate":{"x87":"f64","exclude_module":["a"],"args":["-x"]},
		"env":{"A":"1","B":"base"}}`)
	writeProfile(t, dir, "TITLE1.json", `{"base":"fam","notes":["title note"],
		"translate":{"call_model":"flat","exclude_module":["b"],"args":["-y"]},
		"env":{"B":"title","C":"3"}}`)
	t.Setenv("NPS5_PROFILES", "")
	p, path, err := LoadProfile("", "TITLE1", repo)
	if err != nil {
		t.Fatal(err)
	}
	if !strings.HasSuffix(path, "TITLE1.json") {
		t.Fatalf("path %s", path)
	}
	if want := map[string]string{"A": "1", "B": "title", "C": "3"}; !reflect.DeepEqual(p.Env, want) {
		t.Fatalf("env %v, want %v", p.Env, want)
	}
	if p.Translate.X87 != "f64" || p.Translate.CallModel != "flat" || p.Translate.GPU != "anyps5" {
		t.Fatalf("translate %+v", p.Translate)
	}
	if !reflect.DeepEqual(p.Translate.ExcludeModule, []string{"a", "b"}) || !reflect.DeepEqual(p.Translate.Args, []string{"-x", "-y"}) {
		t.Fatalf("lists %v %v", p.Translate.ExcludeModule, p.Translate.Args)
	}
	if !reflect.DeepEqual(p.Notes, []string{"base note", "title note"}) {
		t.Fatalf("notes %v", p.Notes)
	}
	if p.Name != "fam" { // the title file has no name of its own: the base's stays
		t.Fatalf("name %q", p.Name)
	}
}

func TestLoadProfileBaseErrors(t *testing.T) {
	repo := t.TempDir()
	dir := filepath.Join(repo, "profiles")
	writeProfile(t, dir, "MISSING.json", `{"base":"nope"}`)
	writeProfile(t, dir, "engines/x.json", `{"base":"y"}`)
	writeProfile(t, dir, "engines/y.json", `{"base":"x"}`)
	writeProfile(t, dir, "LOOP.json", `{"base":"x"}`)
	writeProfile(t, dir, "BAD.json", `{"_unknown":1}`)
	t.Setenv("NPS5_PROFILES", "")
	for _, tc := range []struct{ id, want string }{
		{"MISSING", `base "nope" not found`},
		{"LOOP", "base chain deeper"},
		{"BAD", "unknown field"},
	} {
		if _, _, err := LoadProfile("", tc.id, repo); err == nil || !strings.Contains(err.Error(), tc.want) {
			t.Errorf("%s: err %v, want %q", tc.id, err, tc.want)
		}
	}
}

// The profiles shipped in the repository must load.
func TestRepoProfilesLoad(t *testing.T) {
	repo, err := filepath.Abs(filepath.Join("..", ".."))
	if err != nil {
		t.Fatal(err)
	}
	t.Setenv("NPS5_PROFILES", "")
	files, err := filepath.Glob(filepath.Join(repo, "profiles", "*.json"))
	if err != nil || len(files) == 0 {
		t.Fatalf("no profiles: %v", err)
	}
	for _, f := range files {
		if _, _, err := LoadProfile(f, "", repo); err != nil {
			t.Errorf("%s: %v", filepath.Base(f), err)
		}
	}
	p, _, err := LoadProfile("", "PPSA28997", repo)
	if err != nil {
		t.Fatal(err)
	}
	if p.Env["NPS5_VQ_RESERVED_UNCOMMITTED"] != "1" || p.Env["NPS5_AVPLAYER_CLOSE_CALLER_CTX"] != "1" {
		t.Fatalf("PPSA28997: base + title env not merged: %v", p.Env)
	}
	// The jump-complete event is this title's alone: the Unity base (and so the other Unity titles) does not set it.
	if p.Env["NPS5_AVPLAYER_JUMP_EVENT"] != "1" {
		t.Fatalf("PPSA28997: NPS5_AVPLAYER_JUMP_EVENT not in the title profile: %v", p.Env)
	}
	baseText, err := os.ReadFile(filepath.Join(repo, "profiles", "engines", "unity-ps5.json"))
	if err != nil {
		t.Fatal(err)
	}
	if strings.Contains(string(baseText), "\"NPS5_AVPLAYER_JUMP_EVENT\":") {
		t.Fatalf("unity-ps5 base sets NPS5_AVPLAYER_JUMP_EVENT: title-only until the other Unity title is checked")
	}
}

// TestSarosProfileLightFunctionQuality: the SAROS (PPSA07631) profile keeps the approved r.LightFunctionQuality=1 in its UE
// cvar list, next to the Nanite / ray tracing entries it already carried, and no entry is lost or doubled.
func TestSarosProfileLightFunctionQuality(t *testing.T) {
	repo, err := filepath.Abs(filepath.Join("..", ".."))
	if err != nil {
		t.Fatal(err)
	}
	t.Setenv("NPS5_PROFILES", "")
	p, _, err := LoadProfile("", "PPSA07631", repo)
	if err != nil {
		t.Fatal(err)
	}
	seen := map[string]int{}
	for _, kv := range strings.Split(p.Env["NPS5_UECVAR_SET"], ",") {
		seen[kv]++
	}
	for _, want := range []string{"r.LightFunctionQuality=1", "r.RayTracing.Enable=0", "r.Nanite.PersistentThreadsCulling=0",
		"r.Nanite.PrimShaderRasterization=0", "r.Nanite.MeshShaderRasterization=0"} {
		if seen[want] != 1 {
			t.Errorf("NPS5_UECVAR_SET: %q appears %d times, want 1 (%q)", want, seen[want], p.Env["NPS5_UECVAR_SET"])
		}
	}
}

// TestSarosProfileHandShaderStack: the SAROS (PPSA07631) profile carries the three switches the runners used to pass by hand
// (hand shaders, Nanite raw raster parameters, shader-bundle compaction), and no other title's profile sets them.
func TestSarosProfileHandShaderStack(t *testing.T) {
	repo, err := filepath.Abs(filepath.Join("..", ".."))
	if err != nil {
		t.Fatal(err)
	}
	t.Setenv("NPS5_PROFILES", "")
	keys := []string{"KYTY_SAROS_HANDSHADERS", "KYTY_SAROS_NANITE_RAW", "KYTY_BUNDLE_COMPACT"}
	p, _, err := LoadProfile("", "PPSA07631", repo)
	if err != nil {
		t.Fatal(err)
	}
	for _, k := range keys {
		if p.Env[k] != "1" {
			t.Errorf("PPSA07631: %s=%q, want 1", k, p.Env[k])
		}
	}
	for _, id := range []string{"PPSA21564", "PPSA28997"} {
		q, _, err := LoadProfile("", id, repo)
		if err != nil {
			t.Fatal(err)
		}
		for _, k := range keys {
			if _, ok := q.Env[k]; ok {
				t.Errorf("%s must not set %s", id, k)
			}
		}
	}
}

// TestSarosProfileTranslateArgs: SAROS is translated with the packed-code discovery and with the unsupported MMX / moffs
// sites as stubs (the bring-up translation did both; without them `nps5 build` refuses the title or the UE main thread
// loops in dispatch). No other title gets them from its profile.
func TestSarosProfileTranslateArgs(t *testing.T) {
	repo, err := filepath.Abs(filepath.Join("..", ".."))
	if err != nil {
		t.Fatal(err)
	}
	t.Setenv("NPS5_PROFILES", "")
	p, _, err := LoadProfile("", "PPSA07631", repo)
	if err != nil {
		t.Fatal(err)
	}
	args, err := p.Args(func(string) bool { return true })
	if err != nil {
		t.Fatal(err)
	}
	have := map[string]bool{}
	for _, a := range args {
		have[a] = true
	}
	for _, want := range []string{"-packed-layout", "-allow-unsupported"} {
		if !have[want] {
			t.Errorf("PPSA07631 translate args %v lack %s", args, want)
		}
	}
	for _, id := range []string{"PPSA21564", "PPSA28997"} {
		q, _, err := LoadProfile("", id, repo)
		if err != nil {
			t.Fatal(err)
		}
		for _, a := range q.Translate.Args {
			if a == "-packed-layout" {
				t.Errorf("%s must not set -packed-layout", id)
			}
		}
	}
}

// TestAstroProfileSeeds: the ASTRO (PPSA21564, PPSA21567) profiles hand the translator its tier-1 seed list, the file it names exists
// in the repository (the path is relative to the checkout, like the patch list), and the other titles' profiles have none.
func TestAstroProfileSeeds(t *testing.T) {
	repo, err := filepath.Abs(filepath.Join("..", ".."))
	if err != nil {
		t.Fatal(err)
	}
	t.Setenv("NPS5_PROFILES", "")
	seedsArg := func(id string) string {
		p, _, err := LoadProfile("", id, repo)
		if err != nil {
			t.Fatal(err)
		}
		args, err := p.Args(func(string) bool { return true })
		if err != nil {
			t.Fatal(err)
		}
		for i, a := range args {
			if a == "-seeds-from" && i+1 < len(args) {
				return args[i+1]
			}
		}
		return ""
	}
	// Both ASTRO builds (US 01.007, EU 01.019) open the world map through code static discovery misses; a profile of
	// that game without its seed list stalls 20 s+ after the logo on a cold tier-1 cache (v1.4.6 EU playtest).
	for _, id := range []string{"PPSA21564", "PPSA21567"} {
		got := seedsArg(id)
		if got != "profiles/seeds/"+id+".seeds" {
			t.Fatalf("%s -seeds-from = %q", id, got)
		}
		if _, err := os.Stat(filepath.Join(repo, got)); err != nil {
			t.Errorf("the seed list the %s profile names is missing: %v", id, err)
		}
	}
	for _, id := range []string{"PPSA07631", "PPSA28997", "syobon"} {
		if s := seedsArg(id); s != "" {
			t.Errorf("%s must not carry tier-1 seeds, has %q", id, s)
		}
	}
}

// TestSpartaCronosProfilesTranslate: v1.4.5 ships Sons of Sparta (PPSA28997) and Cronos (PPSA24096) as buildable titles: `nps5 build`
// on the shipped profile must pass -allow-unsupported (the lifter leaves a few MMX / absolute-address forms; without it the translate step stops),
// neither takes -packed-layout, and Cronos carries the SAROS KosmicKrisp switches.
func TestSpartaCronosProfilesTranslate(t *testing.T) {
	repo, err := filepath.Abs(filepath.Join("..", ".."))
	if err != nil {
		t.Fatal(err)
	}
	t.Setenv("NPS5_PROFILES", "")
	for _, id := range []string{"PPSA28997", "PPSA24096", "PPSA30552"} {
		p, _, err := LoadProfile("", id, repo)
		if err != nil {
			t.Fatal(err)
		}
		args, err := p.Args(func(string) bool { return true })
		if err != nil {
			t.Fatal(err)
		}
		found := false
		for _, a := range args {
			if a == "-allow-unsupported" {
				found = true
			}
			if a == "-packed-layout" {
				t.Errorf("%s must not set -packed-layout", id)
			}
		}
		if !found {
			t.Errorf("%s translate args %v lack -allow-unsupported", id, args)
		}
	}
	p, _, err := LoadProfile("", "PPSA24096", repo)
	if err != nil {
		t.Fatal(err)
	}
	for _, k := range []string{"NPS5_KK_IMAGE_INT64", "NPS5_KK_BUFFER_INT64", "NPS5_KK_SWITCH_TREE", "NPS5_KK_RESIDENCY_LOCK"} {
		if p.Env[k] != "1" {
			t.Errorf("PPSA24096: %s=%q, want 1", k, p.Env[k])
		}
	}
}

// TestAstroEUProfileGeneric: the ASTRO BOT EU build (PPSA21567, 01.019 from the USER's package) is a different eboot from
// PPSA21564 01.007, so its profile carries none of the 01.007 address-keyed inputs (patch sites, physsub function
// replacements, tier-1 seeds): only its own 01.019 files (its own seed list included: profiles/seeds/PPSA21567.seeds). Its physsub switches are exactly the 01.007 profile's (the
// 01.019 table binds the same shims at the 01.019 addresses), never a switch 01.007 does not ship.
func TestAstroEUProfileGeneric(t *testing.T) {
	repo, err := filepath.Abs(filepath.Join("..", ".."))
	if err != nil {
		t.Fatal(err)
	}
	t.Setenv("NPS5_PROFILES", "")
	p, _, err := LoadProfile("", "PPSA21567", repo)
	if err != nil {
		t.Fatal(err)
	}
	args, err := p.Args(func(string) bool { return true })
	if err != nil {
		t.Fatal(err)
	}
	found := false
	for _, a := range args {
		if a == "-allow-unsupported" {
			found = true
		}
		for _, bad := range []string{"PPSA21564"} {
			if strings.Contains(a, bad) {
				t.Errorf("PPSA21567 translate arg %q carries a 01.007 address-keyed input (%s)", a, bad)
			}
		}
	}
	// Address-keyed inputs are allowed only as the 01.019 build's own files (patch profile, physsub table, seed list).
	for i, a := range args {
		if (a == "-hle-replace" || a == "-patches" || a == "-seeds-from") && (i+1 >= len(args) || !strings.Contains(args[i+1], "PPSA21567")) {
			t.Errorf("PPSA21567 %s is not followed by a PPSA21567 (01.019) file: %v", a, args)
		}
	}
	if !found {
		t.Errorf("PPSA21567 translate args %v lack -allow-unsupported", args)
	}
	old, _, err := LoadProfile("", "PPSA21564", repo)
	if err != nil {
		t.Fatal(err)
	}
	for k, v := range p.Env {
		if k == "NPS5_PHYS_DTCLAMP_OBJ" && strings.HasPrefix(v, old.Env[k]+",") {
			continue // 01.019 adds its own auto dt clamp slots after 01.007's selection (emitter TestPhyssubProfileAutoDtclampGated)
		}
		if strings.HasPrefix(k, "NPS5_PHYS_") && old.Env[k] != v {
			t.Errorf("PPSA21567 env sets %s=%s, the 01.007 profile has %q", k, v, old.Env[k])
		}
	}
	for k, v := range old.Env {
		if strings.HasPrefix(k, "NPS5_PHYS_") && p.Env[k] != v && !(k == "NPS5_PHYS_DTCLAMP_OBJ" && strings.HasPrefix(p.Env[k], v+",")) {
			t.Errorf("PPSA21567 env lacks the 01.007 physsub switch %s=%s", k, v)
		}
	}
}

// TestPhyssubProfilesCarrySeeds: every profile of the ASTRO engine (it replaces the physics steppers through
// profiles/funcrepl/<id>-physsub.json) also carries a tier-1 seed list whose `elf` guard names its input. The EU 01.019
// profile was started from 01.007 without one, and its world map then translated code while the game ran
// (a 20 s+ stall after the logo). A new build or region of the game must bring its own seeds.
func TestPhyssubProfilesCarrySeeds(t *testing.T) {
	repo, err := filepath.Abs(filepath.Join("..", ".."))
	if err != nil {
		t.Fatal(err)
	}
	t.Setenv("NPS5_PROFILES", "")
	ents, err := os.ReadDir(filepath.Join(repo, "profiles"))
	if err != nil {
		t.Fatal(err)
	}
	n := 0
	for _, e := range ents {
		id, ok := strings.CutSuffix(e.Name(), ".json")
		if !ok || e.IsDir() {
			continue
		}
		p, _, err := LoadProfile("", id, repo)
		if err != nil {
			t.Fatal(err)
		}
		args, err := p.Args(func(string) bool { return true })
		if err != nil {
			t.Fatal(err)
		}
		physsub, seeds := false, ""
		for i, a := range args {
			if a == "-hle-replace" && i+1 < len(args) && strings.HasSuffix(args[i+1], "-physsub.json") {
				physsub = true
			}
			if a == "-seeds-from" && i+1 < len(args) {
				seeds = args[i+1]
			}
		}
		if !physsub {
			continue
		}
		n++
		if seeds == "" {
			t.Errorf("%s replaces the ASTRO physics steppers but has no -seeds-from (world-map tier-1 stall)", id)
			continue
		}
		b, err := os.ReadFile(filepath.Join(repo, seeds))
		if err != nil {
			t.Errorf("%s: %v", id, err)
			continue
		}
		guard, addrs := false, 0
		for _, ln := range strings.Split(string(b), "\n") {
			f := strings.Fields(ln)
			switch {
			case len(f) == 0 || strings.HasPrefix(f[0], "#"):
			case f[0] == "elf" && len(f) == 2:
				guard = true
			default:
				addrs++
			}
		}
		if !guard || addrs == 0 {
			t.Errorf("%s: seed list %s needs an elf guard and at least one address (guard %v, %d addresses)", id, seeds, guard, addrs)
		}
	}
	if n < 2 {
		t.Errorf("found %d ASTRO-engine profiles, want both builds (PPSA21564, PPSA21567)", n)
	}
}

// TestPpsa19461ProfileAo2PushRoom: the PPSA19461 bundle's launch.env (a start without `nps5 run`) carries the AudioOut2
// push pacing its nativeps5 game.tsv sets (NPS5_AO2_PUSH_ROOM=1, box 3 shiaud_B/C) on top of the Unity PS5 engine env, and
// the switch stays opt-in: neither the engine base nor any other title's profile sets it.
func TestPpsa19461ProfileAo2PushRoom(t *testing.T) {
	repo, err := filepath.Abs(filepath.Join("..", ".."))
	if err != nil {
		t.Fatal(err)
	}
	t.Setenv("NPS5_PROFILES", "")
	p, _, err := LoadProfile("", "PPSA19461", repo)
	if err != nil {
		t.Fatal(err)
	}
	for _, k := range []string{"NPS5_AO2_PUSH_ROOM", "NPS5_AJM_OPUS", "NPS5_VQ_RESERVED_UNCOMMITTED"} {
		if p.Env[k] != "1" {
			t.Errorf("PPSA19461: %s=%q, want 1 (title + engine base env)", k, p.Env[k])
		}
	}
	files, err := filepath.Glob(filepath.Join(repo, "profiles", "*.json"))
	if err != nil {
		t.Fatal(err)
	}
	for _, f := range files {
		id := strings.TrimSuffix(filepath.Base(f), ".json")
		if id == "PPSA19461" {
			continue
		}
		q, _, err := LoadProfile(f, "", repo)
		if err != nil {
			t.Fatal(err)
		}
		if v, ok := q.Env["NPS5_AO2_PUSH_ROOM"]; ok {
			t.Errorf("%s must not set NPS5_AO2_PUSH_ROOM (=%q): opt-in per title", id, v)
		}
	}
}

// TestPpsa19461ProfileUlt: the PPSA19461 bundle's launch.env turns the libSceUlt HLE on (NPS5_ULT=1, as its game.tsv): the title runs with
// NPS5_UNRESOLVED_RET0=1, which keeps the unbound answer unless NPS5_ULT=1. No other profile and not the engine base sets the switch.
func TestPpsa19461ProfileUlt(t *testing.T) {
	repo, err := filepath.Abs(filepath.Join("..", ".."))
	if err != nil {
		t.Fatal(err)
	}
	t.Setenv("NPS5_PROFILES", "")
	p, _, err := LoadProfile("", "PPSA19461", repo)
	if err != nil {
		t.Fatal(err)
	}
	if p.Env["NPS5_ULT"] != "1" {
		t.Errorf("PPSA19461: NPS5_ULT=%q, want 1", p.Env["NPS5_ULT"])
	}
	files, err := filepath.Glob(filepath.Join(repo, "profiles", "*.json"))
	if err != nil {
		t.Fatal(err)
	}
	engines, err := filepath.Glob(filepath.Join(repo, "profiles", "engines", "*.json"))
	if err != nil {
		t.Fatal(err)
	}
	for _, f := range append(files, engines...) {
		id := strings.TrimSuffix(filepath.Base(f), ".json")
		if id == "PPSA19461" {
			continue
		}
		q, _, err := LoadProfile(f, "", repo)
		if err != nil {
			t.Fatal(err)
		}
		if v, ok := q.Env["NPS5_ULT"]; ok {
			t.Errorf("%s must not set NPS5_ULT (=%q): opt-in per title", f, v)
		}
	}
}

// TestCronosProfileSigninResultBytes: Cronos (PPSA24096) gets a 16-byte sceSigninDialogGetResult (NPS5_SIGNIN_RESULT_BYTES=16;
// the whole struct smashed its stack); the word stays opt-in: no other profile and no engine base sets it.
func TestCronosProfileSigninResultBytes(t *testing.T) {
	repo, err := filepath.Abs(filepath.Join("..", ".."))
	if err != nil {
		t.Fatal(err)
	}
	t.Setenv("NPS5_PROFILES", "")
	p, _, err := LoadProfile("", "PPSA24096", repo)
	if err != nil {
		t.Fatal(err)
	}
	if p.Env["NPS5_SIGNIN_RESULT_BYTES"] != "16" {
		t.Fatalf("PPSA24096: NPS5_SIGNIN_RESULT_BYTES=%q, want 16", p.Env["NPS5_SIGNIN_RESULT_BYTES"])
	}
	files, err := filepath.Glob(filepath.Join(repo, "profiles", "*.json"))
	if err != nil {
		t.Fatal(err)
	}
	more, _ := filepath.Glob(filepath.Join(repo, "profiles", "engines", "*.json"))
	for _, f := range append(files, more...) {
		if filepath.Base(f) == "PPSA24096.json" {
			continue
		}
		q, _, err := LoadProfile(f, "", repo)
		if err != nil {
			t.Fatal(err)
		}
		if v, ok := q.Env["NPS5_SIGNIN_RESULT_BYTES"]; ok {
			t.Errorf("%s must not set NPS5_SIGNIN_RESULT_BYTES (=%q): Cronos only", filepath.Base(f), v)
		}
	}
}
