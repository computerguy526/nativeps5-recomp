// SPDX-License-Identifier: GPL-2.0-or-later
//
// NPS5_AMPR_KYTY_DISCARD=1 (default off; set per title in its profile): before an APR file read lands in guest memory,
// the worker tells the Kyty GPU library that the whole destination is about to be overwritten (KytyGpuApi ABI 1.9
// discard_memory). The library hands the whole 4 KiB pages inside it to the CPU without reading back what the GPU wrote
// there. Without it, each GPU-written page of the destination costs a write fault on the worker (through the kernel
// read's prepare) whose flush drains the GPU backlog, only for the read to overwrite the bytes (FaultMap: host faults,
// drain flushes). Partly covered edge pages keep that fault path. Pure helpers; tests/kyty_seam/route_test.c.
#ifndef NPS5_AMPR_DISCARD_H
#define NPS5_AMPR_DISCARD_H

#include <stdint.h>

// The switch text: only "1" turns it on (unset, empty, "0", anything else: off).
static inline int nps5_ampr_discard_parse(const char *v) { return v && v[0] == '1' && v[1] == '\0'; }

// Whether this read hands its destination over first: the switch is on, the seam offers the call (a Kyty run), the
// file is open (the read will write the whole destination: bytes past the end of the file are zeroed), and the
// destination is not empty.
static inline int nps5_ampr_discard_wanted(int on, int have_seam, int file_open, uint64_t size) {
    return on && have_seam && file_open && size != 0;
}

#endif
