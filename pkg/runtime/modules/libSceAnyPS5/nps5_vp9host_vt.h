// SPDX-License-Identifier: GPL-2.0-or-later
//
// [vp9host] VideoToolbox VP9 decoding (NPS5_RY_VP9_HOST=vt, nps5_vp9host.c): one decompression session per guest decoder,
// hardware only, 8-bit 4:2:0 (profile 0). Synchronous: vh_vt_decode returns after the packet is decoded, with the shown
// frame (if the packet has one) held until vh_vt_frame_release. Separate from nps5_vp9host.c so the CoreMedia headers
// never meet the runtime's. No guest memory here.
#ifndef NPS5_VP9HOST_VT_H
#define NPS5_VP9HOST_VT_H

#include <stddef.h>
#include <stdint.h>

typedef struct VhVt VhVt;

typedef struct VhVtFrame {
  void *pb;              // the retained CVPixelBuffer (NULL: no frame)
  unsigned w, h;         // decoded size
  int planes;            // 2 (Y + interleaved CbCr) or 3 (Y, Cb, Cr)
  const uint8_t *p[3];   // plane base addresses (locked read-only until release)
  size_t stride[3];
} VhVtFrame;

// 1 when the system has a hardware VP9 decoder (registers the supplemental decoder first; macOS 11+).
int vh_vt_supported(void);
// A session for 8-bit 4:2:0 frames of w x h (the size of the stream's first keyframe; a keyframe of another size needs a
// new session). range: 0 studio, 1 full (picks the matching bi-planar output). NULL + *status when VideoToolbox refuses.
VhVt *vh_vt_create(unsigned w, unsigned h, int range, int32_t *status);
void vh_vt_destroy(VhVt *vt);
// Decodes one packet (a frame or a superframe). Returns 0 or the VideoToolbox status of the decode or of its output.
// out->pb is set when the packet produced a shown frame.
int32_t vh_vt_decode(VhVt *vt, const uint8_t *data, size_t n, VhVtFrame *out);
void vh_vt_frame_release(VhVtFrame *f);

#endif
