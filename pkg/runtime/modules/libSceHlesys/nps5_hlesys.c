// SPDX-License-Identifier: GPL-2.0-or-later
//
// Small system-library entry points a PS5 title imports at boot (m2-hlesys), each either a real
// (if trivial) implementation or a stub that logs once and returns a documented error. Values
// and error codes follow AnyPS5 (core/libs/prx/{libkernel,libScePad}; GPL-2.0-only) where it has
// evidence for them. (UserService / SystemService / PlayGo / Acm entry points of the title are in
// m2-hlestubs' libSceNpOnlineStubs.)

#include "nps5_diag.h"
#include "nps5_thunk.h"
#include "recomp_runtime.h"

#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>

#define RET32(ctx, v) do { (ctx)->rax = (uint64_t)(int64_t)(int32_t)(v); SHIM_RETURN(); } while (0)

static void hs_once(const char *name, const char *what) {
  static pthread_mutex_t lk = PTHREAD_MUTEX_INITIALIZER;
  static char seen[48][64];
  static int n;
  pthread_mutex_lock(&lk);
  for (int i = 0; i < n; i++) {
    if (!strcmp(seen[i], name)) { pthread_mutex_unlock(&lk); return; }
  }
  if (n < 48) { snprintf(seen[n], sizeof(seen[n]), "%s", name); n++; }
  pthread_mutex_unlock(&lk);
  NPS5_LOG(NPS5_S_HLE, NPS5_L_WARN, "%s: %s", name, what);
}

// ---- libkernel -------------------------------------------------------------------------------

// int sceKernelSetPrtAperture(int index, void *addr, size_t len): three apertures; recorded only
// (the AGC path does not map PRT yet).
static struct { uint64_t addr, len; } g_prt[3];
void shim_sceKernelSetPrtAperture(GuestContext *ctx) {
  int idx = (int)ctx->rdi;
  if (idx < 0 || idx >= 3) RET32(ctx, (int32_t)0x80020016);
  g_prt[idx].addr = ctx->rsi;
  g_prt[idx].len = ctx->rdx;
  hs_once("sceKernelSetPrtAperture", "PRT aperture recorded, not mapped");
  RET32(ctx, 0);
}

// int sceKernelIsTrinityMode(void): the host presents a base PS5, not the Pro ("Trinity") mode.
void shim_sceKernelIsTrinityMode(GuestContext *ctx) { RET32(ctx, 0); }

// Coredumps are never generated on the host (same class as libSceNoopStubs' coredump hooks).
void shim_sceCoredumpWriteUserString(GuestContext *ctx) {
  hs_once("sceCoredumpWriteUserString", "no coredump is generated on the host; ignored");
  RET32(ctx, 0);
}
void shim_sceCoredumpSetUserDataType(GuestContext *ctx) {
  hs_once("sceCoredumpSetUserDataType", "no coredump is generated on the host; ignored");
  RET32(ctx, 0);
}

// int pthread_attr_setsolosched_np(pthread_attr_t *attr, int value): the console accepts 0 and
// 16 and answers ENOTSUP (45) for anything else; the value does not change host scheduling.
void shim_pthread_attr_setsolosched_np(GuestContext *ctx) {
  if (!ctx->rdi) RET32(ctx, 22);
  int v = (int)ctx->rsi;
  if (v != 0 && v != 16) RET32(ctx, 45);
  if (v) hs_once("pthread_attr_setsolosched_np", "solo scheduling is not modelled; ignored");
  RET32(ctx, 0);
}

// int sceKernelGetOperationMode(int *mode, int *submode) (NID NH6xARDOVv8, SDK 11 titles, e.g. Unity PS5 players): base PS5
// (mode 2; 3 would be the Pro "trinity" mode, which sceKernelIsTrinityMode already answers 0 for), no sub-mode.
void shim_sceKernelGetOperationMode(GuestContext *ctx) {
    int32_t *mode = ctx->rdi ? (int32_t *)NPS5_G2H(ctx, ctx->rdi) : NULL;
    int32_t *submode = ctx->rsi ? (int32_t *)NPS5_G2H(ctx, ctx->rsi) : NULL;
    if (mode) *mode = 2;
    if (submode) *submode = 0;
    hs_once("sceKernelGetOperationMode", "base PS5 mode 2, sub-mode 0");
    RET32(ctx, 0);
}

