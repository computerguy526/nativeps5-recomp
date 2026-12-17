// nps5_tier1_paths.h: where the tier-1 runtime finds its translator and manifest.
// A built app can be carried to another folder or Mac (a relocatable pack): the paths baked in at build time are then wrong.
// NPS5_TIER1_TRANSLATOR / NPS5_TIER1_MANIFEST, when set and not empty, name this Mac's files; otherwise the baked paths are used,
// exactly as before. Header-only so the host unit test (tests/tier1_paths) checks the same code the runtime runs.
#pragma once
#include <stdlib.h>

static inline const char *nps5_tier1_path(const char *env_name, const char *baked) {
    const char *e = getenv(env_name);
    return (e && *e) ? e : baked;
}
