// SPDX-License-Identifier: GPL-2.0-or-later
//
// [vp9host] VideoToolbox VP9 decoding, see nps5_vp9host_vt.h. The format description carries a VPCodecConfigurationRecord
// ('vpcC' sample description atom, version 1: profile 0, 8-bit, 4:2:0 colocated, the stream's range); VideoToolbox reads
// everything else from the bitstream. Superframes (hidden alt-ref + shown frame) go in as one sample, as WebM stores them.
#include "nps5_vp9host_vt.h"

#include <CoreMedia/CoreMedia.h>
#include <CoreVideo/CoreVideo.h>
#include <VideoToolbox/VideoToolbox.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>

struct VhVt {
    VTDecompressionSessionRef ses;
    CMVideoFormatDescriptionRef fmt;
    CVPixelBufferRef out; // shown frame of the packet being decoded
    OSStatus out_status;
};

static pthread_once_t g_vt_once = PTHREAD_ONCE_INIT;
static int g_vt_hw;
static void vt_probe(void) {
    if (__builtin_available(macOS 11.0, *)) VTRegisterSupplementalVideoDecoderIfAvailable(kCMVideoCodecType_VP9);
    g_vt_hw = VTIsHardwareDecodeSupported(kCMVideoCodecType_VP9) ? 1 : 0;
}
int vh_vt_supported(void) {
    pthread_once(&g_vt_once, vt_probe);
    return g_vt_hw;
}

static void vt_output(void *ref, void *sref, OSStatus st, VTDecodeInfoFlags flags, CVImageBufferRef ib, CMTime pts,
                      CMTime dur) {
    (void)sref;
    (void)flags;
    (void)pts;
    (void)dur;
    VhVt *vt = (VhVt *)ref;
    if (st != noErr) {
        vt->out_status = st;
        return;
    }
    if (!ib) return; // no shown frame
    if (vt->out) CVPixelBufferRelease(vt->out); // one shown frame per packet; keep the last
    vt->out = CVPixelBufferRetain((CVPixelBufferRef)ib);
}

static void dict_set_i32(CFMutableDictionaryRef d, CFStringRef k, int32_t v) {
    CFNumberRef n = CFNumberCreate(NULL, kCFNumberSInt32Type, &v);
    CFDictionarySetValue(d, k, n);
    CFRelease(n);
}