// int _sceLibcInternalThreadAtexit(...) (NID qBS714-Jr3g): libc.prx's __cxa_thread_atexit hands the thread-exit
// destructor to the system. Accepted and not recorded: thread_local destructors do not run at guest thread exit.
void shim__sceLibcInternalThreadAtexit(GuestContext *ctx) {
    hs_once("_sceLibcInternalThreadAtexit", "thread-exit destructors accepted, not run");
    RET32(ctx, 0);
}

// _sceLibcInternalThreadDtors() (NID OQ-dzhlnM28) and _sceLibcInternalForceTlsDestructor() (NID tB59hFLH3SA):
// run the calling thread's thread-exit destructors. None were recorded (ThreadAtexit above), so there is
// nothing to run: 0, consistently with it.
void shim__sceLibcInternalThreadDtors(GuestContext *ctx) {
    hs_once("_sceLibcInternalThreadDtors", "no thread-exit destructors recorded, none run");
    RET32(ctx, 0);
}
void shim__sceLibcInternalForceTlsDestructor(GuestContext *ctx) {
    hs_once("_sceLibcInternalForceTlsDestructor", "no thread-exit destructors recorded, none run");
    RET32(ctx, 0);
}

// ---- PS5 system-library additions (libkernel / libSceNet / libSceTextToSpeech2 / libSceSystemGesture) ----
// Sources: AnyPS5 (GPL-2.0) and rps5e (GPL-2.0-only) for semantics and error codes, noted per entry.

static inline void *hs_g2h(GuestContext *ctx, uint64_t g, uint64_t n) {
    if (!g || !RECOMP_MEM_OK(ctx) || g >= ctx->mem_size || n > ctx->mem_size - g) return NULL;
    return ctx->mem_base + g;
}

// int getargc(void): argc of the guest process: the first word of the argument block whose vector
// getargv returns (recomp_runtime.c lays it out; 1 = the program name). AnyPS5 Process.cpp.
void shim_getargc(GuestContext *ctx) {
    const uint64_t *argc = (const uint64_t *)hs_g2h(ctx, ctx->args_addr, 8);
    RET32(ctx, argc ? (int32_t)*argc : 0);
}

// int sceKernelClockGetres(SceKernelClockid id, SceKernelTimespec *res): the resolution of the host
// clock shim_clock_gettime reads for that FreeBSD clock (MONOTONIC for 4 MONOTONIC / 5 UPTIME, REALTIME
// for the other ids 0..15), so the two agree. SCE_KERNEL_ERROR_EFAULT for a NULL res,
// SCE_KERNEL_ERROR_EINVAL for an id FreeBSD does not define (as AnyPS5 Time.cpp).
void shim_sceKernelClockGetres(GuestContext *ctx) {
    const int id = (int)ctx->rdi;
    int64_t *res = (int64_t *)hs_g2h(ctx, ctx->rsi, 16);
    if (!res) RET32(ctx, 0x8002000e);
    if (id < 0 || id > 15 || id == 3 || id == 6) RET32(ctx, 0x80020016);
    struct timespec ts;
    if (clock_getres((id == 4 || id == 5) ? CLOCK_MONOTONIC : CLOCK_REALTIME, &ts) != 0) {
        RET32(ctx, 0x80020000u | (uint32_t)errno);
    }
    res[0] = (int64_t)ts.tv_sec;
    res[1] = (int64_t)ts.tv_nsec;
    RET32(ctx, 0);
}

// int sceCoredumpUnregisterCoredumpHandler(void): sceCoredumpRegisterCoredumpHandler is accepted and
// keeps nothing (libSceNoopStubs: no core dump is ever written on the host), so there is nothing to
// forget: 0, consistently with the registration having succeeded.
void shim_sceCoredumpUnregisterCoredumpHandler(GuestContext *ctx) { RET32(ctx, 0); }

