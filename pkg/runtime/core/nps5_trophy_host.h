// SPDX-License-Identifier: GPL-2.0-or-later
//
// NPS5_TROPHIES=1: the runtime's NpTrophy2 and NpUniversalDataSystem shims (modules/libSceNpOnlineStubs,
// nps5_trophy.c) hand their calls to a host that implements them. With NPS5_GPU=kyty that host is Kyty's own
// trophy implementation inside kyty_gpu (libs/libTrophy.cpp), reached by nps5_kyty.c through the KytyGpuTrophy*
// exports. No host registered: the shims answer as the offline console stubs do.
#ifndef NPS5_TROPHY_HOST_H
#define NPS5_TROPHY_HOST_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct Nps5TrophyHost {
    // Calls the export `nid` with up to 7 integer arguments (pointers already translated to host pointers). Returns 1
    // and stores the export's int result, or 0 when the host does not serve the call (the shim then answers as a stub).
    int (*call)(const char *nid, const uint64_t *args, int32_t *result);
    // The same for the setters whose value travels in a floating-point register: (a0, a1, value) with a float (is_f32)
    // or a double.
    int (*call_float)(const char *nid, uint64_t a0, uint64_t a1, double value, int is_f32, int32_t *result);
} Nps5TrophyHost;

// Registers the host (once, at startup). The pointer must stay valid.
void nps5_trophy_set_host(const Nps5TrophyHost *host);

#ifdef __cplusplus
}
#endif
#endif