VhVt *vh_vt_create(unsigned w, unsigned h, int range, int32_t *status) {
    *status = 0;
    if (!vh_vt_supported()) {
        *status = kVTCouldNotFindVideoDecoderErr;
        return NULL;
    }
    VhVt *vt = (VhVt *)calloc(1, sizeof *vt);
    if (!vt) {
        *status = kVTAllocationFailedErr;
        return NULL;
    }
    // VPCodecConfigurationRecord (full box): version 1, flags 0, profile, level (unknown), bitDepth 8 << 4 |
    // chromaSubsampling 1 (4:2:0 colocated) << 1 | videoFullRangeFlag, colour primaries / transfer / matrix 2 (unspecified),
    // no codec initialisation data.
    const uint8_t rec[12] = {1, 0, 0, 0, 0, 0, (uint8_t)((8 << 4) | (1 << 1) | (range ? 1 : 0)), 2, 2, 2, 0, 0};
    CFMutableDictionaryRef ext =
        CFDictionaryCreateMutable(NULL, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    CFMutableDictionaryRef atoms =
        CFDictionaryCreateMutable(NULL, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    CFDataRef vpcc = CFDataCreate(NULL, rec, sizeof rec);
    CFDictionarySetValue(atoms, CFSTR("vpcC"), vpcc);
    CFDictionarySetValue(ext, kCMFormatDescriptionExtension_SampleDescriptionExtensionAtoms, atoms);
    OSStatus s = CMVideoFormatDescriptionCreate(NULL, kCMVideoCodecType_VP9, (int32_t)w, (int32_t)h, ext, &vt->fmt);
    CFRelease(vpcc);
    CFRelease(atoms);
    CFRelease(ext);
    if (s == noErr) {
        CFMutableDictionaryRef spec =
            CFDictionaryCreateMutable(NULL, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
        CFDictionarySetValue(spec, kVTVideoDecoderSpecification_RequireHardwareAcceleratedVideoDecoder, kCFBooleanTrue);
        CFMutableDictionaryRef attrs =
            CFDictionaryCreateMutable(NULL, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
        dict_set_i32(attrs, kCVPixelBufferPixelFormatTypeKey,
                     (int32_t)(range ? kCVPixelFormatType_420YpCbCr8BiPlanarFullRange
                                     : kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange));
        VTDecompressionOutputCallbackRecord cb = {vt_output, vt};
        s = VTDecompressionSessionCreate(NULL, vt->fmt, spec, attrs, &cb, &vt->ses);
        CFRelease(spec);
        CFRelease(attrs);
    }
    if (s != noErr) {
        *status = (int32_t)s;
        vh_vt_destroy(vt);
        return NULL;
    }
    return vt;
}

void vh_vt_destroy(VhVt *vt) {
    if (!vt) return;
    if (vt->ses) {
        VTDecompressionSessionWaitForAsynchronousFrames(vt->ses);
        VTDecompressionSessionInvalidate(vt->ses);
        CFRelease(vt->ses);
    }
    if (vt->out) CVPixelBufferRelease(vt->out);
    if (vt->fmt) CFRelease(vt->fmt);
    free(vt);
}

int32_t vh_vt_decode(VhVt *vt, const uint8_t *data, size_t n, VhVtFrame *out) {
    memset(out, 0, sizeof *out);
    vt->out_status = noErr;
    CMBlockBufferRef bb = NULL;
    CMSampleBufferRef sb = NULL;
    // the packet stays in guest memory for the whole (synchronous) call: no copy
    OSStatus s =
        CMBlockBufferCreateWithMemoryBlock(NULL, (void *)(uintptr_t)data, n, kCFAllocatorNull, NULL, 0, n, 0, &bb);
    if (s == noErr) s = CMSampleBufferCreateReady(NULL, bb, vt->fmt, 1, 0, NULL, 1, &n, &sb);
    if (s == noErr) {
        VTDecodeInfoFlags info = 0;
        s = VTDecompressionSessionDecodeFrame(vt->ses, sb, 0, NULL, &info);
        VTDecompressionSessionWaitForAsynchronousFrames(vt->ses);
    }
    if (sb) CFRelease(sb);
    if (bb) CFRelease(bb);
    if (s == noErr) s = vt->out_status;
    if (s != noErr || !vt->out) {
        if (vt->out) CVPixelBufferRelease(vt->out);
        vt->out = NULL;
        return (int32_t)s;
    }
    CVPixelBufferRef pb = vt->out;
    vt->out = NULL;
    if (CVPixelBufferLockBaseAddress(pb, kCVPixelBufferLock_ReadOnly) != kCVReturnSuccess) {
        CVPixelBufferRelease(pb);
        return (int32_t)kVTVideoDecoderMalfunctionErr;
    }
    out->pb = pb;
    out->w = (unsigned)CVPixelBufferGetWidth(pb);
    out->h = (unsigned)CVPixelBufferGetHeight(pb);
    out->planes = (int)CVPixelBufferGetPlaneCount(pb);
    for (int i = 0; i < out->planes && i < 3; i++) {
        out->p[i] = (const uint8_t *)CVPixelBufferGetBaseAddressOfPlane(pb, (size_t)i);
        out->stride[i] = CVPixelBufferGetBytesPerRowOfPlane(pb, (size_t)i);
    }
    return 0;
}

void vh_vt_frame_release(VhVtFrame *f) {
    if (!f || !f->pb) return;
    CVPixelBufferUnlockBaseAddress((CVPixelBufferRef)f->pb, kCVPixelBufferLock_ReadOnly);
    CVPixelBufferRelease((CVPixelBufferRef)f->pb);
    f->pb = NULL;
}
