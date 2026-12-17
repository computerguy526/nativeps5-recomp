// SPDX-License-Identifier: GPL-2.0-or-later
// Start guard of a translated title (nps5_buildguard.c): the game's eboot is the one this binary was translated from, and
// the app's files (and the game files its seal recorded) are intact.
#pragma once
#include <stddef.h>

// Checks with explicit inputs (tests). built: whole-file SHA-256 hex of the eboot the code came from ("" = skip identity);
// app0: the game folder (NULL = skip game checks); seal_path: Contents/Resources/nps5-seal.txt (NULL = none);
// cache_path: the verify cache (NULL = no cache); mode: NULL, "full" (trust no cached hash) or "porting" (warn only).
// Returns 0 ok, 1 problems under porting (msg filled), 78 refused (msg filled). *checked = files looked at.
int nps5_buildguard_check(const char *built, const char *app0, const char *seal_path, const char *cache_path,
                          const char *mode, char *msg, size_t cap, int *checked);
// kind 'f' = SHA-256 of the file, 's' = sampled hash (nativeps5 scripts/nps5lib/appseal.py sample_sha). 0 ok, -1 unreadable.
int nps5_bg_digest_file(const char *path, char kind, char out[65]);
// nps5canon/1 canonical build ID of an eboot (SELF / fake-signed SELF / ELF). 0 ok, -1 none.
int nps5_bg_canon_file(const char *path, char out[65]);
// Reads the environment (NPS5_APP0_DIR / PS4_APP_DIR, NPS5_VERIFY, NPS5_VERIFY_CACHE), checks, and exits 78 on a refusal.
// Called by recomp_init_runtime_file before the guest image is loaded.
void nps5_buildguard_start(void);