// const char *inet_ntop(int af, const void *src, char *dst, socklen_t size) (libkernel): the host's,
// with the FreeBSD address family numbers (AF_INET 2, AF_INET6 28). NULL + errno on failure
// (EAFNOSUPPORT, ENOSPC: same numbers on FreeBSD and macOS).
void shim_inet_ntop(GuestContext *ctx) {
    const int gaf = (int)ctx->rdi;
    const int af = gaf == 2 ? AF_INET : gaf == 28 ? AF_INET6 : -1;
    const socklen_t size = (socklen_t)ctx->rcx;
    const void *src = hs_g2h(ctx, ctx->rsi, af == AF_INET6 ? 16 : 4);
    char *dst = (char *)hs_g2h(ctx, ctx->rdx, size);
    if (af < 0) {
        set_guest_errno(ctx, EAFNOSUPPORT);
        ctx->rax = 0;
        SHIM_RETURN();
    }
    if (!src || !dst) {
        set_guest_errno(ctx, EFAULT);
        ctx->rax = 0;
        SHIM_RETURN();
    }
    if (!inet_ntop(af, src, dst, size)) {
        set_guest_errno(ctx, errno);
        ctx->rax = 0;
        SHIM_RETURN();
    }
    ctx->rax = ctx->rdx;
    SHIM_RETURN();
}

// ssize_t sceNetSendmsg(int s, const SceNetMsghdr *msg, int flags): the iovecs are gathered and sent
// as one send / sendto to msg->name (as rps5e net_scenet.rs). Control data is not supported:
// EOPNOTSUPP. FreeBSD msghdr: name @0, namelen @8, iov @16, iovlen @24, control @32, controllen @40;
// iovec {base, len}. Errors as the other sceNet socket calls here: -1 + errno.
void shim_sceNetSendmsg(GuestContext *ctx) {
    const int s = (int)ctx->rdi;
    const uint8_t *m = (const uint8_t *)hs_g2h(ctx, ctx->rsi, 48);
    int err = 0;
    ssize_t sent = -1;
    uint8_t *buf = NULL;
    if (!m) {
        err = EFAULT;
        goto out;
    }
    uint64_t name, iov, control;
    uint32_t namelen, controllen;
    int32_t iovlen;
    memcpy(&name, m, 8);
    memcpy(&namelen, m + 8, 4);
    memcpy(&iov, m + 16, 8);
    memcpy(&iovlen, m + 24, 4);
    memcpy(&control, m + 32, 8);
    memcpy(&controllen, m + 40, 4);
    if (control && controllen) {
        err = EOPNOTSUPP;
        goto out;
    }
    if (iovlen < 0 || iovlen > 1024) {
        err = EMSGSIZE;
        goto out;
    }
    const uint64_t *v = iovlen ? (const uint64_t *)hs_g2h(ctx, iov, (uint64_t)iovlen * 16) : NULL;
    if (iovlen && !v) {
        err = EFAULT;
        goto out;
    }
    size_t total = 0;
    for (int32_t i = 0; i < iovlen; i++) {
        if (v[2 * i + 1] > (uint64_t)0x7fffffff - total) {
            err = EINVAL;
            goto out;
        }
        if (v[2 * i + 1] && !hs_g2h(ctx, v[2 * i], v[2 * i + 1])) {
            err = EFAULT;
            goto out;
        }
        total += (size_t)v[2 * i + 1];
    }
    buf = (uint8_t *)malloc(total ? total : 1);
    if (!buf) {
        err = ENOBUFS;
        goto out;
    }
    size_t at = 0;
    for (int32_t i = 0; i < iovlen; i++) {
        if (v[2 * i + 1]) memcpy(buf + at, hs_g2h(ctx, v[2 * i], v[2 * i + 1]), (size_t)v[2 * i + 1]);
        at += (size_t)v[2 * i + 1];
    }
    // MSG_OOB 0x1, MSG_DONTROUTE 0x4, MSG_EOR 0x8, MSG_DONTWAIT 0x80: the same bits on FreeBSD and macOS.
    const int hflags = (int)ctx->rdx & 0x8d;
    if (name) {
        const struct sockaddr *sa = (const struct sockaddr *)hs_g2h(ctx, name, namelen);
        if (!sa) {
            err = EFAULT;
            goto out;
        }
        sent = sendto(s, buf, total, hflags, sa, (socklen_t)namelen);
    } else {
        sent = send(s, buf, total, hflags);
    }
    if (sent < 0) err = errno;
out:
    free(buf);
    if (err) {
        set_guest_errno(ctx, err);
        ctx->rax = (uint64_t)-1;
        SHIM_RETURN();
    }
    ctx->rax = (uint64_t)sent;
    SHIM_RETURN();
}

