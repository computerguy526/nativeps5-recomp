package emitter

import (
	"encoding/json"
	"os"
	"strings"
	"testing"
)

// PPSA34056 (01.000.000) decodes its WebM movies with a statically linked libvpx 1.11 VP9 decoder. The table wraps the
// four functions of the decoder interface (vpx_codec_vp9_dx_algo: init, destroy, dec.decode, dec.get_frame) so that the
// runtime word NPS5_RY_VP9_HOST=1 can move decoding to the host libvpx (nps5_vp9host.c); with the word off every shim
// runs the translated function. Each entry carries its digest and is proved by the interface slot that points at it.
// The two params name the guest's private-block layout (libvpx 1.11 with a 48-byte vpx_codec_dec_cfg_t). The digests
// were checked against the title's image with LoadReplacementFile + MatchesImage at the translator's bias.
func TestVP9HostTablePPSA34056(t *testing.T) {
	set, err := LoadReplacementFile("../../profiles/funcrepl/PPSA34056-vp9.json")
	if err != nil {
		t.Fatal(err)
	}
	src, err := os.ReadFile("../runtime/modules/libSceAnyPS5/nps5_vp9host.c")
	if err != nil {
		t.Fatal(err)
	}
	const iface = 0x72a9180
	want := map[string]struct {
		addr uint64
		slot int
	}{
		"nps5_vp9host_init":      {0x51f9640, 3},
		"nps5_vp9host_destroy":   {0x51f96d0, 4},
		"nps5_vp9host_decode":    {0x51f9760, 8},
		"nps5_vp9host_get_frame": {0x51f9c00, 9},
	}
	if len(set.Funcs) != len(want) {
		t.Fatalf("table has %d entries, want %d", len(set.Funcs), len(want))
	}
	slots := map[uint64]int{}
	for _, c := range set.VTableChecks {
		if c.VTable != iface {
			t.Errorf("vtable check on 0x%x, want the VP9 interface 0x%x", c.VTable, iface)
		}
		slots[c.Func] = c.Slot
	}
	for _, f := range set.Funcs {
		w, ok := want[f.Shim]
		if !ok {
			t.Errorf("unexpected shim %s", f.Shim)
			continue
		}
		if f.Addr != w.addr || !f.Wrap || len(f.SHA256) != 64 || f.Size == 0 {
			t.Errorf("%s: addr 0x%x wrap %v sha %q size %d; want 0x%x, a wrap with digest and size", f.Shim, f.Addr, f.Wrap, f.SHA256, f.Size, w.addr)
		}
		if s, ok := slots[f.Addr]; !ok || s != w.slot {
			t.Errorf("%s: interface slot check %d (present %v), want slot %d", f.Shim, s, ok, w.slot)
		}
		if !strings.Contains(string(src), "void "+f.Shim+"(GuestContext *ctx)") {
			t.Errorf("shim %s is not defined in the runtime", f.Shim)
		}
	}
	p := map[string]uint64{}
	for _, x := range set.Params {
		p[x.Key] = x.Value
	}
	if p["vp9host.libvpx"] != 0x10b00 || p["vp9host.cfg_size"] != 0x30 || len(p) != 2 {
		t.Errorf("params %v, want vp9host.libvpx=0x10b00 vp9host.cfg_size=0x30", p)
	}
	var prof struct {
		Translate struct{ Args []string }
		Env       map[string]string
	}
	raw, err := os.ReadFile("../../profiles/PPSA34056.json")
	if err != nil {
		t.Fatal(err)
	}
	if err := json.Unmarshal(raw, &prof); err != nil {
		t.Fatal(err)
	}
	if !strings.Contains(strings.Join(prof.Translate.Args, " "), "-hle-replace profiles/funcrepl/PPSA34056-vp9.json") {
		t.Error("profiles/PPSA34056.json does not load its table")
	}
	// the switch is a runtime word of the title's nativeps5 profile; the translation profile must not turn it on
	if _, on := prof.Env["NPS5_RY_VP9_HOST"]; on {
		t.Error("the translation profile sets NPS5_RY_VP9_HOST; it belongs to the runtime profile (default off)")
	}
}
