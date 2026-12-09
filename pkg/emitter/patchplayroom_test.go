package emitter

import (
	"path/filepath"
	"testing"
)

// The Playroom (PPSA01325) render_scale default is mfx1440 (v1.5.1): with Labo ray tracing on, native 4K ran at
// 75 % game speed (44 ms per frame) and the 1440p scene with the MetalFX spatial scale to 4K at full speed (25.3 ms). The
// other options stay selectable, and the option words are unchanged.
func TestShippedProfilePlayroomRenderScaleDefault(t *testing.T) {
	q, err := LoadPatchProfile(filepath.Join("..", "..", "profiles", "patches", "PPSA01325.json"))
	if err != nil {
		t.Fatal(err)
	}
	var rs *Patch
	for bi := range q.Builds {
		for pi := range q.Builds[bi].Patches {
			if q.Builds[bi].Patches[pi].Key == "render_scale" {
				rs = &q.Builds[bi].Patches[pi]
			}
		}
	}
	if rs == nil {
		t.Fatal("no render_scale patch")
	}
	def, err := checkPatchOptions(rs)
	if err != nil {
		t.Fatalf("render_scale options: %v", err)
	}
	if rs.DefaultOption != "mfx1440" || def < 0 || def >= len(rs.Options) || rs.Options[def].Name != "mfx1440" {
		t.Fatalf("render_scale default %q (index %d): must be mfx1440", rs.DefaultOption, def)
	}
	want := []string{"native", "p1440", "p1080", "p720", "mfx1440", "mfx1080", "mfx720"}
	if len(rs.Options) != len(want) {
		t.Fatalf("render_scale has %d options, want %d", len(rs.Options), len(want))
	}
	for i, w := range want {
		if rs.Options[i].Name != w {
			t.Errorf("option %d is %q, want %q", i, rs.Options[i].Name, w)
		}
	}
	if rs.Env != "NPS5_PLAYROOM_RENDER" {
		t.Errorf("render_scale env %q, want NPS5_PLAYROOM_RENDER", rs.Env)
	}
}