// int sceSystemGestureUpdateTouchRecognizer(handle, SceSystemGestureTouchRecognizer *recognizer, ...):
// libSceSystemGesture (ps4_system_gesture.c) delivers no touch events, so a recognizer has nothing to
// update: 0; a NULL recognizer is SCE_SYSTEM_GESTURE_ERROR_INVALID_ARGUMENT (0x80890001, rps5e).
void shim_sceSystemGestureUpdateTouchRecognizer(GuestContext *ctx) { RET32(ctx, ctx->rsi ? 0 : (int32_t)0x80890001); }

// libSceTextToSpeech2: one session (rps5e text_to_speech2.rs). Initialize(param) then Open(param);
// Speak(param {const char16_t *text @0; u32 length @8; ...}) is accepted and finishes at once (there
// is no voice on the host), so GetSpeechStatus always reads 0 (idle). Errors: EINVAL (NULL param,
// empty text), EPERM (Open before Initialize; Speak / Cancel / Close with no session), EBUSY (second
// Open).
enum { TTS_EPERM = (int32_t)0x80020001, TTS_EBUSY = (int32_t)0x80020010, TTS_EINVAL = (int32_t)0x80020016 };
static pthread_mutex_t g_tts_mu = PTHREAD_MUTEX_INITIALIZER;
static int g_tts_init, g_tts_open;
void shim_sceTextToSpeech2Initialize(GuestContext *ctx) {
    if (!ctx->rdi) RET32(ctx, TTS_EINVAL);
    pthread_mutex_lock(&g_tts_mu);
    g_tts_init = 1;
    pthread_mutex_unlock(&g_tts_mu);
    hs_once("sceTextToSpeech2Initialize", "text to speech: no voice on the host, speech finishes at once");
    RET32(ctx, 0);
}
void shim_sceTextToSpeech2Open(GuestContext *ctx) {
    int rc = 0;
    pthread_mutex_lock(&g_tts_mu);
    if (!g_tts_init)
        rc = TTS_EPERM;
    else if (g_tts_open)
        rc = TTS_EBUSY;
    else if (!ctx->rdi)
        rc = TTS_EINVAL;
    else
        g_tts_open = 1;
    pthread_mutex_unlock(&g_tts_mu);
    RET32(ctx, rc);
}
void shim_sceTextToSpeech2Speak(GuestContext *ctx) {
    const uint8_t *p = (const uint8_t *)hs_g2h(ctx, ctx->rdi, 16);
    int rc = 0;
    pthread_mutex_lock(&g_tts_mu);
    if (!g_tts_open) {
        rc = TTS_EPERM;
    } else if (!p) {
        rc = TTS_EINVAL;
    } else {
        uint64_t text;
        uint32_t len;
        memcpy(&text, p, 8);
        memcpy(&len, p + 8, 4);
        if (!text || !len) rc = TTS_EINVAL;
    }
    pthread_mutex_unlock(&g_tts_mu);
    RET32(ctx, rc);
}
void shim_sceTextToSpeech2Cancel(GuestContext *ctx) {
    pthread_mutex_lock(&g_tts_mu);
    const int open = g_tts_open;
    pthread_mutex_unlock(&g_tts_mu);
    RET32(ctx, open ? 0 : TTS_EPERM);
}
void shim_sceTextToSpeech2Close(GuestContext *ctx) {
    pthread_mutex_lock(&g_tts_mu);
    const int open = g_tts_open;
    g_tts_open = 0;
    pthread_mutex_unlock(&g_tts_mu);
    RET32(ctx, open ? 0 : TTS_EPERM);
}
void shim_sceTextToSpeech2GetSpeechStatus(GuestContext *ctx) {
    int32_t *st = (int32_t *)hs_g2h(ctx, ctx->rdi, 4);
    if (!st) RET32(ctx, TTS_EINVAL);
    *st = 0;
    RET32(ctx, 0);
}

