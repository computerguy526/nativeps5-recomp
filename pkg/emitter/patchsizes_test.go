package emitter

import (
	"os"
	"os/exec"
	"path/filepath"
	"strconv"
	"strings"
	"testing"
)

// render_sizes: a choice setting's render size per option, carried in the choice table as one more value (kind 0, site
// 0, width | height<<32) for host readers of the choices (KYTY_GBCOPY_REMAP=auto). Synthetic image: the start-time
// size table of patchstart_test.go.

func sizesTestPatch() Patch {
	p := startTestPatch()
	p.RenderSizes = []string{"1920x1080", "1280x720"}
	return p
}

func TestPatchRenderSizesBinds(t *testing.T) {
	e, err := startEmitter(t, sizesTestPatch())
	if err != nil {
		t.Fatal(err)
	}
	if sz, ok := e.patch.sizes[0]; !ok || sz.slot != 2 || len(sz.vals) != 2 || sz.vals[0] != 1920|1080<<32 || sz.vals[1] != 1280|720<<32 {
		t.Fatalf("sizes %+v (two data sites take slots 0 and 1)", e.patch.sizes)
	}
	if e.patch.nvalues != 3 {
		t.Errorf("nvalues %d", e.patch.nvalues)
	}
	if err := e.CheckPatchSites(); err != nil {
		t.Errorf("the sizes value has no instruction to lower: %v", err)
	}
	c := e.patch.tableC()
	for _, w := range []string{
		"sizes_0[] = {0x43800000780ull, 0x2d000000500ull};",
		", {2, 0, 0x0ull, sizes_0}};", // last entry: values[0] stays the first site
		"{0, 5, 0x",
		"NPS5_TEST_UPSCALING\", 2, 0, 3, names_0", // nvalues counts the sizes value
	} {
		if !strings.Contains(c, w) {
			t.Errorf("table lacks %q:\n%s", w, c)
		}
	}
	// Without render_sizes the table is unchanged (no sizes array, nvalues = sites).
	e2, err := startEmitter(t, startTestPatch())
	if err != nil {
		t.Fatal(err)
	}
	if c2 := e2.patch.tableC(); strings.Contains(c2, "sizes_") || !strings.Contains(c2, "NPS5_TEST_UPSCALING\", 2, 0, 2, names_0") {
		t.Errorf("table without render_sizes:\n%s", c2)
	}
	for i, f := range []func(p *Patch){
		func(p *Patch) { p.RenderSizes = []string{"1920x1080"} },               // one size for two options
		func(p *Patch) { p.RenderSizes = []string{"1920x1080", "1280*720"} },   // not WxH
		func(p *Patch) { p.RenderSizes = []string{"1920x1080", "32x720"} },     // side below 64
		func(p *Patch) { p.RenderSizes = []string{"1920x1080", "1280x20000"} }, // side above 16384
		func(p *Patch) { p.RenderSizes = []string{"1920x1080", "x720"} },
	} {
		p := sizesTestPatch()
		f(&p)
		if _, err := startEmitter(t, p); err == nil || !strings.Contains(err.Error(), "render_sizes") {
			t.Errorf("bad render_sizes %d: %v", i, err)
		}
	}
	// render_sizes on an on/off setting is refused.
	b := Patch{Key: "x", Title: "X", On: "on", Off: "off", Sites: []PatchSite{{Addr: "0x7200", Bytes: "80070000", Op: PatchData32}}, RenderSizes: []string{"1920x1080", "1280x720"}}
	if _, err := startEmitter(t, b); err == nil {
		t.Error("render_sizes on an on/off setting was accepted")
	}
}

