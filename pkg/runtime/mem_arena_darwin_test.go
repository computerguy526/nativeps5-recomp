// SPDX-License-Identifier: GPL-2.0-or-later

package recompruntime

import (
	"context"
	"os"
	"os/exec"
	"path/filepath"
	"runtime"
	"strings"
	"testing"
	"time"
)

// Only the Mach region check in arena.c emits this status and diagnostic.
// A reservation failure or an unexpected signal must still fail the test.
func checkIdentitySkip(t *testing.T, err error, output string) {
	t.Helper()
	if e, ok := err.(*exec.ExitError); ok && e.ExitCode() == 77 && strings.Contains(output, "SKIP: fixed identity arena ") {
		t.Skip(strings.TrimSpace(output))
	}
}

// TestGuestArena builds and runs tests/memory_arena_test/arena.c against core/nps5_mem.c in both
// addressing modes: collision-safe reservation (fallback slot in base mode, a listed conflict in
// identity mode, nothing clobbered), commit/decommit and fault classification.
func TestGuestArena(t *testing.T) {
	if runtime.GOARCH != "arm64" {
		t.Skip("the arena layout is defined for arm64 macOS")
	}
	clang, err := exec.LookPath("clang")
	if err != nil {
		t.Skip("clang is required")
	}
	for _, mode := range []struct{ name, flag string }{{"base", "-DNPS5_ADDR_MODE_IDENTITY=0"}, {"identity", "-DNPS5_ADDR_MODE_IDENTITY=1"}} {
		t.Run(mode.name, func(t *testing.T) {
			bin := filepath.Join(t.TempDir(), "arena-"+mode.name)
			cmd := exec.Command(clang, "-O1", "-Wall", "-Wextra", "-Werror", mode.flag, "-Icore",
				"../../tests/memory_arena_test/arena.c", "core/nps5_mem.c", "-o", bin)
			if out, err := cmd.CombinedOutput(); err != nil {
				t.Fatalf("build: %v\n%s", err, out)
			}
			// Bounded: a hung test binary must not outlive the test (orphans spun at 100 % CPU for hours, 12-14).
			ctx, cancel := context.WithTimeout(context.Background(), 60*time.Second)
			defer cancel()
			run := exec.CommandContext(ctx, bin)
			run.WaitDelay = 5 * time.Second
			out, err := run.CombinedOutput()
			if ctx.Err() != nil {
				t.Fatalf("arena test (%s) did not finish in 60 s (killed)\n%s", mode.name, out)
			}
			if mode.name == "identity" {
				checkIdentitySkip(t, err, string(out))
			}
			if err != nil || !strings.Contains(string(out), "ARENA OK") {
				t.Fatalf("arena test (%s): %v\n%s", mode.name, err, out)
			}
			if mode.name == "identity" && !strings.Contains(string(out), "Host regions in the way") {
				t.Errorf("no conflict listing in:\n%s", out)
			}
		})
	}
}

// The arena binary bounds itself (alarm in main, before any probe): an orphan whose `go test` parent was killed
// still ends (orphaned arena-identity at 100 % CPU for hours, 11-28 and 12-15).
func TestGuestArenaSelfBound(t *testing.T) {
	src, err := os.ReadFile("../../tests/memory_arena_test/arena.c")
	if err != nil {
		t.Fatal(err)
	}
	s := string(src)
	m := strings.Index(s, "int main(void) {")
	if m < 0 || !strings.Contains(s[m:m+400], "alarm(") {
		t.Fatal("arena.c main must start with an alarm() self-bound")
	}
}
