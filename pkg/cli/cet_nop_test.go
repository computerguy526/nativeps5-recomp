// SPDX-License-Identifier: GPL-2.0-or-later

package cli

import (
	"encoding/json"
	"testing"
)

func TestCETNopFlag(t *testing.T) {
	cfg, err := ParseArgs([]string{"-cet-nop", "-allow-unsupported", "eboot.bin"})
	if err != nil {
		t.Fatal(err)
	}
	if !cfg.CETNop || !cfg.AllowUnsupported {
		t.Fatalf("CETNop=%v AllowUnsupported=%v, want both true", cfg.CETNop, cfg.AllowUnsupported)
	}
	cfg, err = ParseArgs([]string{"eboot.bin"})
	if err != nil {
		t.Fatal(err)
	}
	if cfg.CETNop {
		t.Fatal("-cet-nop must default to off")
	}
	if !SupportsFlag("cet-nop") {
		t.Fatal("-cet-nop missing from the usage text (nps5 build checks a profile's flags against it)")
	}
}

// The tier-1 manifest carries the switch so fragments decode like the translation; a title translated
// without it keeps its fragment-cache version and manifest bytes.
func TestCETNopTier1Manifest(t *testing.T) {
	base := tier1Info{ABI: Tier1ABI, Elf: "/x/eboot.bin", AddrMode: "base", CallModel: "flat", GPU: "anyps5"}
	on := base
	on.CETNop = true
	if tier1Version(&base) == tier1Version(&on) {
		t.Fatal("tier-1 version must change with -cet-nop")
	}
	packed := base
	packed.PackedLayout = true
	if tier1Version(&packed) == tier1Version(&on) {
		t.Fatal("-cet-nop and -packed-layout must give different tier-1 versions")
	}
	b, _ := json.Marshal(base)
	var m map[string]any
	_ = json.Unmarshal(b, &m)
	if _, ok := m["cet_nop"]; ok {
		t.Fatal("cet_nop written for a title translated without it")
	}
	b, _ = json.Marshal(on)
	var back tier1Info
	if err := json.Unmarshal(b, &back); err != nil || !back.CETNop {
		t.Fatalf("cet_nop did not round-trip: %v %+v", err, back)
	}
}

// Turning -cet-nop on must re-translate (stamp changes); off leaves every other title's stamp alone.
func TestCETNopStamp(t *testing.T) {
	t.Setenv("NPS5_SEED_AFTER_UD2", "")
	cfg := &Config{ElfPath: t.TempDir() + "/eboot.bin", AddrMode: "base", CallModel: "flat", GPU: "anyps5"}
	off, err := translationStamp(cfg)
	if err != nil {
		t.Fatal(err)
	}
	cfg.CETNop = true
	on, err := translationStamp(cfg)
	if err != nil {
		t.Fatal(err)
	}
	if off == on {
		t.Fatal("stamp ignores -cet-nop")
	}
	cfg.CETNop = false
	again, _ := translationStamp(cfg)
	if again != off {
		t.Fatal("stamp without -cet-nop changed")
	}
}