// ---- libScePsml Mfsr2 (PSSR 2 upscaler, PS5 Pro only; PPSA07631) ----------------------------------------
// Behaviour as upstream KytyPS5 (GPL-2.0, src/libs/libPsml.cpp, namespace Mfsr2) on a base console: Initialize
// answers NOT_AVAILABLE (0x8a8a0012) outside Pro ("trinity") mode, every other entry NOT_INITIALIZED (0x8a8a0001),
// so the title keeps its own upscaler. Bound by NID (no names in our NID table).
void shim_psml_mfsr2_initialize(GuestContext *ctx) {
    hs_once("scePsmlMfsr2Initialize", "base PS5: PSSR not available (0x8a8a0012)");
    RET32(ctx, (int32_t)0x8a8a0012u);
}
void shim_psml_mfsr2_not_initialized(GuestContext *ctx) { RET32(ctx, (int32_t)0x8a8a0001u); }

// ---- libScePsml base API (PSSR 1 upscaler, PS5 Pro only) ------------------------------------
// Behaviour as upstream KytyPS5 (GPL-2.0, src/libs/libPsml.cpp, namespace LibPsml) on a base console: Initialize
// answers NOT_TRINITY_MODE (0x8a810012) outside Pro ("trinity") mode, every other entry NOT_INITIALIZED (0x8a810001)
// (the context calls through CheckContext), so the title keeps its base-PS5 path. Bound by NID.
void shim_psml_initialize(GuestContext *ctx) {
    hs_once("scePsmlInitialize", "base PS5: not trinity mode (0x8a810012)");
    RET32(ctx, (int32_t)0x8a810012u);
}
void shim_psml_not_initialized(GuestContext *ctx) {
    hs_once("scePsml (not initialized)", "base PS5: 0x8a810001");
    RET32(ctx, (int32_t)0x8a810001u);
}

// ---- NpEntitlementAccess / NpManager account queries (PPSA07631) ----------------------------------------
// Behaviour of upstream KytyPS5 (GPL-2.0: libNpEntitlementAccess.cpp, network.cpp) for an offline, signed-out
// user: the game is the full SKU, no game trial, account age/language not available (SIGNED_OUT 0x80550006).
void shim_sceNpEntitlementAccessGetSkuFlag(GuestContext *ctx) {
    uint32_t *flag = ctx->rdi ? (uint32_t *)NPS5_G2H(ctx, ctx->rdi) : NULL;
    if (!flag) RET32(ctx, (int32_t)0x817D0002u);
    *flag = 3; // SKU_FLAG_FULL
    hs_once("sceNpEntitlementAccessGetSkuFlag", "full SKU");
    RET32(ctx, 0);
}
void shim_sceNpEntitlementAccessGetGameTrialsFlag(GuestContext *ctx) {
    uint32_t *flag = ctx->rdi ? (uint32_t *)NPS5_G2H(ctx, ctx->rdi) : NULL;
    if (!flag) RET32(ctx, (int32_t)0x817D0002u);
    *flag = 0; // GAME_TRIALS_FLAG_OFF
    RET32(ctx, 0);
}
void shim_sceNpGetAccountAge(GuestContext *ctx) {
    uint8_t *age = ctx->rdx ? (uint8_t *)NPS5_G2H(ctx, ctx->rdx) : NULL;
    if ((int32_t)ctx->rdi <= 0 || !age) RET32(ctx, (int32_t)0x80550003u);
    *age = 0;
    RET32(ctx, (int32_t)0x80550006u);
}
void shim_sceNpGetAccountLanguage2(GuestContext *ctx) {
    uint8_t *code = ctx->rdx ? (uint8_t *)NPS5_G2H(ctx, ctx->rdx) : NULL;
    if ((int32_t)ctx->rdi <= 0 || !code) RET32(ctx, (int32_t)0x80550003u);
    RET32(ctx, (int32_t)0x80550006u);
}

