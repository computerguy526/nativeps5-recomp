package emitter

import (
	"os"
	"path/filepath"
	"regexp"
	"strings"
	"testing"

	"ps4-recomp/pkg/elfloader"
)

// Every m2-hlesys name binds by plain name and by NID, and has a C definition in the runtime
// (a bound name without a definition would be a link error in every translated title).
func TestHlesysShimsBindByNameAndNID(t *testing.T) {
	for _, n := range hlesysShims {
		want := "shim_" + n
		if got, ok := LookupShim(n); !ok || got != want {
			t.Errorf("LookupShim(%q) = %q,%v want %q", n, got, ok, want)
		}
		nid := elfloader.CalculateNID(n)
		if nid == "" {
			t.Errorf("no NID for %q", n)
			continue
		}
		if got, ok := LookupShim(nid + "#A#B"); !ok || got != want {
			t.Errorf("LookupShim(NID %s of %q) = %q,%v want %q", nid, n, got, ok, want)
		}
	}
}

// NIDs as they appear in the PPSA30552 import table (names only; no game bytes).
func TestHlesysShimsTitleNIDs(t *testing.T) {
	cases := []struct{ name, nid string }{
		{"pthread_attr_setsolosched_np", "2+pVfgiEd7A"},
	}
	for _, c := range cases {
		if got := elfloader.CalculateNID(c.name); got != c.nid {
			t.Errorf("NID(%s) = %s want %s", c.name, got, c.nid)
		}
		if got, ok := LookupShim(c.nid + "#H#I"); !ok || got != "shim_"+c.name {
			t.Errorf("LookupShim(%s) = %q,%v", c.nid, got, ok)
		}
	}
}

func TestHlesysShimsAreDefinedInRuntime(t *testing.T) {
	root := filepath.Join("..", "runtime")
	defs := map[string]bool{}
	re := regexp.MustCompile(`(?m)^(?:static\s+)?void\s+(shim_[A-Za-z0-9_]+)\s*\(\s*GuestContext`)
	_ = filepath.Walk(root, func(p string, info os.FileInfo, err error) error {
		if err != nil || info.IsDir() {
			return nil
		}
		if ext := filepath.Ext(p); ext != ".c" && ext != ".m" && ext != ".h" {
			return nil
		}
		b, rerr := os.ReadFile(p)
		if rerr != nil {
			return nil
		}
		for _, m := range re.FindAllStringSubmatch(string(b), -1) {
			if !strings.HasSuffix(p, ".h") {
				defs[m[1]] = true
			}
		}
		return nil
	})
	for _, n := range hlesysShims {
		if !defs["shim_"+n] {
			t.Errorf("shim_%s has no definition under pkg/runtime", n)
		}
	}
}

// The five libSceSaveData / thirteen AudioOut2 / thirteen Ampr names the title imports.
func TestHlesysTitleImportsBound(t *testing.T) {
	for _, n := range []string{
		"sceSaveDataCreateTransactionResource", "sceSaveDataMount3", "sceSaveDataPrepare", "sceSaveDataCommit", "sceSaveDataUmount2",
		"sceAudioOut2PortDestroy", "sceAudioOut2Initialize", "sceAudioOut2PortSetAttributes", "sceAudioOut2PortGetState",
		"sceAudioOut2ContextAdvance", "sceAudioOut2ContextPush", "sceAudioOut2UserCreate", "sceAudioOut2PortCreate",
		"sceAudioOut2ContextResetParam", "sceAudioOut2ContextQueryMemory", "sceAudioOut2ContextCreate",
		"sceAudioOut2ContextDestroy", "sceAudioOut2UserDestroy",
		"sceAmprCommandBufferConstructor", "sceAmprCommandBufferDestructor", "sceAmprCommandBufferReset",
		"sceAmprCommandBufferSetBuffer", "sceAmprCommandBufferClearBuffer", "sceAmprCommandBufferGetSize",
		"sceAmprCommandBufferGetCurrentOffset", "sceAmprCommandBufferWriteKernelEventQueue_04_00",
		"sceAmprAprCommandBufferConstructor", "sceAmprAprCommandBufferDestructor", "sceAmprAprCommandBufferReadFile",
		"sceAmprMeasureCommandSizeWriteKernelEventQueue_04_00", "sceAmprMeasureCommandSizeReadFile",
		"sceAjmBatchInitialize", "sceAjmBatchJobInitialize", "sceAjmBatchStart", "sceAjmBatchJobDecode", "sceAjmBatchJobClearContext",
		"sceKernelSetPrtAperture", "sceKernelIsTrinityMode", "sceCoredumpWriteUserString", "sceKernelAddAmprEvent",
		"sceCoredumpSetUserDataType", "sceKernelAprResolveFilepathsToIdsAndFileSizes",
		"sceKernelAprSubmitCommandBufferAndGetResult", "sceKernelAprWaitCommandBuffer",
	} {
		if _, ok := LookupShim(n); !ok {
			t.Errorf("%s is not bound", n)
		}
		if _, ok := LookupShim(elfloader.CalculateNID(n) + "#X#Y"); !ok {
			t.Errorf("NID of %s is not bound", n)
		}
	}
}