// The table with the runtime and a reader written like the GPU back end's (KYTY_GBCOPY_REMAP=auto: every kind-0 value
// whose options are all sizes; native = the largest, scaled = the chosen option): the reader finds 1920x1080 -> 1280x720
// at p720 and no pair at off, and the start-time words are still written (the sizes value writes nothing).
func TestPatchRenderSizesWithRuntime(t *testing.T) {
	if _, err := exec.LookPath("clang"); err != nil {
		t.Skip("clang not found")
	}
	e, err := startEmitter(t, sizesTestPatch())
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
#include <string.h>
#include <sys/mman.h>
Nps5Arena g_nps5_arena;
void nps5_patchdata_start(void);
static int size_of(uint64_t v, unsigned *w, unsigned *h) {
  *w = (unsigned)(v & 0xffffffffu); *h = (unsigned)(v >> 32);
  return *w >= 64 && *w <= 16384 && *h >= 64 && *h <= 16384; }
int main(void) {
  setvbuf(stdout, NULL, _IONBF, 0);
  const uint64_t site = nps5_choices_desc(0)->values[0].site;
  const size_t len = 1 << 23;
  uint8_t *img = mmap(NULL, len, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
  uint32_t t[4] = {1920, 2432, 1080, 1368};
  memcpy(img + site, t, sizeof t);
  nps5_patches_resolve();
  g_nps5_arena.bias = img; g_nps5_arena.guest_lo = 0x1000; g_nps5_arena.guest_hi = len;
  nps5_patchdata_start();
  memcpy(t, img + site, sizeof t);
  printf("words %u %u %u %u\n", t[0], t[1], t[2], t[3]);
  int pairs = 0;
  for (int i = 0; i < nps5_choices_count(); i++) {
    const Nps5ChoiceDesc *d = nps5_choices_desc(i);
    const int o = nps5_choices_get(i);
    for (uint32_t k = 0; k < d->nvalues; k++) {
      const Nps5ChoiceValue *v = &d->values[k];
      if (v->f32 != 0) continue;
      unsigned fw = 0, fh = 0, w, h, ok = 1;
      for (uint32_t n = 0; n < d->noptions && ok; n++) {
        ok = size_of(v->values[n], &w, &h);
        if (ok && (uint64_t)w * h > (uint64_t)fw * fh) { fw = w; fh = h; }
      }
      unsigned tw, th;
      if (!ok || !size_of(v->values[o], &tw, &th) || (tw == fw && th == fh)) continue;
      printf("pair %s %ux%u -> %ux%u site 0x%llx\n", d->key, fw, fh, tw, th, (unsigned long long)v->site);
      pairs++;
    }
  }
  printf("pairs %d\n", pairs);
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
	for _, m := range []struct{ env, want string }{
		{"", "words 1920 2432 1080 1368\npairs 0\n"},
		{"p720", "words 1280 2432 720 1368\npair upscaling 1920x1080 -> 1280x720 site 0x0\npairs 1\n"},
	} {
		cmd := exec.Command(bin)
		cmd.Env = append(os.Environ(), "NPS5_TEST_UPSCALING="+m.env)
		out, err := cmd.Output()
		if err != nil || string(out) != m.want {
			t.Errorf("%q: err %v\n got %q\nwant %q", m.env, err, out, m.want)
		}
	}
}

// The shipped 01.019 profile: its render_sizes are, option for option, the {width, height} constants the 01.007 profile
// (PPSA21564) has as value sites, so KYTY_GBCOPY_REMAP=auto derives the same pairs on both builds; and they agree with
// the 01.019 profile's own table words (width / height of level 0 for upscaling, of level 1 for render_scale).
func TestShippedProfile0119RenderSizes(t *testing.T) {
	load := func(id string) map[string]*Patch {
		p, err := LoadPatchProfile(filepath.Join("..", "..", "profiles", "patches", id+".json"))
		if err != nil {
			t.Fatal(err)
		}
		m := map[string]*Patch{}
		for i := range p.Builds[0].Patches {
			m[p.Builds[0].Patches[i].Key] = &p.Builds[0].Patches[i]
		}
		return m
	}
	old, eu := load("PPSA21564"), load("PPSA21567")
	for _, key := range []string{"upscaling", "render_scale"} {
		o, n := old[key], eu[key]
		if o == nil || n == nil {
			t.Fatalf("%s missing", key)
		}
		if len(o.RenderSizes) != 0 {
			t.Errorf("01.007 %s: render_sizes not needed (its size sites are {width, height} constants)", key)
		}
		var want []uint64
		for _, s := range o.Sites {
			if s.Op == PatchValue && len(want) == 0 {
				for _, v := range s.Values {
					x, err := strconv.ParseUint(v, 0, 64)
					if err != nil {
						t.Fatal(err)
					}
					want = append(want, x)
				}
			}
		}
		got, err := renderSizeValues(n.RenderSizes, len(n.Options))
		// 01.019 upscaling also carries gameres720 and metalfx720t (upscale019): both render at the 01.007 metalfx720 size
		extra := 0
		if key == "upscaling" {
			extra = 2
		}
		if err != nil || len(want)+extra != len(n.Options) {
			t.Fatalf("%s: %v %v", key, err, want)
		}
		for i := range got {
			if i >= len(want) {
				if got[i] != want[2] {
					t.Errorf("%s option %s: 0x%x, want the metalfx720 size 0x%x", key, n.Options[i].Name, got[i], want[2])
				}
				continue
			}
			if got[i] != want[i] || n.Options[i].Name != o.Options[i].Name {
				t.Errorf("%s option %s: 01.019 0x%x, 01.007 0x%x", key, n.Options[i].Name, got[i], want[i])
			}
		}
		// the table words: every non-keep width / height word of the option equals the size
		for _, s := range n.Sites {
			if s.Op != PatchData32 || !strings.Contains(s.Note, "size table") {
				continue
			}
			for i, v := range s.Values {
				if v == "keep" {
					continue
				}
				x, _ := strconv.ParseUint(v, 0, 32)
				w, h := got[i]&0xffffffff, got[i]>>32
				if x != w && x != h && x < 1<<24 { // float words (>= 1<<24 as integers) are checked by the MetalFX test
					t.Errorf("%s site %s option %d: word %d is neither %d nor %d", key, s.Addr, i, x, w, h)
				}
			}
		}
	}
}
