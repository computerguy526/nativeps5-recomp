package elfloader

import (
	"os"
	"path/filepath"
	"testing"
)

func getRetailEboot(t *testing.T) string {
	path := os.Getenv("PS4_RETAIL_EBOOT")
	if path == "" {
		t.Skip("Retail game eboot not provided (set PS4_RETAIL_EBOOT)")
	}
	return path
}

func TestCalculateNID(t *testing.T) {
	got := CalculateNID("_Z19testLibraryFunctionPcmi")
	if got != "66ZEpOB7184" {
		t.Fatalf("NID=%q", got)
	}
	if NIDPrefix("66ZEpOB7184#A#A") != "66ZEpOB7184" {
		t.Fatal(NIDPrefix("66ZEpOB7184#A#A"))
	}
}

func TestDecodeSCEID(t *testing.T) {
	id, ok := decodeSCEID("A")
	if !ok || id != 0 {
		t.Fatalf("A -> %d %v want 0", id, ok)
	}
	id, ok = decodeSCEID("B")
	if !ok || id != 1 {
		t.Fatalf("B -> %d %v want 1", id, ok)
	}
	id, ok = decodeSCEID("d")
	if !ok || id != 29 {
		t.Fatalf("d -> %d %v want 29", id, ok)
	}
}

func TestHogwartsImportLibNames(t *testing.T) {
	path := getRetailEboot(t)
	loaded, err := LoadELF(path)
	if err != nil {
		t.Skip(err)
	}
	if len(loaded.ImportLibs) == 0 {
		t.Fatal("expected DT_SCE_IMPORT_LIB names")
	}
	name := "WfAiBW8Wcek#d#c"
	lib := loaded.LibraryForNID(name)
	if lib == "d" || lib == "plaintext" {
		t.Fatalf("LibraryForNID(%s)=%q ImportLibs=%v", name, lib, loaded.ImportLibs)
	}
	if len(lib) < 4 {
		t.Fatalf("LibraryForNID(%s)=%q looks like an encoded id", name, lib)
	}
	t.Logf("%s -> %s (libs=%d)", name, lib, len(loaded.ImportLibs))
	if loaded.ProcParamAddr != 0x9800000 {
		t.Errorf("expected ProcParamAddr 0x9800000, got 0x%x", loaded.ProcParamAddr)
	}
	if loaded.CanaryAddr == 0 {
		t.Errorf("expected CanaryAddr to be allocated")
	}
}

func TestHogwartsCanaryResolution(t *testing.T) {
	ebootPath := getRetailEboot(t)
	fiosPath := filepath.Join(filepath.Dir(ebootPath), "sce_module", "libSceFios2.prx")
	main, err := LoadELF(ebootPath)
	if err != nil {
		t.Skip(err)
	}
	fios, err := LoadELF(fiosPath)
	if err != nil {
		t.Fatal(err)
	}
	nextBase := (main.MaxVAddr + 0xFFFF) &^ 0xFFFF
	if Overlaps(main, fios) {
		if err := fios.ApplyBias(nextBase - fios.MinVAddr); err != nil {
			t.Fatal(err)
		}
	}
	if err := MergeImages(main, fios); err != nil {
		t.Fatal(err)
	}
	var canaryRelocOffset uint64
	for _, rel := range fios.Relocations {
		canon, _ := ResolveNID(rel.SymName)
		if rel.SymName == "__stack_chk_guard" || canon == "__stack_chk_guard" {
			canaryRelocOffset = rel.Offset
			break
		}
	}
	if canaryRelocOffset == 0 {
		t.Fatal("no __stack_chk_guard relocation found in fios")
	}
	t.Logf("fios canaryRelocOffset = 0x%x", canaryRelocOffset)
	val := imgU64(main.MemoryImage, canaryRelocOffset)
	t.Logf("main.CanaryAddr = 0x%x", main.CanaryAddr)
	t.Logf("GOT entry at 0x%x = 0x%x", canaryRelocOffset, val)
	if val != main.CanaryAddr {
		t.Fatalf("expected 0x%x to point to main.CanaryAddr (0x%x), got 0x%x", canaryRelocOffset, main.CanaryAddr, val)
	}
	canaryInMem := imgU64(main.MemoryImage, val)
	t.Logf("Canary value at 0x%x = 0x%x", val, canaryInMem)
	if canaryInMem != 0x595e9fbd94fda766 {
		t.Fatalf("expected canary value 0x595e9fbd94fda766, got 0x%x", canaryInMem)
	}
}

