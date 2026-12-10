package emitter

import (
	"os"
	"path/filepath"
	"regexp"
	"testing"

	"ps4-recomp/pkg/elfloader"
)

// The libSceUlt imports a Unity PS5 player module carries (NIDs as imported, library letter F) bind to the
// nps5_ult shims; before, they were unbound (shim_unresolved_stub).
func TestUltShimsBindByNID(t *testing.T) {
	want := map[string]string{
		"grs2pbc2awM": "shim_nps5_ult_runtime_get_work_area_size",
		"jw9FkZBXo-g": "shim_nps5_ult_runtime_create",
		"-gxcs521SvA": "shim_nps5_ult_runtime_destroy",
		"WIWV1Qd7PFU": "shim_nps5_ult_wqpool_get_work_area_size",
		"YiHujOG9vXY": "shim_nps5_ult_wqpool_create",
		"or55417wcDk": "shim_nps5_ult_wqpool_destroy",
		"mmt8Sa6tL6c": "shim_nps5_ult_mutex_create",
		"jW+HnafeS3Y": "shim_nps5_ult_mutex_destroy",
		"8hEGkR1pfr8": "shim_nps5_ult_mutex_lock",
		"jOsUG0BJI-Y": "shim_nps5_ult_mutex_trylock",
		"h0XebKiMBtk": "shim_nps5_ult_mutex_unlock",
	}
	if len(want) != len(ultShims) {
		t.Fatalf("table has %d rows, test expects %d", len(ultShims), len(want))
	}
	for _, s := range ultShims {
		nid := elfloader.CalculateNID(s.Export)
		if want[nid] != s.Shim {
			t.Errorf("%s: NID %s -> %q in the table, test expects %q", s.Export, nid, s.Shim, want[nid])
		}
		if name, ok := elfloader.ResolveNID(nid); !ok || name != s.Export {
			t.Errorf("NID %s resolves to %q,%v, want %s", nid, name, ok, s.Export)
		}
	}
	for nid, shim := range want {
		if got, ok := LookupShim(nid + "#F#F"); !ok || got != shim {
			t.Errorf("LookupShim(%s#F#F) = %q,%v, want %s", nid, got, ok, shim)
		}
	}
}

// Only the module's own export names bind: the Create names without the underscore (not exports of the
// system module) and Ult calls this module does not implement stay unbound.
func TestUltShimsNoExtraBindings(t *testing.T) {
	for _, n := range []string{"sceUltMutexCreate", "sceUltUlthreadRuntimeCreate", "sceUltWaitingQueueResourcePoolCreate",
		"_sceUltUlthreadCreate", "sceUltUlthreadJoin", "_sceUltSemaphoreCreate", "sceUltConditionVariableWait"} {
		if got, ok := LookupShim(elfloader.CalculateNID(n) + "#F#F"); ok {
			t.Errorf("%s binds to %q", n, got)
		}
		if got, ok := LookupShim(n); ok {
			t.Errorf("plain %s binds to %q", n, got)
		}
	}
}

func TestUltShimsDefinedInRuntime(t *testing.T) {
	src, err := os.ReadFile(filepath.Join("..", "runtime", "modules", "libSceUlt", "nps5_ult_shims.c"))
	if err != nil {
		t.Fatal(err)
	}
	for _, s := range ultShims {
		if !regexp.MustCompile(`(?m)^void\s+` + s.Shim + `\s*\(\s*GuestContext\s*\*\s*ctx\s*\)\s*\{`).Match(src) {
			t.Errorf("%s not defined in nps5_ult_shims.c", s.Shim)
		}
		// the unbound answer names the same export and NID
		if !regexp.MustCompile(`ULT_LEGACY\("` + regexp.QuoteMeta(s.Export) + `", "` + regexp.QuoteMeta(elfloader.CalculateNID(s.Export)) + `"\)`).Match(src) {
			t.Errorf("%s: ULT_LEGACY row does not name %s / %s", s.Shim, s.Export, elfloader.CalculateNID(s.Export))
		}
	}
}