// ---- SDK 11 audio / entitlement imports with no shim yet (PPSA07631) ------------------------------------------
// Behaviour of upstream KytyPS5 (GPL-2.0, libAudio2.cpp / libAudio.cpp / libNpEntitlementAccess.cpp), ported, not
// copied: mastering is a no-op that succeeds, 3D latency is accepted for outputs 0..2, the propagation path setter
// and the decoder reset succeed, no entitlement key exists.
void shim_sceAudioOut2MasteringInit(GuestContext *ctx) {
    hs_once("sceAudioOut2MasteringInit", "no-op");
    RET32(ctx, 0);
}
void shim_sceAudioOut2MasteringSetParam(GuestContext *ctx) { RET32(ctx, 0); }
void shim_sceAudioOut2MasteringTerm(GuestContext *ctx) { RET32(ctx, 0); }
void shim_sceAudioOut2Set3DLatency(GuestContext *ctx) {
    if ((uint32_t)ctx->rsi > 2) RET32(ctx, (int32_t)0x80268001u); // INVALID_PARAM
    RET32(ctx, 0);
}
void shim_sceAudioPropagationSourceSetAudioPath(GuestContext *ctx) { RET32(ctx, 0); }
void shim_sceAudiodecClearContext(GuestContext *ctx) {
    if ((int32_t)ctx->rdi <= 0) RET32(ctx, (int32_t)0x807F000Fu); // INVALID_HANDLE
    RET32(ctx, 0);
}
void shim_sceNpEntitlementAccessGetEntitlementKey(GuestContext *ctx) {
    if (!ctx->rdi || !ctx->rdx) RET32(ctx, (int32_t)0x817D0002u); // PARAMETER
    RET32(ctx, (int32_t)0x817D0007u); // NO_ENTITLEMENT
}

// ---- libScePad (adaptive triggers / vibration mode) --------------------------------------------
// Host fallback for a build without a pad backend (`-gpu off`): there is no controller, so there is nothing to drive.
// With `-gpu anyps5` the four imports below are rebound to AnyPS5's libScePad (shim_aps5_<name>, emitter.EnableAnyPS5Shims),
// which sends the vibration mode, the trigger effects and the state report to the SDL controller (DualSense through HIDAPI,
// rumble-only triggers on Xbox, nothing on a Switch Pro); docs/m3/controller.md.

#define PAD_ERR_INVALID_ARG ((int32_t)0x80920001)

void shim_scePadSetVibrationMode(GuestContext *ctx) {
  int mode = (int)ctx->rsi;
  if (mode <= 0 || mode > 5) RET32(ctx, PAD_ERR_INVALID_ARG);
  hs_once("scePadSetVibrationMode", "mode recorded only; host rumble follows scePadSetVibration");
  RET32(ctx, 0);
}

void shim_scePadGetTriggerEffectState(GuestContext *ctx) {
  void *info = NPS5_G2H(ctx, ctx->rsi);
  if (!info) RET32(ctx, PAD_ERR_INVALID_ARG);
  memset(info, 0, 8); // PadTriggerEffectStateInformation: int32_t state[2], both triggers report "no effect active"
  hs_once("scePadGetTriggerEffectState", "adaptive triggers are not emulated; reports no effect");
  RET32(ctx, 0);
}

void shim_scePadSetTriggerEffect(GuestContext *ctx) {
  if (!ctx->rsi) RET32(ctx, PAD_ERR_INVALID_ARG);
  hs_once("scePadSetTriggerEffect", "adaptive triggers are not emulated; effect ignored");
  RET32(ctx, 0);
}

void shim_scePadIsRemoteController(GuestContext *ctx) {
  uint8_t *remote = (uint8_t *)NPS5_G2H(ctx, ctx->rsi);
  if (!remote) RET32(ctx, PAD_ERR_INVALID_ARG);
  *remote = 0;
  RET32(ctx, 0);
}

