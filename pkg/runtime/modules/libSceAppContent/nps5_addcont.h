// SPDX-License-Identifier: GPL-2.0-or-later
//
// Add-ons (downloadable content) the title is entitled to: the manifest `nps5 build` bundles from the add-on packages the
// player keeps beside the game (Contents/Resources/addcont.tsv, format nps5addcont/1: ids only, no game content), read
// once. Both entitlement APIs answer from it: libSceNpEntitlementAccess (PS5: GetAddcontEntitlementInfo(List),
// GetEntitlementKey, nps5_addcont.c) and libSceAppContent (PS4 style: GetAddcontInfo(List), ps4_app_content.c).
//
//   NPS5_ADDCONT_MANIFEST=<file>   use this manifest instead of the bundled one
//   NPS5_ADDCONT_MANIFEST=off      no add-ons (as a build without add-on packages; also 0 / none)
//
// Without a manifest every query answers as before this module existed: no add-on is entitled.
#ifndef NPS5_ADDCONT_H
#define NPS5_ADDCONT_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define NPS5_ADDCONT_FORMAT "nps5addcont/1"
#define NPS5_ADDCONT_FILE_NAME "addcont.tsv"
#define NPS5_ADDCONT_MAX 2500          // ORBIS_APP_CONTENT_INFO_LIST_MAX_SIZE
#define NPS5_ADDCONT_LABEL_MAX 16      // entitlement label characters (SceNpUnifiedEntitlementLabel data[17])
#define NPS5_ADDCONT_CONTENT_ID_MAX 47

// SceNpEntitlementAccessPackageType / DownloadStatus (the libSceAppContent download status has the same values).
#define NPS5_ADDCONT_PACKAGE_PSAC 2   // additional content with extra data
#define NPS5_ADDCONT_PACKAGE_PSAL 3   // additional license (no extra data)
#define NPS5_ADDCONT_STATUS_NO_EXTRA_DATA 0
#define NPS5_ADDCONT_STATUS_INSTALLED 4

typedef struct Nps5Addcont {
  char label[NPS5_ADDCONT_LABEL_MAX + 1];
  char content_id[NPS5_ADDCONT_CONTENT_ID_MAX + 1];  // "" when the manifest has "-"
  uint32_t package_type;
  uint32_t download_status;
} Nps5Addcont;

// Parses manifest text (pure; for the loader and the tests). Rows that break a rule are skipped and counted in *bad;
// a text without the format line on its first non-empty line gives -1. Returns the number of rows stored (at most max).
int nps5_addcont_parse(const char *text, Nps5Addcont *out, int max, int *bad);

// The process-wide set, loaded on first use (NPS5_ADDCONT_MANIFEST, else <executable>/../Resources/addcont.tsv).
int nps5_addcont_count(void);
const Nps5Addcont *nps5_addcont_at(int i);
// Finds a label: compares at most `n` bytes of `label` (stops at NUL), as the guest's 17-byte label buffer.
const Nps5Addcont *nps5_addcont_find(const char *label, size_t n);
// Where the set came from ("" when none was read).
const char *nps5_addcont_source(void);

// Tests: forget the loaded set; the next query loads it again (with the environment as it is then).
void nps5_addcont_reset_for_test(void);

#ifdef __cplusplus
}
#endif

#endif
