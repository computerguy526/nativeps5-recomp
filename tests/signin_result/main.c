// NPS5_SIGNIN_RESULT_BYTES: sceSigninDialogGetResult writes only the first n bytes (Cronos: 16), the whole struct otherwise.
// Build + run: tests/signin_result/run.sh (host clang, the module's .c compiled in; no guest code).
#include "ps4_signin_dialog.h"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void finish_dialog(void) {
    OrbisSigninDialogParam p = {0};
    p.baseParam.size = sizeof(p);
    assert(sceSigninDialogInitialize() == 0);
    assert(sceSigninDialogOpen(&p) == 0);
    assert(sceSigninDialogUpdateStatus() == ORBIS_COMMON_DIALOG_STATUS_FINISHED);
}

// The guest buffer: a 16-byte result followed by canary bytes that must survive the call when the word says 16.
static size_t written_bytes(void) {
    unsigned char buf[sizeof(OrbisSigninDialogResult) + 16];
    memset(buf, 0xA5, sizeof(buf));
    finish_dialog();
    assert(sceSigninDialogGetResult((OrbisSigninDialogResult *)buf) == 0);
    assert(((OrbisSigninDialogResult *)buf)->result == ORBIS_COMMON_DIALOG_RESULT_OK);
    assert(sceSigninDialogTerminate() == 0);
    size_t last = 0;
    for (size_t i = 0; i < sizeof(buf); i++)
        if (buf[i] != 0xA5) last = i + 1;
    return last;
}

int main(void) {
    unsetenv("NPS5_SIGNIN_RESULT_BYTES");
    assert(nps5_signin_result_bytes() == sizeof(OrbisSigninDialogResult));
    assert(written_bytes() <= sizeof(OrbisSigninDialogResult));
    assert(written_bytes() > 16); // the old behaviour writes past 16 (pad / userData / reserved are zero)

    setenv("NPS5_SIGNIN_RESULT_BYTES", "16", 1);
    assert(nps5_signin_result_bytes() == 16);
    assert(written_bytes() <= 16); // Cronos: bytes 16.. of the guest's stack stay untouched

    setenv("NPS5_SIGNIN_RESULT_BYTES", "2", 1); // too small for the result field: the whole struct
    assert(nps5_signin_result_bytes() == sizeof(OrbisSigninDialogResult));
    setenv("NPS5_SIGNIN_RESULT_BYTES", "4096", 1); // larger than the struct: the whole struct
    assert(nps5_signin_result_bytes() == sizeof(OrbisSigninDialogResult));
    setenv("NPS5_SIGNIN_RESULT_BYTES", "", 1);
    assert(nps5_signin_result_bytes() == sizeof(OrbisSigninDialogResult));
    printf("signin_result: PASSED\n");
    return 0;
}
