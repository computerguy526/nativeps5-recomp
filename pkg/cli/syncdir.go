package cli

import (
	"io/fs"
	"os"
	"path/filepath"
	"sort"
	"strings"
)

// The build folder keeps copies of the runtime sources (and, in standalone mode, the embedded 3rdparty files)
// between builds so that ninja can rebuild incrementally. A copy must follow its source set exactly: a file
// removed from the toolkit (an upgrade in place) must also leave the build folder, or it is compiled and
// linked again. syncDir / pruneToSet do that; the build outputs of sources that are still there stay.

// buildOutputSuffixes are files the native build writes next to a source (obj="${src%.*}.o", "$obj.err").
var buildOutputSuffixes = []string{".o.err", ".o.d", ".o", ".d"}

var sourceExts = []string{".c", ".s", ".S", ".m", ".mm", ".cpp"}

// syncDir copies src into dst (unchanged files are left alone, see copyFile) and then removes from dst
// what src does not have.
func syncDir(src, dst string) error {
	if err := copyDir(src, dst); err != nil {
		return err
	}
	want, err := relSet(os.DirFS(src))
	if err != nil {
		return err
	}
	return pruneToSet(dst, want)
}

// relSet lists every file and directory of fsys (slash-separated, relative, without ".").
func relSet(fsys fs.FS) (map[string]bool, error) {
	want := map[string]bool{}
	err := fs.WalkDir(fsys, ".", func(p string, d fs.DirEntry, err error) error {
		if err != nil {
			return err
		}
		if p != "." {
			want[p] = true
		}
		return nil
	})
	return want, err
}

// isOutputOf reports whether rel (slash-separated) is a build output of a source in want.
func isOutputOf(rel string, want map[string]bool) bool {
	for _, suf := range buildOutputSuffixes {
		if !strings.HasSuffix(rel, suf) {
			continue
		}
		stem := strings.TrimSuffix(rel, suf)
		for _, ext := range sourceExts {
			if want[stem+ext] {
				return true
			}
		}
		return false
	}
	return false
}

// pruneToSet removes from dst every file that is neither in want nor a build output of a source in want,
// then every directory left empty that want does not have. Symlinks are removed, never followed.
func pruneToSet(dst string, want map[string]bool) error {
	var dirs []string
	err := filepath.WalkDir(dst, func(p string, d fs.DirEntry, err error) error {
		if err != nil {
			if os.IsNotExist(err) && p == dst {
				return filepath.SkipDir
			}
			return err
		}
		rel, err := filepath.Rel(dst, p)
		if err != nil || rel == "." {
			return err
		}
		rel = filepath.ToSlash(rel)
		if d.IsDir() {
			dirs = append(dirs, p)
			return nil
		}
		if want[rel] || isOutputOf(rel, want) {
			return nil
		}
		return os.Remove(p)
	})
	if err != nil {
		return err
	}
	sort.Sort(sort.Reverse(sort.StringSlice(dirs))) // children before parents
	for _, p := range dirs {
		rel, _ := filepath.Rel(dst, p)
		if want[filepath.ToSlash(rel)] {
			continue
		}
		_ = os.Remove(p) // only succeeds when empty (a kept build output keeps its folder)
	}
	return nil
}

// pruneToEmbedded prunes dst to the files of the embedded fsys below root (what Extract wrote there).
func pruneToEmbedded(fsys fs.FS, root, dst string) error {
	sub, err := fs.Sub(fsys, root)
	if err != nil {
		return err
	}
	want, err := relSet(sub)
	if err != nil {
		return err
	}
	return pruneToSet(dst, want)
}

// sameContents reports whether two files hold the same bytes (false on any read error).
func sameContents(a, b string) bool {
	x, err := os.ReadFile(a)
	if err != nil {
		return false
	}
	y, err := os.ReadFile(b)
	if err != nil {
		return false
	}
	return string(x) == string(y)
}