func TestHogwartsFullCanaryInGuestImage(t *testing.T) {
	ebootPath := getRetailEboot(t)
	appDir := filepath.Dir(ebootPath)
	main, err := LoadELF(ebootPath)
	if err != nil {
		t.Skip(err)
	}
	refs := DiscoverCompanionModules(ebootPath, appDir, main.MemoryImage)
	var allCompanionExports []Symbol
	nextBase := (main.MaxVAddr + 0xFFFF) &^ 0xFFFF
	for _, ref := range refs {
		prxELF, err := LoadELF(ref.Path)
		if err != nil {
			continue
		}
		if Overlaps(main, prxELF) {
			if err := prxELF.ApplyBias(nextBase - prxELF.MinVAddr); err != nil {
				t.Fatal(err)
			}
		}
		if err := MergeImages(main, prxELF); err != nil {
			t.Fatal(err)
		}
		nextBase = (main.MaxVAddr + 0xFFFF) &^ 0xFFFF
		allCompanionExports = append(allCompanionExports, prxELF.ExportedFunctions()...)
	}
	if err := ResolveModuleRelocations(main, allCompanionExports); err != nil {
		t.Fatalf("ResolveModuleRelocations failed: %v", err)
	}
	for _, rel := range main.Relocations {
		if rel.Offset >= 0xa320500 && rel.Offset <= 0xa320520 {
			canon, _ := ResolveNID(rel.SymName)
			t.Logf("Reloc at 0x%x: SymName=%s, Canon=%s, Type=%d", rel.Offset, rel.SymName, canon, rel.Type)
		}
	}
	val := imgU64(main.MemoryImage, 0xa3203a8)
	t.Logf("Full merge: len=%d, main.CanaryAddr = 0x%x, [0xa3203a8] = 0x%x", main.MemoryImage.Size(), main.CanaryAddr, val)
	if val != main.CanaryAddr {
		t.Fatalf("expected 0xa3203a8 to point to 0x%x, got 0x%x", main.CanaryAddr, val)
	}
	if target := os.Getenv("UPDATE_GUEST_IMAGE_PATH"); target != "" {
		// Dense form (byte i = guest address i), as this fixture has always been written.
		dense := make([]byte, main.MemoryImage.End())
		for _, r := range main.MemoryImage.Regions() {
			copy(dense[r.Addr:], r.Data)
		}
		if err := os.WriteFile(target, dense, 0o644); err != nil {
			t.Fatalf("failed to update guest_image.bin: %v", err)
		}
		t.Logf("Updated %s (%d bytes)", target, len(dense))
	}
}

func TestResolveNID(t *testing.T) {
	// Test known Sony system NIDs
	tests := []struct {
		sym  string
		want string
	}{
		{"zr094EQ39Ww#BA#+", "__cxa_pure_virtual"},
		{"9BcDykPmo1I#-#K", "__error"},
		{"E6ao34wPw+U", "stat"},
	}
	for _, tc := range tests {
		got, ok := ResolveNID(tc.sym)
		if !ok || got != tc.want {
			t.Errorf("ResolveNID(%q) = %q, %v; want %q, true", tc.sym, got, ok, tc.want)
		}
	}
}


