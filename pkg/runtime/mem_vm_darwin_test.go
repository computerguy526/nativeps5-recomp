// SPDX-License-Identifier: GPL-2.0-or-later

package recompruntime

import (
	"fmt"
	"os"
	"os/exec"
	"path/filepath"
	"runtime"
	"strings"
	"testing"
	"time"
)

// TestGuestVM builds and runs tests/memory_vm_test/vm_test.c: the VM extent manager
// (core/nps5_vm.c) and the direct-memory, flexible-memory and pool entry points
// (kernel/memory/ps4_direct_mem.c) over the real arena. It is the regression suite for the
// review findings fixed in docs/m1/memory-fixes-1.md.
func TestGuestVM(t *testing.T) {
	if runtime.GOARCH != "arm64" || runtime.GOOS != "darwin" {
		t.Skip("the guest arena is defined for arm64 macOS")
	}
	clang, err := exec.LookPath("clang")
	if err != nil {
		t.Skip("clang is required")
	}
	var inc []string
	for _, d := range []string{"core", "kernel/memory", "kernel/syscalls", "kernel/vfs", "kernel/threading", "modules/libkernel"} {
		inc = append(inc, "-I"+d)
	}
	bin := filepath.Join(t.TempDir(), "vm_test")
	args := append([]string{"-g", "-O1", "-w"}, inc...)
	args = append(args, "../../tests/memory_vm_test/vm_test.c", "../../tests/memory_vm_test/stubs.c",
		"core/nps5_vm.c", "core/nps5_mem.c", "kernel/memory/ps4_direct_mem.c", "-Wl,-undefined,dynamic_lookup", "-o", bin)
	if out, err := exec.Command(clang, args...).CombinedOutput(); err != nil {
		t.Fatalf("build: %v\n%s", err, out)
	}
	cmd := exec.Command(bin)
	done := make(chan struct{})
	var out []byte
	go func() { out, err = cmd.CombinedOutput(); close(done) }()
	select {
	case <-done:
	case <-time.After(120 * time.Second):
		_ = cmd.Process.Kill()
		t.Fatal("vm test timed out")
	}
	if err != nil || !strings.Contains(string(out), "VM OK") {
		t.Fatalf("vm test: %v\n%s", err, out)
	}
}

// TestAstroMaps builds and runs tests/memory_vm_test/astro_maps.c: the memory shape of ASTRO BOT (PPSA21564) on arm64
// macOS in base address mode. 2 GiB at the fixed guest address 0x300000000, 3.2 GB of direct memory at the fixed
// guest address 0x1000000000, and flexible_memory_size 343,932,928 bytes.
func TestAstroMaps(t *testing.T) {
	if runtime.GOARCH != "arm64" || runtime.GOOS != "darwin" {
		t.Skip("the guest arena is defined for arm64 macOS")
	}
	clang, err := exec.LookPath("clang")
	if err != nil {
		t.Skip("clang is required")
	}
	var inc []string
	for _, d := range []string{"core", "kernel/memory", "kernel/syscalls", "kernel/vfs", "kernel/threading", "modules/libkernel"} {
		inc = append(inc, "-I"+d)
	}
	bin := filepath.Join(t.TempDir(), "astro_maps")
	args := append([]string{"-g", "-O1", "-w"}, inc...)
	args = append(args, "../../tests/memory_vm_test/astro_maps.c", "../../tests/memory_vm_test/stubs.c",
		"core/nps5_vm.c", "core/nps5_mem.c", "kernel/memory/ps4_direct_mem.c", "-Wl,-undefined,dynamic_lookup", "-o", bin)
	if out, err := exec.Command(clang, args...).CombinedOutput(); err != nil {
		t.Fatalf("build: %v\n%s", err, out)
	}
	out, err := exec.Command(bin).CombinedOutput()
	if err != nil || !strings.Contains(string(out), "ASTRO MAPS OK") {
		t.Fatalf("astro maps test: %v\n%s", err, out)
	}
}

