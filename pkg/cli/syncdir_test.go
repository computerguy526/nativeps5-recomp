package cli

import (
	"os"
	"path/filepath"
	"testing"
	"testing/fstest"
	"time"
)

func writeFile(t *testing.T, p, s string) {
	t.Helper()
	if err := os.MkdirAll(filepath.Dir(p), 0o755); err != nil {
		t.Fatal(err)
	}
	if err := os.WriteFile(p, []byte(s), 0o644); err != nil {
		t.Fatal(err)
	}
}

func exists(p string) bool { _, err := os.Lstat(p); return err == nil }

// An upgrade in place: the toolkit's runtime lost files and a folder; the build folder's copy must follow,
// keeping the objects of sources that are still there.
func TestSyncDirRemovesFilesGoneFromTheSource(t *testing.T) {
	src, dst := t.TempDir(), filepath.Join(t.TempDir(), "runtime")
	writeFile(t, filepath.Join(src, "core", "a.c"), "int a(void){return 1;}\n")
	writeFile(t, filepath.Join(src, "core", "keep.h"), "#pragma once\n")
	writeFile(t, filepath.Join(src, "old", "gone.c"), "int gone(void){return 2;}\n")
	if err := syncDir(src, dst); err != nil {
		t.Fatal(err)
	}
	// the build wrote objects next to the sources
	writeFile(t, filepath.Join(dst, "core", "a.o"), "obj")
	writeFile(t, filepath.Join(dst, "core", "a.o.err"), "")
	writeFile(t, filepath.Join(dst, "old", "gone.o"), "obj")
	writeFile(t, filepath.Join(dst, "core", "stray.txt"), "x")

	// the next toolkit no longer has old/
	if err := os.RemoveAll(filepath.Join(src, "old")); err != nil {
		t.Fatal(err)
	}
	if err := syncDir(src, dst); err != nil {
		t.Fatal(err)
	}
	for _, gone := range []string{"old/gone.c", "old/gone.o", "old", "core/stray.txt"} {
		if exists(filepath.Join(dst, gone)) {
			t.Errorf("%s still in the build folder", gone)
		}
	}
	for _, kept := range []string{"core/a.c", "core/keep.h", "core/a.o", "core/a.o.err"} {
		if !exists(filepath.Join(dst, kept)) {
			t.Errorf("%s was removed", kept)
		}
	}
}

// Same size, older time stamp (archive times after an upgrade), other bytes: the copy must be refreshed.
// Same bytes: the copy is left alone (its time stamp too, so ninja does not rebuild everything).
func TestCopyFileComparesContents(t *testing.T) {
	d := t.TempDir()
	src, dst := filepath.Join(d, "s.c"), filepath.Join(d, "d.c")
	writeFile(t, dst, "int v(void){return 1;}\n")
	writeFile(t, src, "int v(void){return 2;}\n")
	old := time.Now().Add(-48 * time.Hour)
	if err := os.Chtimes(src, old, old); err != nil {
		t.Fatal(err)
	}
	if err := copyFile(src, dst); err != nil {
		t.Fatal(err)
	}
	if b, _ := os.ReadFile(dst); string(b) != "int v(void){return 2;}\n" {
		t.Fatalf("stale copy kept: %q", b)
	}
	before, _ := os.Stat(dst)
	time.Sleep(10 * time.Millisecond)
	if err := copyFile(src, dst); err != nil {
		t.Fatal(err)
	}
	if after, _ := os.Stat(dst); !after.ModTime().Equal(before.ModTime()) {
		t.Fatal("an identical file was rewritten")
	}
}

// Standalone mode extracts the embedded runtime / 3rdparty: the copy is pruned to the embedded set the same way.
func TestPruneToEmbedded(t *testing.T) {
	dst := t.TempDir()
	fsys := fstest.MapFS{"assets/lib/x.c": {Data: []byte("x")}, "assets/inc/x.h": {Data: []byte("h")}}
	writeFile(t, filepath.Join(dst, "lib", "x.c"), "x")
	writeFile(t, filepath.Join(dst, "lib", "x.o"), "o")
	writeFile(t, filepath.Join(dst, "inc", "x.h"), "h")
	writeFile(t, filepath.Join(dst, "inc", "old.h"), "old")
	writeFile(t, filepath.Join(dst, "gone", "y.c"), "y")
	writeFile(t, filepath.Join(dst, "gone", "y.o"), "o")
	if err := pruneToEmbedded(fsys, "assets", dst); err != nil {
		t.Fatal(err)
	}
	for _, gone := range []string{"inc/old.h", "gone/y.c", "gone/y.o", "gone"} {
		if exists(filepath.Join(dst, gone)) {
			t.Errorf("%s still there", gone)
		}
	}
	for _, kept := range []string{"lib/x.c", "lib/x.o", "inc/x.h"} {
		if !exists(filepath.Join(dst, kept)) {
			t.Errorf("%s removed", kept)
		}
	}
}

// A missing build folder is not an error (first build).
func TestPruneToSetMissingDir(t *testing.T) {
	if err := pruneToSet(filepath.Join(t.TempDir(), "nope"), map[string]bool{}); err != nil {
		t.Fatal(err)
	}
}