func TestLibraryForNIDPS5SecondID(t *testing.T) {
	l := &LoadedELF{ImportLibs: map[uint16]string{1: "libkernel", 2: "libc"}, LibIDSecond: true}
	if got := l.LibraryForNID("abc#C#B"); got != "libkernel" { // B=1
		t.Fatalf("ps5: %q", got)
	}
	l.LibIDSecond = false
	if got := l.LibraryForNID("abc#B#C"); got != "libkernel" {
		t.Fatalf("ps4: %q", got)
	}
}

// A merged module's imports are named through its own DT_SCE_IMPORT_LIB table: the same library id
// means different libraries in the executable and in a companion module.
func TestLibraryForImportMergedModule(t *testing.T) {
	main := &LoadedELF{ImportLibs: map[uint16]string{5: "libSceNet"}, LibIDSecond: true, MinVAddr: 0x400000, MaxVAddr: 0x1000000}
	mod := &LoadedELF{ImportLibs: map[uint16]string{5: "libSceUlt"}, LibIDSecond: true, MinVAddr: 0x1010000, MaxVAddr: 0x2000000}
	main.ModuleImportLibs = append(main.ModuleImportLibs,
		ModuleImportLibTable{Start: mod.MinVAddr, End: mod.MaxVAddr, Libs: mod.ImportLibs, LibIDSecond: mod.LibIDSecond})
	const sym = "8hEGkR1pfr8#F#F" // F = 5
	if got := main.LibraryForImport(0x1800000, sym); got != "libSceUlt" {
		t.Errorf("module import: %q, want libSceUlt", got)
	}
	if got := main.LibraryForImport(0x800000, sym); got != "libSceNet" {
		t.Errorf("executable import: %q, want libSceNet", got)
	}
	if got := main.LibraryForImport(0x2000000, sym); got != "libSceNet" { // End is exclusive
		t.Errorf("past the module: %q", got)
	}
	if got := main.LibraryForNID(sym); got != "libSceNet" { // unchanged: the image's own table
		t.Errorf("LibraryForNID: %q", got)
	}
	var nilImage *LoadedELF
	if got := nilImage.LibraryForImport(0x1800000, sym); got != "F" {
		t.Errorf("nil image: %q", got)
	}
	if got := main.LibraryForImport(0x1800000, "plainname"); got != "plaintext" {
		t.Errorf("plaintext: %q", got)
	}
}

// MergeImages records the merged module's table for its range (and the tables it carried itself).
func TestMergeImagesKeepsModuleImportLibs(t *testing.T) {
	dst := &LoadedELF{FileName: "main", MinVAddr: 0x1000, MaxVAddr: 0x9000, MemoryImage: NewImage(0, make([]byte, 0x9000)),
		ImportLibs: map[uint16]string{5: "libSceNet"}, LibIDSecond: true}
	inner := ModuleImportLibTable{Start: 0x30000, End: 0x31000, Libs: map[uint16]string{5: "libSceAjm"}, LibIDSecond: true}
	src := &LoadedELF{FileName: "companion.prx", MinVAddr: 0x10000, MaxVAddr: 0x16000,
		MemoryImage: NewImage(0x10000, make([]byte, 0x6000)), ImportLibs: map[uint16]string{5: "libSceUlt"}, LibIDSecond: true,
		Relocations:      []Relocation{{Offset: 0x12000, Type: R_X86_64_JUMP_SLOT, SymName: "8hEGkR1pfr8#F#F"}},
		ModuleImportLibs: []ModuleImportLibTable{inner}}
	if err := MergeImages(dst, src); err != nil {
		t.Fatal(err)
	}
	if len(dst.ModuleImportLibs) != 2 {
		t.Fatalf("tables %d, want 2", len(dst.ModuleImportLibs))
	}
	for addr, want := range map[uint64]string{0x12000: "libSceUlt", 0x30010: "libSceAjm", 0x2000: "libSceNet"} {
		if got := dst.LibraryForImport(addr, "8hEGkR1pfr8#F#F"); got != want {
			t.Errorf("0x%x: %q, want %q", addr, got, want)
		}
	}
}