// TestDiagFaultResolver: a fault a registered resolver claims (the AGC driver's write watch) is not a crash; an
// unclaimed one still is (docs/m3/gpu-followups.md, task 3).
func TestDiagFaultResolver(t *testing.T) {
	if runtime.GOARCH != "arm64" || runtime.GOOS != "darwin" {
		t.Skip("the guest arena is defined for arm64 macOS")
	}
	clang, err := exec.LookPath("clang")
	if err != nil {
		t.Skip("clang is required")
	}
	bin := filepath.Join(t.TempDir(), "resolver_test")
	args := []string{"-g", "-O1", "-w", "-Icore", "-Ikernel/memory", "-Ikernel/syscalls", "-Ikernel/vfs", "-Ikernel/threading",
		"../../tests/memory_vm_test/resolver_test.c", "core/nps5_diag.c", "-Wl,-undefined,dynamic_lookup", "-o", bin}
	if out, err := exec.Command(clang, args...).CombinedOutput(); err != nil {
		t.Fatalf("build: %v\n%s", err, out)
	}
	env := append(os.Environ(), "NPS5_NO_BUNDLE=1", "NPS5_LOG=off")
	cmd := exec.Command(bin)
	cmd.Env = env
	if out, err := cmd.CombinedOutput(); err != nil || !strings.Contains(string(out), "RESOLVER OK") {
		t.Fatalf("claimed faults: %v\n%s", err, out)
	}
	cmd = exec.Command(bin, "wild")
	cmd.Env = env
	out, err := cmd.CombinedOutput()
	if err == nil || strings.Contains(string(out), "FAIL") {
		t.Fatalf("an unclaimed fault must still kill the process: %v\n%s", err, out)
	}
}

// TestHostAccessHooks: what the runtime owes a library that write-protects or read-traps guest pages (the AGC write
// watch, docs/m3/writewatch.md): faulting stores from many threads, loads that wait in the handler for another thread,
// system calls into protected pages, and that a fault inside the resolver or an unclaimed fault still ends the process.
func TestHostAccessHooks(t *testing.T) {
	if runtime.GOARCH != "arm64" || runtime.GOOS != "darwin" {
		t.Skip("the guest arena is defined for arm64 macOS")
	}
	clang, err := exec.LookPath("clang")
	if err != nil {
		t.Skip("clang is required")
	}
	bin := filepath.Join(t.TempDir(), "watch_test")
	args := []string{"-g", "-O1", "-w", "-Icore", "-Ikernel/memory", "-Ikernel/syscalls", "-Ikernel/vfs", "-Ikernel/threading",
		"../../tests/memory_vm_test/watch_test.c", "core/nps5_diag.c", "core/nps5_mem.c", "-Wl,-undefined,dynamic_lookup", "-o", bin}
	if out, err := exec.Command(clang, args...).CombinedOutput(); err != nil {
		t.Fatalf("build: %v\n%s", err, out)
	}
	env := append(os.Environ(), "NPS5_NO_BUNDLE=1", "NPS5_LOG=off")
	run := func(arg ...string) (string, error, time.Duration) {
		cmd := exec.Command(bin, arg...)
		cmd.Env = env
		start := time.Now()
		out, err := cmd.CombinedOutput()
		return string(out), err, time.Since(start)
	}
	for i := 0; i < 5; i++ {
		if out, err, _ := run(); err != nil || !strings.Contains(out, "WATCH OK") {
			t.Fatalf("run %d: %v\n%s", i, err, out)
		}
	}
	for _, mode := range []string{"wild", "nested", "livelock"} {
		out, err, took := run(mode)
		if mode == "livelock" && !strings.Contains(out, "resolver livelock") {
			t.Fatalf("livelock: no diagnosis in the output:\n%s", out)
		}
		if err == nil || strings.Contains(out, "FAIL") {
			t.Fatalf("%s: the process must die: %v\n%s", mode, err, out)
		}
		if took > 10*time.Second {
			t.Fatalf("%s: took %v to die", mode, took)
		}
	}
}

