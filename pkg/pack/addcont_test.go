// SPDX-License-Identifier: GPL-2.0-or-later

package pack

import (
	"os"
	"path/filepath"
	"strings"
	"testing"
)

// Synthetic labels only (no title's add-on ids).
const testManifest = "# nps5addcont/1\n# label\tcontent_id\tpackage_type\tdownload_status\n" +
	"ADDONA0000000001\tUP0000-PPSA00000_00-ADDONA0000000001\t3\t4\r\n" +
	"B\t-\t2\t0\n"

func TestParseAddcont(t *testing.T) {
	a, err := ParseAddcont("\n" + testManifest)
	if err != nil {
		t.Fatal(err)
	}
	if len(a) != 2 || a[0] != (Addon{"ADDONA0000000001", "UP0000-PPSA00000_00-ADDONA0000000001", 3, 4, ""}) || a[1] != (Addon{"B", "", 2, 0, ""}) {
		t.Fatalf("parsed %+v", a)
	}
	// the text written back is what the runtime reads, and parses to the same set
	b, err := ParseAddcont(AddcontText(a))
	if err != nil || len(b) != 2 || b[0] != a[0] || b[1] != a[1] {
		t.Fatalf("round trip %+v %v", b, err)
	}
}

func TestParseAddcontRejects(t *testing.T) {
	for name, text := range map[string]string{
		"no format line":      "LABEL\t-\t3\t4\n",
		"other format":        "# nps5addcont/9\nLABEL\t-\t3\t4\n",
		"v2 four columns":     "# nps5addcont/2\nLABEL\t-\t3\t4\n",
		"v2 relative data":    "# nps5addcont/2\nLABEL\t-\t2\t4\tdlc/x\n",
		"empty":               "",
		"17-char label":       "# nps5addcont/1\nADDONA00000000017\t-\t3\t4\n",
		"space in label":      "# nps5addcont/1\nA B\t-\t3\t4\n",
		"path as id":          "# nps5addcont/1\nA\t/srv/x/dlc.pkg\t3\t4\n",
		"three columns":       "# nps5addcont/1\nA\t-\t3\n",
		"five columns":        "# nps5addcont/1\nA\t-\t3\t4\t/srv/x\n",
		"type out of range":   "# nps5addcont/1\nA\t-\t7\t4\n",
		"status not a number": "# nps5addcont/1\nA\t-\t3\tx\n",
		"duplicate":           "# nps5addcont/1\nA\t-\t3\t4\nA\t-\t3\t4\n",
	} {
		if _, err := ParseAddcont(text); err == nil {
			t.Errorf("%s: accepted", name)
		}
	}
}

func TestAddcontFromEnv(t *testing.T) {
	d := t.TempDir()
	f := filepath.Join(d, "m.tsv")
	if err := os.WriteFile(f, []byte(testManifest), 0o644); err != nil {
		t.Fatal(err)
	}
	t.Setenv(AddcontEnv, "")
	if text, a, err := addcontFromEnv(); text != "" || a != nil || err != nil {
		t.Fatalf("unset: %q %v %v", text, a, err)
	}
	t.Setenv(AddcontEnv, f)
	text, a, err := addcontFromEnv()
	if err != nil || len(a) != 2 || !strings.HasPrefix(text, "# nps5addcont/1\n") || strings.Contains(text, "\r") {
		t.Fatalf("set: %q %v %v", text, a, err)
	}
	// a manifest with no add-on bundles nothing
	empty := filepath.Join(d, "e.tsv")
	_ = os.WriteFile(empty, []byte("# nps5addcont/1\n"), 0o644)
	t.Setenv(AddcontEnv, empty)
	if text, _, err := addcontFromEnv(); text != "" || err != nil {
		t.Fatalf("empty: %q %v", text, err)
	}
	// a bad manifest stops the build, naming the variable
	bad := filepath.Join(d, "b.tsv")
	_ = os.WriteFile(bad, []byte("not a manifest\n"), 0o644)
	t.Setenv(AddcontEnv, bad)
	if _, _, err := addcontFromEnv(); err == nil || !strings.Contains(err.Error(), AddcontEnv) {
		t.Fatalf("bad: %v", err)
	}
	t.Setenv(AddcontEnv, filepath.Join(d, "missing.tsv"))
	if _, _, err := addcontFromEnv(); err == nil {
		t.Fatal("missing file accepted")
	}
}

func TestWriteAddcont(t *testing.T) {
	res := t.TempDir()
	if err := writeAddcont(res, ""); err != nil {
		t.Fatal(err)
	}
	if _, err := os.Stat(filepath.Join(res, AddcontFile)); !os.IsNotExist(err) {
		t.Fatalf("no add-ons, yet a manifest: %v", err)
	}
	if err := writeAddcont(res, testManifest); err != nil {
		t.Fatal(err)
	}
	if b, err := os.ReadFile(filepath.Join(res, AddcontFile)); err != nil || string(b) != testManifest {
		t.Fatalf("bundled %q %v", b, err)
	}
}

// nps5addcont/2: content add-ons carry their data folder; a set without one is written in the old format (USER 12-14).
func TestParseAddcontV2(t *testing.T) {
	text := "# nps5addcont/2\n# label\tcontent_id\tpackage_type\tdownload_status\tdata\n" +
		"KEYONLY000000001\t-\t3\t4\t-\n" +
		"STAGE00000000002\tUP0000-PPSA00000_00-STAGE00000000002\t2\t4\t/Volumes/x/DLC/STAGE00000000002\n"
	a, err := ParseAddcont(text)
	if err != nil || len(a) != 2 || a[0].Data != "" || a[1].Data != "/Volumes/x/DLC/STAGE00000000002" || a[1].PackageType != 2 {
		t.Fatalf("parsed %+v %v", a, err)
	}
	if got := AddcontText(a); got != text {
		t.Fatalf("round trip:\n%s", got)
	}
	if got := AddcontText(a[:1]); !strings.HasPrefix(got, "# nps5addcont/1\n") || strings.Count(got, "\t") != 3+3 {
		t.Fatalf("licence-only set must stay nps5addcont/1:\n%s", got)
	}
}