// astro-hle2: every Astro stub name has a C definition and binds by name and by NID.
func TestAstroStubsDefinedAndBound(t *testing.T) {
	defs := map[string]bool{}
	re := regexp.MustCompile(`(?m)(?:void\s+shim_(\w+)\s*\(GuestContext|^(?:FIXED|J_CTOR|J_THIS|J_CONST)\((\w+))`)
	// The sce::Json names of the list are implemented in libSceJson2/ps4_json2.c (astro-boot);
	// the sceFont glyph API (sceFontGenerateCharGlyph and friends) moved to libSceFont/ps4_font.c.
	for _, f := range []string{"../runtime/modules/libSceAstroStubs/nps5_astro_stubs.c", "../runtime/modules/libSceJson2/ps4_json2.c", "../runtime/modules/libSceFont/ps4_font.c"} {
		src, err := os.ReadFile(f)
		if err != nil {
			t.Fatal(err)
		}
		for _, m := range re.FindAllStringSubmatch(string(src), -1) {
			defs[m[1]+m[2]] = true
		}
	}
	for _, n := range astroStubShims {
		if !defs[n] {
			t.Errorf("%s has no definition in nps5_astro_stubs.c, ps4_json2.c or ps4_font.c", n)
		}
		if _, ok := LookupShim(n); !ok {
			t.Errorf("%s is not bound", n)
		}
		if _, ok := LookupShim(elfloader.CalculateNID(n) + "#X#Y"); !ok {
			t.Errorf("NID of %s is not bound", n)
		}
	}
}

// libScePsml base API (PSSR 1): every NID of the KytyPS5 table binds by NID, Initialize to the not-trinity shim and the
// rest to the not-initialized shim; the 13 NIDs seen imported by a title are all covered (they were
// bound to the abort stub before); the Mfsr2 (PSSR 2) bindings are unchanged.
func TestHlesysPsmlBaseNIDs(t *testing.T) {
	if got, ok := LookupShim(psmlInitializeNID + "#A#B"); !ok || got != "shim_psml_initialize" {
		t.Errorf("Psml Initialize %s -> %q,%v", psmlInitializeNID, got, ok)
	}
	if len(psmlNotInitializedNIDs) != 20 {
		t.Errorf("psml table has %d NIDs besides Initialize, want 20 (KytyPS5 libPsml.cpp)", len(psmlNotInitializedNIDs))
	}
	seen := map[string]bool{psmlInitializeNID: true}
	for _, nid := range psmlNotInitializedNIDs {
		if seen[nid] {
			t.Errorf("duplicate psml NID %s", nid)
		}
		seen[nid] = true
		if got, ok := LookupShim(nid + "#A#B"); !ok || got != "shim_psml_not_initialized" {
			t.Errorf("Psml NID %s -> %q,%v", nid, got, ok)
		}
	}
	seenImports := []string{"+2KpvixvL6E", "3WVD91e12ZQ", "AHalTX9wFZY", "ArakEpzsZo0", "FSGaTQze0UY", "GHna9-DvnUk", "GJY0MvuTcs8",
		"JaLBe0P3jSU", "LXq+6mIxpCw", "RUNLFro+qok", "eWoKNeB6V-k", "gxv3i+MTEzU", "jEevBXmagOQ"}
	for _, nid := range seenImports {
		if got, ok := LookupShim(nid + "#A#B"); !ok || !strings.HasPrefix(got, "shim_psml_") || strings.Contains(got, "mfsr2") {
			t.Errorf("seen import %s -> %q,%v", nid, got, ok)
		}
	}
	if got, _ := LookupShim("o+NM86gEwFE#A#B"); got != "shim_psml_mfsr2_initialize" {
		t.Errorf("Mfsr2 Initialize rebound to %q", got)
	}
	if got, ok := LookupShim("sceKernelIsTrinityMode"); !ok || got != "shim_sceKernelIsTrinityMode" {
		t.Errorf("sceKernelIsTrinityMode -> %q,%v", got, ok)
	}
	src, err := os.ReadFile(filepath.Join("..", "runtime", "modules", "libSceHlesys", "nps5_hlesys.c"))
	if err != nil {
		t.Fatal(err)
	}
	for _, fn := range []string{"shim_psml_initialize", "shim_psml_not_initialized"} {
		if !regexp.MustCompile(`(?m)^void\s+` + fn + `\s*\(\s*GuestContext`).Match(src) {
			t.Errorf("%s not defined in nps5_hlesys.c", fn)
		}
	}
}