// TestCheckedPointerTranslation: NPS5_CHECKED_PTR=1 turns a wild guest pointer in the HLE
// translation into a diagnosed stop; the default build stays an unchecked add (m5 of review 1).
func TestCheckedPointerTranslation(t *testing.T) {
	if runtime.GOARCH != "arm64" || runtime.GOOS != "darwin" {
		t.Skip("the guest arena is defined for arm64 macOS")
	}
	clang, err := exec.LookPath("clang")
	if err != nil {
		t.Skip("clang is required")
	}
	build := func(name string, extra ...string) string {
		bin := filepath.Join(t.TempDir(), name)
		args := append([]string{"-O1", "-w", "-Icore"}, extra...)
		args = append(args, "../../tests/memory_vm_test/ptrcheck.c", "core/nps5_mem.c", "-o", bin)
		if out, err := exec.Command(clang, args...).CombinedOutput(); err != nil {
			t.Fatalf("build %s: %v\n%s", name, err, out)
		}
		return bin
	}
	run := func(bin, what string) (string, error) {
		out, err := exec.Command(bin, what).CombinedOutput()
		return string(out), err
	}
	checked, plain := build("checked", "-DNPS5_CHECKED_PTR=1"), build("plain")
	for _, bin := range []string{checked, plain} {
		if out, err := run(bin, "good"); err != nil {
			t.Fatalf("valid pointer and NULL through %s: %v\n%s", filepath.Base(bin), err, out)
		}
	}
	for _, what := range []string{"wild", "neg"} {
		out, err := run(checked, what)
		if err == nil || !strings.Contains(out, "outside the guest window") {
			t.Errorf("checked build, %s pointer: err=%v out=%q", what, err, out)
		}
		if out, err := run(plain, what); err != nil || !strings.Contains(out, "returned") {
			t.Errorf("default build, %s pointer must stay unchecked: err=%v out=%q", what, err, out)
		}
	}
}

// buildVMProgram builds a tests/memory_vm_test program against the VM extent manager, the arena and the
// direct-memory layer (as TestGuestVM does).
func buildVMProgram(t *testing.T, src string) string {
	t.Helper()
	if runtime.GOARCH != "arm64" || runtime.GOOS != "darwin" {
		t.Skip("the guest arena is defined for arm64 macOS")
	}
	clang, err := exec.LookPath("clang")
	if err != nil {
		t.Skip("clang is required")
	}
	var inc []string
	for _, d := range []string{"core", "kernel/memory", "kernel/syscalls", "kernel/vfs", "kernel/threading", "modules/libkernel"} {
		inc = append(inc, "-I"+d)
	}
	bin := filepath.Join(t.TempDir(), strings.TrimSuffix(filepath.Base(src), ".c"))
	args := append([]string{"-g", "-O1", "-w"}, inc...)
	args = append(args, "../../tests/memory_vm_test/"+src, "../../tests/memory_vm_test/stubs.c",
		"core/nps5_vm.c", "core/nps5_mem.c", "kernel/memory/ps4_direct_mem.c", "-Wl,-undefined,dynamic_lookup", "-o", bin)
	if out, err := exec.Command(clang, args...).CombinedOutput(); err != nil {
		t.Fatalf("build: %v\n%s", err, out)
	}
	return bin
}

func runVMProgram(t *testing.T, bin string, env []string, args ...string) (string, error) {
	return runVMProgramFor(t, 180*time.Second, bin, env, args...)
}

func runVMProgramFor(t *testing.T, limit time.Duration, bin string, env []string, args ...string) (string, error) {
	t.Helper()
	cmd := exec.Command(bin, args...)
	cmd.Env = append(os.Environ(), env...)
	var out []byte
	var err error
	done := make(chan struct{})
	go func() { out, err = cmd.Output(); close(done) }()
	select {
	case <-done:
	case <-time.After(limit):
		_ = cmd.Process.Kill()
		t.Fatalf("%s %v timed out", filepath.Base(bin), args)
	}
	return string(out), err
}

// TestFastmapDifferential: NPS5_DMEM_FASTMAP=1 (indexed extent and direct-mapping lookups, lazy crash-handler
// snapshot) against the linear walks on randomized synthetic map / unmap / protect / query / rename / alias /
// release sequences (tests/memory_vm_test/fastmap_test.c). The transcripts (every result, every hook call in
// order, periodic full dumps of the extent list, the direct-memory blocks and the snapshot) must be identical, and
// the fast runs check their indexes against the lists after every call.
func TestFastmapDifferential(t *testing.T) {
	bin := buildVMProgram(t, "fastmap_test.c")
	seeds := []string{"1", "2", "3", "4"}
	calls := "3000"
	if testing.Short() {
		seeds, calls = seeds[:2], "1000"
	}
	modes := []struct {
		name string
		env  []string
	}{
		{"fast", []string{"NPS5_DMEM_FASTMAP=1"}},
		{"fast-snap0", []string{"NPS5_DMEM_FASTMAP=1", "NPS5_DMEM_FASTMAP_SNAP_MS=0"}},
		{"fast-snap60s", []string{"NPS5_DMEM_FASTMAP=1", "NPS5_DMEM_FASTMAP_SNAP_MS=60000"}},
	}
	for _, seed := range seeds {
		ref, err := runVMProgram(t, bin, []string{"NPS5_DMEM_FASTMAP=0"}, seed, calls)
		if err != nil || !strings.HasSuffix(ref, "FASTMAP DONE\n") {
			t.Fatalf("seed %s, switch off: %v\n%s", seed, err, tail(ref, 20))
		}
		if n := strings.Count(ref, "\nmapd "); n < 300 {
			t.Fatalf("seed %s: only %d direct map calls in the transcript", seed, n)
		}
		for _, m := range modes {
			got, err := runVMProgram(t, bin, m.env, seed, calls)
			if err != nil || strings.Contains(got, "CHECK FAIL") {
				t.Errorf("seed %s, %s: %v\n%s", seed, m.name, err, grepLines(got, "CHECK FAIL", 10))
				continue
			}
			if got != ref {
				t.Errorf("seed %s, %s: transcript differs from the switch-off run: %s", seed, m.name, firstDiff(ref, got))
			}
		}
	}
}

