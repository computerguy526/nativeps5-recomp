// SPDX-License-Identifier: GPL-2.0-or-later

package pack

import (
	"os"
	"path/filepath"
	"strings"
	"testing"
)

func testInput(kyty string, extra []string, profileEnv map[string]string) bundleInput {
	return bundleInput{
		Title:    &Title{ID: "PPSA00000", Name: "Test Game", Dump: "/srv/user/Dumps/PPSA00000"},
		Profile:  &Profile{Env: profileEnv},
		Kit:      Toolkit{KytyLib: kyty},
		ExtraEnv: extra,
	}
}

func index(lines []string, want string) int {
	for i, l := range lines {
		if l == want {
			return i
		}
	}
	return -1
}

func TestLaunchEnvWithoutKytyIsAnyPS5Only(t *testing.T) {
	env := launchEnv(testInput("", nil, nil), "Test Game", "libvulkan.1.dylib")
	for _, l := range env {
		if strings.HasPrefix(l, "NPS5_GPU=") || strings.HasPrefix(l, "NPS5_KYTY_GPU_LIB=") {
			t.Errorf("no Kyty library, yet %q", l)
		}
	}
	if index(env, "NPS5_TITLE_ID=PPSA00000") < 0 || index(env, "PS4_APP_DIR=/srv/user/Dumps/PPSA00000") < 0 {
		t.Errorf("fixed lines missing: %v", env)
	}
	if index(env, "SDL_VULKAN_LIBRARY=${CONTENTS}/Frameworks/libvulkan.1.dylib") < 0 {
		t.Errorf("loader line missing: %v", env)
	}
}

func TestLaunchEnvWithKytyNamesTheBundledLibrary(t *testing.T) {
	env := launchEnv(testInput("/build/kyty/build-arm64/kyty_gpu.dylib", nil, nil), "Test Game", "libvulkan.1.dylib")
	if index(env, "NPS5_GPU=kyty") < 0 {
		t.Errorf("NPS5_GPU=kyty missing: %v", env)
	}
	// the path is inside the bundle, never the build machine's
	if index(env, "NPS5_KYTY_GPU_LIB=${CONTENTS}/Frameworks/kyty_gpu.dylib") < 0 {
		t.Errorf("bundled library line missing: %v", env)
	}
	for _, l := range env {
		if strings.Contains(l, "/build/kyty") {
			t.Errorf("a build path leaked into launch.env: %q", l)
		}
	}
}

func TestLaunchEnvOrder(t *testing.T) {
	extra := []string{"KYTY_ONE=1", "KYTY_TWO=2"}
	env := launchEnv(testInput("/x/kyty_gpu.dylib", extra, map[string]string{"B_PROFILE": "b", "A_PROFILE": "a"}), "Test Game", "v.dylib")
	kyty, e1, e2 := index(env, "NPS5_GPU=kyty"), index(env, "KYTY_ONE=1"), index(env, "KYTY_TWO=2")
	pa, pb := index(env, "A_PROFILE=a"), index(env, "B_PROFILE=b")
	fixed := index(env, "NPS5_MKDIR=${SUPPORT}/savedata")
	if !(fixed < kyty && kyty < e1 && e1 < e2 && e2 < pa && pa < pb) {
		t.Errorf("order wrong (fixed %d, kyty %d, extra %d %d, profile %d %d): %v", fixed, kyty, e1, e2, pa, pb, env)
	}
}

func TestParseLaunchEnv(t *testing.T) {
	text := "# comment\n\nKYTY_A=1\r\nKYTY_PATH=${CONTENTS}/Resources/x.txt\nNPS5_APP0_DIR=/srv/user/Dumps/g\nPATH_LIKE=/usr/lib:/System/Library\nEMPTY=\n"
	lines, err := ParseLaunchEnv(text)
	if err != nil {
		t.Fatal(err)
	}
	want := []string{"KYTY_A=1", "KYTY_PATH=${CONTENTS}/Resources/x.txt", "NPS5_APP0_DIR=/srv/user/Dumps/g", "PATH_LIKE=/usr/lib:/System/Library", "EMPTY="}
	if strings.Join(lines, "|") != strings.Join(want, "|") {
		t.Errorf("got %v", lines)
	}
}

