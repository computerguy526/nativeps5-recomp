// SPDX-License-Identifier: GPL-2.0-or-later

package recompruntime

import (
	"os"
	"os/exec"
	"path/filepath"
	"runtime"
	"strings"
	"testing"
	"time"
)

func aioClang(t *testing.T) string {
	t.Helper()
	if runtime.GOOS != "darwin" {
		t.Skip("macOS host tests")
	}
	clang, err := exec.LookPath("clang")
	if err != nil {
		t.Skip("clang is required")
	}
	return clang
}

// TestAioPublishOrder: result-struct publication order (kernel/aio/ps4_aio_publish.h), default and NPS5_AIO_ORDER=1.
func TestAioPublishOrder(t *testing.T) {
	clang := aioClang(t)
	bin := filepath.Join(t.TempDir(), "aio_publish_test")
	args := []string{"-g", "-O1", "-w", "-Icore", "-Ikernel/aio", "../../tests/memory_vm_test/aio_publish_test.c", "-o", bin}
	if out, err := exec.Command(clang, args...).CombinedOutput(); err != nil {
		t.Fatalf("build: %v\n%s", err, out)
	}
	cmd := exec.Command(bin)
	out, err := cmd.CombinedOutput()
	if err != nil || !strings.Contains(string(out), "AIO OK") {
		t.Fatalf("aio publish test: %v\n%s", err, out)
	}
}

// TestAioSynthetic builds kernel/aio/ps4_aio.c standalone (-DPS4_AIO_TEST: synthetic guest + host I/O) and runs
// it in both modes: legacy (NPS5_AIO_ORDER=0) and ordered (NPS5_AIO_ORDER=1: cancel/abort states, ID reuse,
// EAGAIN on exhaustion, cancel racing in-flight I/O), plain and under ThreadSanitizer.
func TestAioSynthetic(t *testing.T) {
	clang := aioClang(t)
	for _, san := range []string{"", "thread"} {
		name := "plain"
		args := []string{"-std=gnu11", "-g", "-O1", "-w", "-pthread", "-DPS4_AIO_TEST", "-Ikernel/aio"}
		if san != "" {
			name = san
			args = append(args, "-fsanitize="+san)
		}
		t.Run(name, func(t *testing.T) {
			bin := filepath.Join(t.TempDir(), "aio_test")
			if out, err := exec.Command(clang, append(args, "kernel/aio/ps4_aio.c", "-o", bin)...).CombinedOutput(); err != nil {
				t.Fatalf("build: %v\n%s", err, out)
			}
			for _, order := range []string{"0", "1"} {
				cmd := exec.Command(bin)
				cmd.Env = append(os.Environ(), "NPS5_AIO_ORDER="+order)
				done := make(chan struct{})
				var out []byte
				var err error
				go func() { out, err = cmd.CombinedOutput(); close(done) }()
				select {
				case <-done:
					if err != nil {
						t.Fatalf("NPS5_AIO_ORDER=%s: %v\n%s", order, err, out)
					}
				case <-time.After(90 * time.Second):
					_ = cmd.Process.Kill()
					t.Fatalf("NPS5_AIO_ORDER=%s: timeout", order)
				}
			}
		})
	}
}