// PS5 system-library additions (2026-12): each binds by name and by the NID derived from it (the
// NIDs the imports carry: SJ3i0DXP8vg, SkEwpiu3tZg, 5ldnD16rYZw, JkdNCocpu1M, dFym5b41JLU, ...).
func TestPS5SysAdditionsBound(t *testing.T) {
	want := map[string]string{
		"sceAjmBatchJobDecodeSplit":             "SJ3i0DXP8vg",
		"sceAjmBatchJobSetGaplessDecode":        "SkEwpiu3tZg",
		"sceAjmBatchJobSetResampleParametersEx": "5ldnD16rYZw",
		"sceAjmBatchJobGetResampleInfo":         "JkdNCocpu1M",
		"sceKernelSyncOnAddressWait8":           "dFym5b41JLU",
		"sceKernelSyncOnAddressWait16":          "XgVs4jRehcY",
		"sceKernelSyncOnAddressWait32":          "B2n8aDorSH4",
		"sceKernelSyncOnAddressWait64":          "PZQhiiLXRFs",
		"sceKernelClockGetres":                  "wRYVA5Zolso",
		"sceCoredumpUnregisterCoredumpHandler":  "fFkhOgztiCA",
		"getargc":                               "iKJMWrAumPE",
		"inet_ntop":                             "5jRCs2axtr4",
		"_sceLibcInternalThreadDtors":           "OQ-dzhlnM28",
		"_sceLibcInternalForceTlsDestructor":    "tB59hFLH3SA",
		"sceNetSendmsg":                         "2eKbgcboJso",
		"sceTextToSpeech2Initialize":            "UOjiprYwVNw",
		"sceTextToSpeech2Open":                  "X0HZNbSiqyg",
		"sceTextToSpeech2Speak":                 "8ntsRd07EQA",
		"sceTextToSpeech2Cancel":                "2jiIxUmcsGo",
		"sceTextToSpeech2Close":                 "t4e879M-cSw",
		"sceTextToSpeech2GetSpeechStatus":       "08JSg9p6bgQ",
		"sceSystemGestureUpdateTouchRecognizer": "j4h82CQWENo",
		"_ZN3sce4Json14InitParameter2C2Ev":      "GvGvswb0v34",
		"_ZN3sce4Json18InitParameterRtti216setAllocatorRttiEPNS0_14AllocParamRttiEPv":           "W72B9ylU2JA",
		"_ZN3sce4Json14InitParameter225setSpecialFloatFormatTypeENS0_22SpecialFloatFormatTypeE": "WVZBP4IyM+E",
	}
	for n, nid := range want {
		if got := elfloader.CalculateNID(n); got != nid {
			t.Errorf("NID of %s = %s, want %s", n, got, nid)
		}
		s, ok := LookupShim(nid + "#X#Y")
		if !ok || s != "shim_"+n {
			t.Errorf("%s: NID %s binds to %q (%v), want shim_%s", n, nid, s, ok, n)
		}
	}
}
