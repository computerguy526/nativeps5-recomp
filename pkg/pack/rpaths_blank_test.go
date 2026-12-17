package pack

import (
	"os"
	"os/exec"
	"path/filepath"
	"testing"
)

// An rpath with blanks or non-ASCII (a bundle under "/Volumes/My Disk/...") comes back whole, so relocate can delete it.
func TestRpathsWithBlanks(t *testing.T) {
	if _, err := exec.LookPath("clang"); err != nil {
		t.Skip("no clang")
	}
	d := t.TempDir()
	src := filepath.Join(d, "m.c")
	if err := os.WriteFile(src, []byte("int main(void){return 0;}\n"), 0o644); err != nil {
		t.Fatal(err)
	}
	bin := filepath.Join(d, "m")
	for _, want := range []string{"/tmp/a b/lib", "/tmp/zoë-ü/lib", "/Volumes/My Disk (2)/x"} {
		if out, err := exec.Command("clang", "-o", bin, src, "-Wl,-rpath,"+want, "-Wl,-rpath,/opt/x").CombinedOutput(); err != nil {
			t.Fatalf("clang: %v %s", err, out)
		}
		got := rpaths(bin)
		if len(got) != 2 || got[0] != want || got[1] != "/opt/x" {
			t.Fatalf("rpaths = %q, want [%q /opt/x]", got, want)
		}
		if _, err := run("install_name_tool", "-delete_rpath", got[0], bin); err != nil {
			t.Fatalf("delete_rpath of the parsed path %q: %v", want, err)
		}
	}
}
