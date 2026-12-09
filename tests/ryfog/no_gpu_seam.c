// Test-only (tools/ryfog_test.sh copies it into the CPU-only test build): the GPU seam functions a build without
// NPS5_HAVE_ANYPS5_AGC does not define but the runtime references weakly (m1_native_build.sh refuses to stub nps5_*
// symbols). They answer "no GPU" here; the synthetic program never reaches a GPU path.
#include <stdbool.h>
#include <stdint.h>
void *nps5_kyty_lib_handle(void) { return 0; }
bool nps5_kyty_active(void) { return false; }
int nps5_kyty_discard_for_overwrite(uint64_t addr, uint64_t size) {
    (void)addr;
    (void)size;
    return 0;
}
void nps5_framerate_hotkey(void) {}
