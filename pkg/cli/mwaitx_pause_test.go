// SPDX-License-Identifier: GPL-2.0-or-later

package cli

import (
	"encoding/json"
	"testing"
)

func TestMwaitxPauseFlag(t *testing.T) {
	cfg, err := ParseArgs([]string{"-mwaitx-pause", "-cet-nop", "eboot.bin"})
	if err != nil {
		t.Fatal(err)
	}
	if !cfg.MwaitxPause || !cfg.CETNop {
		t.Fatalf("MwaitxPause=%v CETNop=%v, want both true", cfg.MwaitxPause, cfg.CETNop)
	}
	cfg, err = ParseArgs([]string{"eboot.bin"})
	if err != nil {
		t.Fatal(err)
	}
	if cfg.MwaitxPause {
		t.Fatal("-mwaitx-pause must default to off")
	}
	if !SupportsFlag("mwaitx-pause") {
		t.Fatal("-mwaitx-pause missing from the usage text (nps5 build checks a profile's flags against it)")
	}
}

// The tier-1 manifest carries the switch so fragments decode like the translation; a title translated without it
// keeps its fragment-cache version and manifest bytes.
func TestMwaitxPauseTier1Manifest(t *testing.T) {
	base := tier1Info{ABI: Tier1ABI, Elf: "/x/eboot.bin", AddrMode: "base", CallModel: "flat", GPU: "anyps5"}
	on := base
	on.MwaitxPause = true
	if tier1Version(&base) == tier1Version(&on) {
		t.Fatal("tier-1 version must change with -mwaitx-pause")
	}
	cet := base
	cet.CETNop = true
	both := cet
	both.MwaitxPause = true
	if tier1Version(&cet) == tier1Version(&on) || tier1Version(&both) == tier1Version(&cet) {
		t.Fatal("-mwaitx-pause and -cet-nop must give distinct tier-1 versions")
	}
	b, _ := json.Marshal(base)
	var m map[string]any
	_ = json.Unmarshal(b, &m)
	if _, ok := m["mwaitx_pause"]; ok {
		t.Fatal("mwaitx_pause written for a title translated without it")
	}
	b, _ = json.Marshal(on)
	var back tier1Info
	if err := json.Unmarshal(b, &back); err != nil || !back.MwaitxPause {
		t.Fatalf("mwaitx_pause did not round-trip: %v %+v", err, back)
	}
}

// Turning -mwaitx-pause on must re-translate (stamp changes); off leaves every other title's stamp alone.
func TestMwaitxPauseStamp(t *testing.T) {
	t.Setenv("NPS5_SEED_AFTER_UD2", "")
	cfg := &Config{ElfPath: t.TempDir() + "/eboot.bin", AddrMode: "base", CallModel: "flat", GPU: "anyps5"}
	off, err := translationStamp(cfg)
	if err != nil {
		t.Fatal(err)
	}
	cfg.MwaitxPause = true
	on, err := translationStamp(cfg)
	if err != nil {
		t.Fatal(err)
	}
	if off == on {
		t.Fatal("stamp ignores -mwaitx-pause")
	}
	cfg.MwaitxPause = false
	again, _ := translationStamp(cfg)
	if again != off {
		t.Fatal("stamp without -mwaitx-pause changed")
	}
}