// ---- _umtx_op (libkernel, FreeBSD umtx: the futex of the PS5 kernel; Unity PS5 PS5Util.prx) ------------------
// int _umtx_op(void *obj, int op, u_long val, void *uaddr, void *uaddr2) as FreeBSD sys/kern/kern_umtx.c:
//   UMTX_OP_WAIT (2)               sleep while the u_long at obj equals val
//   UMTX_OP_WAIT_UINT (11) and
//   UMTX_OP_WAIT_UINT_PRIVATE (15) the same for a u_int
//   UMTX_OP_WAKE (3) and
//   UMTX_OP_WAKE_PRIVATE (16)      wake up to val waiters on obj
// Timeout of the waits: uaddr == 0 -> uaddr2 is a relative struct timespec (or NULL = forever); otherwise uaddr is
// the size of the struct _umtx_time at uaddr2 {timespec, u_int flags (UMTX_ABSTIME 1), u_int clockid}. A wait returns
// 0 when woken or when the value differs at entry; a timeout is -1/ETIMEDOUT (60). Waits may end spuriously, as on
// FreeBSD (callers re-check their word). The other operations (umtx mutexes, rwlocks, semaphores) answer -1/EINVAL
// and are logged once: none of the titles seen so far uses them.
// Waiters on the host: a hashed bucket (mutex + condition + wake sequence) per guest address; a wake bumps the
// bucket's sequence under its mutex and broadcasts, so a wake between the value check and the sleep is never lost.
#include <errno.h>
#include <time.h>

#define UMTX_BUCKETS 64
typedef struct {
    pthread_mutex_t lk;
    pthread_cond_t cv;
    uint64_t seq;
} UmtxBucket;
static UmtxBucket g_umtx[UMTX_BUCKETS];
static pthread_once_t g_umtx_once = PTHREAD_ONCE_INIT;
static void umtx_init(void) {
    for (int i = 0; i < UMTX_BUCKETS; i++) {
        pthread_mutex_init(&g_umtx[i].lk, NULL);
        pthread_cond_init(&g_umtx[i].cv, NULL);
    }
}
static UmtxBucket *umtx_bucket(uint64_t guest_addr) {
    pthread_once(&g_umtx_once, umtx_init);
    return &g_umtx[(guest_addr >> 2) * 0x9E3779B97F4A7C15ULL >> 58];
}

#define UMTX_ETIMEDOUT 60 // FreeBSD
#define UMTX_EINVAL 22
#define UMTX_EFAULT 14

static void umtx_fail(GuestContext *ctx, int err) {
    set_guest_errno(ctx, err);
    ctx->rax = (uint64_t)(int64_t)-1;
}

// Absolute CLOCK_REALTIME deadline for pthread_cond_timedwait from the umtx timeout arguments; false = no timeout.
static bool umtx_deadline(GuestContext *ctx, uint64_t uaddr, uint64_t uaddr2, struct timespec *out, bool *bad) {
    *bad = false;
    if (!uaddr2) return false;
    const int64_t *ts = (const int64_t *)NPS5_G2H(ctx, uaddr2);
    if (!ts) {
        *bad = true;
        return false;
    }
    int64_t sec = ts[0], nsec = ts[1];
    if (sec < 0 || nsec < 0 || nsec >= 1000000000) {
        *bad = true;
        return false;
    }
    bool abs = false;
    int clockid = 0; // CLOCK_REALTIME
    if (uaddr != 0) { // struct _umtx_time
        if (uaddr < 24) {
            *bad = true;
            return false;
        }
        const uint32_t *f = (const uint32_t *)(ts + 2);
        abs = (f[0] & 1) != 0;
        clockid = (int)f[1];
    }
    struct timespec now_rt;
    clock_gettime(CLOCK_REALTIME, &now_rt);
    if (!abs) {
        out->tv_sec = now_rt.tv_sec + sec;
        out->tv_nsec = now_rt.tv_nsec + nsec;
    } else {
        // FreeBSD clock ids: 0 REALTIME, 4 MONOTONIC (also 11/12 MONOTONIC_PRECISE/FAST). Translate a monotonic
        // deadline into a realtime one.
        struct timespec now_c = now_rt;
        if (clockid != 0) clock_gettime(CLOCK_MONOTONIC, &now_c);
        int64_t dsec = sec - now_c.tv_sec, dnsec = nsec - now_c.tv_nsec;
        out->tv_sec = now_rt.tv_sec + dsec;
        out->tv_nsec = now_rt.tv_nsec + dnsec;
        while (out->tv_nsec < 0) {
            out->tv_nsec += 1000000000;
            out->tv_sec--;
        }
    }
    while (out->tv_nsec >= 1000000000) {
        out->tv_nsec -= 1000000000;
        out->tv_sec++;
    }
    return true;
}