func TestParseLaunchEnvRejects(t *testing.T) {
	for name, text := range map[string]string{
		"no equals":        "KYTY_A\n",
		"bad key":          "KY TY=1\n",
		"digit key":        "1KYTY=1\n",
		"absolute path":    "NPS5_VPAD_SCRIPT=/srv/user/pad.txt\n",
		"absolute in list": "KK_PATHS=${CONTENTS}/a:/srv/user/b\n",
		"home path":        "KYTY_CACHE=/srv/user/Library/x\n",
		"opt path":         "KYTY_X=/opt/local/lib\n",
	} {
		if _, err := ParseLaunchEnv(text); err == nil {
			t.Errorf("%s: accepted %q", name, text)
		} else if name == "absolute path" && !strings.Contains(err.Error(), "NPS5_VPAD_SCRIPT") {
			t.Errorf("the error does not name the variable: %v", err)
		}
	}
}

func TestReadLaunchEnvNamesTheFile(t *testing.T) {
	dir := t.TempDir()
	good := filepath.Join(dir, "good.env")
	if err := os.WriteFile(good, []byte("KYTY_A=1\n"), 0o644); err != nil {
		t.Fatal(err)
	}
	if l, err := ReadLaunchEnv(good); err != nil || len(l) != 1 {
		t.Fatalf("%v %v", l, err)
	}
	bad := filepath.Join(dir, "bad.env")
	if err := os.WriteFile(bad, []byte("KYTY_A=/srv/x/y\n"), 0o644); err != nil {
		t.Fatal(err)
	}
	if _, err := ReadLaunchEnv(bad); err == nil || !strings.Contains(err.Error(), "bad.env") {
		t.Errorf("error should name the file: %v", err)
	}
	if _, err := ReadLaunchEnv(filepath.Join(dir, "missing.env")); err == nil {
		t.Error("a missing file was accepted")
	}
}

func TestKytyLibFromEnv(t *testing.T) {
	t.Setenv("NPS5_BUILD_KYTY_LIB", "")
	if p, err := kytyLibFromEnv(); p != "" || err != nil {
		t.Errorf("unset: %q %v", p, err)
	}
	lib := filepath.Join(t.TempDir(), "kyty_gpu.dylib")
	if err := os.WriteFile(lib, []byte("x"), 0o644); err != nil {
		t.Fatal(err)
	}
	t.Setenv("NPS5_BUILD_KYTY_LIB", lib)
	if p, err := kytyLibFromEnv(); p != lib || err != nil {
		t.Errorf("set: %q %v", p, err)
	}
	t.Setenv("NPS5_BUILD_KYTY_LIB", filepath.Join(t.TempDir(), "nope.dylib"))
	if _, err := kytyLibFromEnv(); err == nil {
		t.Error("a missing library was accepted")
	}
}

func TestAbsolutePath(t *testing.T) {
	for in, want := range map[string]string{
		"":                           "",
		"1":                          "",
		"${CONTENTS}/x":              "",
		"/usr/lib":                   "",
		"/System/Library/Frameworks": "",
		"/srv/a/b":                   "/srv/a/b",
		"/srv/games/x":               "/srv/games/x",
		"${SUPPORT}/a:/srv/b":        "/srv/b",
		"https://example.org/x":      "",
		"/var/folders/ab/cd/T/x":     "/var/folders/ab/cd/T/x", // a per-user temp folder is machine-specific
		"/private/var/folders/ab/T":  "/private/var/folders/ab/T",
	} {
		if got := absolutePath(in); got != want {
			t.Errorf("absolutePath(%q) = %q, want %q", in, got, want)
		}
	}
}

// scripts/nps5-env.sh exports NPS5_KYTY_GPU_LIB in every shell: it alone must not make `nps5 build` bundle Kyty,
// whether the file exists or not.
func TestKytyLibNotFromSessionVariable(t *testing.T) {
	t.Setenv("NPS5_BUILD_KYTY_LIB", "")
	t.Setenv("NPS5_KYTY_GPU_LIB", filepath.Join(t.TempDir(), "nope.dylib"))
	if p, err := kytyLibFromEnv(); p != "" || err != nil {
		t.Errorf("NPS5_KYTY_GPU_LIB alone selected a library: %q %v", p, err)
	}
}
