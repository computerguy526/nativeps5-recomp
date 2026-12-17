// SPDX-License-Identifier: GPL-2.0-or-later
// Test driver of core/nps5_buildguard.c (pkg/runtime/buildguard_darwin_test.go):
//   driver check <built|-> <app0|-> <seal|-> <cache|-> <mode|->   prints "rc=<n> checked=<n> hashed=<n> msg=<...>"
//   driver digest <f|s> <file>                                      prints the digest
//   driver canon <file>                                             prints the canonical build ID or "none"
//   driver start                                                    nps5_buildguard_start() with nps5_input_sha256 = $T_BUILT
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "nps5_buildguard.h"

extern int nps5_bg_hashed;
char nps5_input_sha256[65];

static const char *arg(const char *s) { return strcmp(s, "-") ? s : NULL; }

int main(int argc, char **argv) {
    if (argc >= 7 && !strcmp(argv[1], "check")) {
        char msg[8192];
        int checked = 0;
        int rc = nps5_buildguard_check(arg(argv[2]) ? argv[2] : "", arg(argv[3]), arg(argv[4]), arg(argv[5]),
                                       arg(argv[6]), msg, sizeof msg, &checked);
        printf("rc=%d checked=%d hashed=%d msg=%s\n", rc, checked, nps5_bg_hashed, msg);
        return 0;
    }
    if (argc >= 4 && !strcmp(argv[1], "digest")) {
        char out[65];
        if (nps5_bg_digest_file(argv[3], argv[2][0], out)) return 2;
        printf("%s\n", out);
        return 0;
    }
    if (argc >= 3 && !strcmp(argv[1], "canon")) {
        char out[65];
        if (nps5_bg_canon_file(argv[2], out)) {
            printf("none\n");
            return 0;
        }
        printf("%s\n", out);
        return 0;
    }
    if (argc >= 2 && !strcmp(argv[1], "start")) {
        const char *b = getenv("T_BUILT");
        snprintf(nps5_input_sha256, sizeof nps5_input_sha256, "%s", b ? b : "");
        nps5_buildguard_start();
        printf("STARTED\n");
        return 0;
    }
    return 2;
}