// NPS5_UMTX_OP=1 (Unity profile; default off until the ASTRO/SAROS regression clears it): the umtx
// operations above. Off: the import behaves as it did unresolved (shim_unresolved_stub: abort, or 0
// with NPS5_UNRESOLVED_RET0=1).
extern void shim_unresolved_stub(GuestContext *ctx);
static int g_umtx_on = -1;
static int umtx_enabled(void) {
    if (g_umtx_on < 0) {
        const char *e = getenv("NPS5_UMTX_OP");
        g_umtx_on = e && e[0] == '1';
    }
    return g_umtx_on;
}
void nps5_hlesys_umtx_gate_reset(void) { g_umtx_on = -1; } // tests: re-read NPS5_UMTX_OP

void shim__umtx_op(GuestContext *ctx) {
    if (!umtx_enabled()) {
        shim_unresolved_stub(ctx);
        return;
    }
    const uint64_t obj = ctx->rdi;
    const int op = (int)ctx->rsi;
    const uint64_t val = ctx->rdx, uaddr = ctx->rcx, uaddr2 = ctx->r8;
    switch (op) {
        case 2:
        case 11:
        case 15: { // WAIT, WAIT_UINT, WAIT_UINT_PRIVATE
            const bool wide = op == 2;
            const void *w = obj ? NPS5_G2H(ctx, obj) : NULL;
            if (!w) {
                umtx_fail(ctx, UMTX_EFAULT);
                SHIM_RETURN();
            }
            struct timespec dl;
            bool bad;
            const bool timed = umtx_deadline(ctx, uaddr, uaddr2, &dl, &bad);
            if (bad) {
                umtx_fail(ctx, UMTX_EINVAL);
                SHIM_RETURN();
            }
            UmtxBucket *b = umtx_bucket(obj);
            pthread_mutex_lock(&b->lk);
            const uint64_t cur = wide ? __atomic_load_n((const uint64_t *)w, __ATOMIC_SEQ_CST)
                                      : __atomic_load_n((const uint32_t *)w, __ATOMIC_SEQ_CST);
            const uint64_t want = wide ? val : (uint32_t)val;
            int rc = 0;
            if (cur == want) {
                const uint64_t seq = b->seq;
                while (b->seq == seq && rc == 0)
                    rc = timed ? pthread_cond_timedwait(&b->cv, &b->lk, &dl) : pthread_cond_wait(&b->cv, &b->lk);
            }
            pthread_mutex_unlock(&b->lk);
            if (rc == ETIMEDOUT) {
                umtx_fail(ctx, UMTX_ETIMEDOUT);
                SHIM_RETURN();
            }
            RET32(ctx, 0);
        }
        case 3:
        case 16: { // WAKE, WAKE_PRIVATE
            UmtxBucket *b = umtx_bucket(obj);
            pthread_mutex_lock(&b->lk);
            b->seq++;
            pthread_cond_broadcast(&b->cv); // every waiter of the bucket re-checks: waking more than val is allowed
            pthread_mutex_unlock(&b->lk);
            RET32(ctx, 0);
        }
        default: {
            char what[64];
            snprintf(what, sizeof what, "operation %d not implemented: EINVAL", op);
            hs_once("_umtx_op", what);
            umtx_fail(ctx, UMTX_EINVAL);
            SHIM_RETURN();
        }
    }
}