// The existing VM suites with the switch on: same expectations. vm_test's hook section (a checker thread reading
// every registered page under the hook lock while three threads churn maps) takes minutes on a busy host in either
// mode, so this one is long and not in -short.
func TestGuestVMFastmap(t *testing.T) {
	if testing.Short() {
		t.Skip("long: vm_test's hook churn section")
	}
	out, err := runVMProgramFor(t, 8*time.Minute, buildVMProgram(t, "vm_test.c"), []string{"NPS5_DMEM_FASTMAP=1"})
	if err != nil || !strings.Contains(out, "VM OK") {
		t.Fatalf("vm test with NPS5_DMEM_FASTMAP=1: %v\n%s", err, out)
	}
}

func TestAstroMapsFastmap(t *testing.T) {
	out, err := runVMProgram(t, buildVMProgram(t, "astro_maps.c"), []string{"NPS5_DMEM_FASTMAP=1"})
	if err != nil || !strings.Contains(out, "ASTRO MAPS OK") {
		t.Fatalf("astro maps test with NPS5_DMEM_FASTMAP=1: %v\n%s", err, out)
	}
}

func tail(s string, n int) string {
	l := strings.Split(strings.TrimRight(s, "\n"), "\n")
	if len(l) > n {
		l = l[len(l)-n:]
	}
	return strings.Join(l, "\n")
}

func grepLines(s, sub string, n int) string {
	var r []string
	for _, l := range strings.Split(s, "\n") {
		if strings.Contains(l, sub) && len(r) < n {
			r = append(r, l)
		}
	}
	return strings.Join(r, "\n")
}

func firstDiff(a, b string) string {
	la, lb := strings.Split(a, "\n"), strings.Split(b, "\n")
	for i := 0; i < len(la) && i < len(lb); i++ {
		if la[i] != lb[i] {
			return fmt.Sprintf("line %d: off %q, on %q", i+1, la[i], lb[i])
		}
	}
	return fmt.Sprintf("lengths %d vs %d lines", len(la), len(lb))
}

// TestDmemRanges: NPS5_DMEM_RANGES=1 (console range semantics for direct memory: a release frees exactly its range, a
// map may span adjacent allocations) on synthetic sequences, and the same sequences with the word off as the negative
// control (whole-allocation release, a map inside one allocation only). tests/memory_vm_test/dmem_ranges_test.c.
func TestDmemRanges(t *testing.T) {
	bin := buildVMProgram(t, "dmem_ranges_test.c")
	for _, c := range []struct {
		mode string
		env  []string
	}{
		{"ranges", []string{"NPS5_DMEM_RANGES=1"}},
		{"ranges", []string{"NPS5_DMEM_RANGES=1", "NPS5_DMEM_FASTMAP=1", "NPS5_DMEM_TRACE=1"}},
		{"legacy", []string{"NPS5_DMEM_RANGES=0"}},
		{"legacy", []string{"NPS5_DMEM_RANGES=0", "NPS5_DMEM_TRACE=1"}},
	} {
		out, err := runVMProgram(t, bin, c.env, c.mode)
		if err != nil || !strings.Contains(out, "DMEM RANGES OK") {
			t.Errorf("%s %v: %v\n%s", c.mode, c.env, err, out)
		}
	}
	// The mode and the word must agree: a ranges run without the word fails (the test checks it is not vacuous).
	if out, err := runVMProgram(t, bin, []string{"NPS5_DMEM_RANGES=0"}, "ranges"); err == nil || strings.Contains(out, "DMEM RANGES OK") {
		t.Errorf("ranges mode without the word must fail:\n%s", out)
	}
}
