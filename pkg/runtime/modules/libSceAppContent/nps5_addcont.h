// SPDX-License-Identifier: GPL-2.0-or-later
//
// Add-ons (downloadable content) the title is entitled to: the manifest `nps5 build` bundles from the add-on packages the
// player keeps beside the game (Contents/Resources/addcont.tsv, format nps5addcont/1: ids only, no game content), read
// once. Format nps5addcont/2 adds a fifth column: the folder on this machine that holds a content add-on's files ("-" =
// none). sceAppContentAddcontMount mounts it read-only at /addcont<N>; a row whose folder is missing when the set is
// loaded is left out (logged), so a title is never told it owns content it cannot read (it would hang entering it). Both entitlement APIs answer from it: libSceNpEntitlementAccess (PS5: GetAddcontEntitlementInfo(List),
// GetEntitlementKey, nps5_addcont.c) and libSceAppContent (PS4 style: GetAddcontInfo(List), ps4_app_content.c).
//
//   NPS5_ADDCONT_MANIFEST=<file>   use this manifest instead of the bundled one
//   NPS5_ADDCONT_MANIFEST=off      no add-ons (as a build without add-on packages; also 0 / none)
//
//   NPS5_ADDCONT_EXTRA=<label[,label...]>   LOCAL TEST SWITCH (nps5 run --dlc-test): entitle these labels too, appended to the
//                                  loaded manifest (a label already in it keeps its row). Default off, never in a release.
//                                  Content id = <prefix of the base content id>-<label>, package type 3 / status 4.
//   NPS5_ADDCONT_BASE_ID=<content id or prefix>   the base content id the prefix comes from (else the first manifest row's)
//   A label whose content lives in a separate content package can hang the game when it enters that content.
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
#define NPS5_ADDCONT_FORMAT2 "nps5addcont/2" // + data folder column
#define NPS5_ADDCONT_DATA_MAX 1000           // data folder path bytes (an absolute host path)
#define NPS5_ADDCONT_FILE_NAME "addcont.tsv"
#define NPS5_ADDCONT_MAX 2500 // ORBIS_APP_CONTENT_INFO_LIST_MAX_SIZE
#define NPS5_ADDCONT_LABEL_MAX 16 // entitlement label characters (SceNpUnifiedEntitlementLabel data[17])
#define NPS5_ADDCONT_CONTENT_ID_MAX 47

// SceNpEntitlementAccessPackageType / DownloadStatus (the libSceAppContent download status has the same values).
#define NPS5_ADDCONT_PACKAGE_PSAC 2 // additional content with extra data
#define NPS5_ADDCONT_PACKAGE_PSAL 3 // additional license (no extra data)
#define NPS5_ADDCONT_STATUS_NO_EXTRA_DATA 0
#define NPS5_ADDCONT_STATUS_INSTALLED 4

typedef struct Nps5Addcont {
    char label[NPS5_ADDCONT_LABEL_MAX + 1];
    char content_id[NPS5_ADDCONT_CONTENT_ID_MAX + 1]; // "" when the manifest has "-"
    uint32_t package_type;
    uint32_t download_status;
    char *data_dir; // nps5addcont/2: the add-on's files on this machine (malloc'd by the parser), NULL = none
} Nps5Addcont;

// Parses manifest text (pure; for the loader and the tests). Rows that break a rule are skipped and counted in *bad;
// a text without the format line on its first non-empty line gives -1. Returns the number of rows stored (at most max).
// Format nps5addcont/2: the fifth column is "-" or an absolute folder path (no control characters, at most
// NPS5_ADDCONT_DATA_MAX bytes), stored in data_dir (free it with nps5_addcont_free_rows). nps5addcont/1 ignores a
// fifth column, as before.
int nps5_addcont_parse(const char *text, Nps5Addcont *out, int max, int *bad);

// Leaves out (logs, frees) the rows whose data folder is not a readable directory now; keeps the order. Returns the new
// count. *dropped (may be NULL) counts them.
int nps5_addcont_check_data(Nps5Addcont *set, int count, int *dropped);

// Frees the data_dir strings of rows [0, count).
void nps5_addcont_free_rows(Nps5Addcont *set, int count);

// Pure: appends the comma/space separated labels of `extra` to set[count..] (max rows in all) as test add-ons: content id
// "<base prefix>-<label>" (prefix = base_id up to and including its last '-'; none when base_id is NULL/has no '-'),
// type PSAL, status INSTALLED. Invalid labels and labels already in the set are skipped. *added / *skipped (may be NULL)
// count the two. Returns the new count.
int nps5_addcont_merge_extra(Nps5Addcont *set, int count, int max, const char *extra, const char *base_id, int *added,
                             int *skipped);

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
