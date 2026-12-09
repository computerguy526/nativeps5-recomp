// SPDX-License-Identifier: GPL-2.0-or-later
//
// NPS5_GPU=kyty: the host side of KytyPS5's GPU stack inside the ps5recomp runtime (docs/m3/kyty-seam.md).
// The idea of running Kyty's GPU stack as a library behind another loader's NID exports, and the interface it is
// reached through (kytyGpuApi.h), come from the AstroHybrid project (kyty_gpu.dll + AnyPS5 patches 0021-0025);
// KytyPS5 is by Jetsku. This file is the nativeps5 host: guest memory stays with the runtime's VM layer.
//
//   routes     the 84 graphics exports (nps5_kyty_routes, generated) go to the library; everything else stays AnyPS5
//   memory     VM hooks -> register/unregister/protect_memory; an always-writable alias view per range (mach_vm_remap)
//   watches    the library arms 4 KiB tracker pages through protect_guest; nps5_kyty_watch.c folds them into 16 KiB
//              host pages; faults come in through the runtime's access resolver, system-call buffers through the host
//              access hooks. AnyPS5's allocation registry and write watch are not installed: one owner per range.
//   events     AGC/VideoOut event registrations go to AnyPS5's libkernel queues (libnps5_gpu: Nps5KytyHost*)
//   window     the library owns its window; run_on_main_thread gives it the main thread
//   exit       request_exit -> AnyPS5 libc LibcRequestExit (as its own window close does)

#define _DARWIN_C_SOURCE 1
#include "nps5_anyps5_config.h"

#if NPS5_HAVE_ANYPS5_AGC

#include <dispatch/dispatch.h>
#include <dlfcn.h>
#include <errno.h>
#include <execinfo.h>
#include <signal.h>
#include <sys/ucontext.h>
#include <mach/mach.h>
#include <mach/mach_vm.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#include <sched.h>
#include <unistd.h>

#include "kytyGpuApi.h"
#include "nps5_diag.h"
#include "nps5_log.h"
#include "nps5_hostcall.h"
#include "nps5_kyty.h"
#include "nps5_kyty_ranges_logic.h"
#include "nps5_kyty_watch.h"
#include "nps5_mem.h"
#include "nps5_trophy_host.h"
#include "nps5_ue5code.h"
#include "ps4_vfs.h"
#include "recomp_runtime.h"

#define USER_ZONE 0x200000000ULL
#define AGC_DRIVER_PAGE 0xEE0000000ULL
#define AGC_DRIVER_PAGE_BYTES (2u << 20)
// Kyty's AGC driver memory (function table, validator shader, register default tables): 2 MiB the PS5 system owns at a
// fixed guest address. The host maps it (zeroed, read-write) before the renderer starts, so it is an ordinary
// registered range with an alias; the library no longer mmaps into the arena view itself.
#define KYTY_DRIVER_DMEM 0xFE0000000ULL
#define KYTY_DRIVER_DMEM_BYTES (2u << 20)
#define KYTY_DRIVER_DMEM_NAME "kyty_driver_dmem"

static const KytyGpuApi *g_api;
static void *g_lib;
// The Kyty dylib handle (opened RTLD_LOCAL, so RTLD_DEFAULT lookups miss it); NULL before load.
void *nps5_kyty_lib_handle(void) { return g_lib; }
static void **g_entries; // per route
static bool g_active;
static int g_trace;
static KytyGpuHostInfo g_info;

// Host-side helpers in libnps5_gpu.dylib (AnyPS5 nps5-kyty-seam: libSceVideoOut/src/Nps5KytyHost.cpp). Optional: without
// them events are not delivered (the library is told so with an error from add_gpu_event).
static int (*p_add_event)(int64_t equeue, uint32_t kind, int64_t ident, void *udata);
static int (*p_delete_event)(int64_t equeue, uint32_t kind, int64_t ident);
static void (*p_deliver_event)(uint32_t kind, int64_t ident, uint64_t data);
static void (*p_publish_pad)(int port, const KytyGpuPadState *state);
static void (*p_publish_pad_motion)(int port, const float *motion); // 6 floats: accel m/s^2 xyz, gyro rad/s xyz (SDL axes); null on an older libnps5_gpu
static int (*p_start_pad_script)(void);
static void (*p_request_exit)(int code);

// Registered ranges (KRange in nps5_kyty_ranges_logic.h): sorted, disjoint. The alias is a second mapping of the same
// pages that no watch ever protects. NPS5_KYTY_RANGES_FAST=1 (default off): binary-search lookups (g_ranges_fast).
static pthread_mutex_t g_mu = PTHREAD_MUTEX_INITIALIZER;
static KRange *g_ranges;
static size_t g_nranges, g_capranges;
static bool g_want_alias = true;
static int g_ranges_fast,
    g_ranges_degraded; // degraded: an empty range was registered once (logic header: linear from then on)

// A copy of the range table the fault handler can read without a lock (it may interrupt a thread that holds g_mu):
// a sequence lock around a fixed array, rewritten under g_mu after every change of g_ranges.
#define SNAP_MAX 4096
typedef struct { uint64_t lo, hi; uint8_t *alias; } SnapRange;
static SnapRange g_snap[SNAP_MAX];
static _Atomic uint32_t g_snap_n;
static _Atomic uint64_t g_snap_seq;

static void snap_publish(void) { // under g_mu
  atomic_fetch_add_explicit(&g_snap_seq, 1, memory_order_acq_rel); // odd: being written
  const size_t n = g_nranges <= SNAP_MAX ? g_nranges : 0;          // too many: nothing is served (the slow path stays correct)
  for (size_t i = 0; i < n; i++) g_snap[i] = (SnapRange){g_ranges[i].lo, g_ranges[i].hi, g_ranges[i].alias};
  atomic_store_explicit(&g_snap_n, (uint32_t)n, memory_order_release);
  atomic_fetch_add_explicit(&g_snap_seq, 1, memory_order_acq_rel);
}

// The alias of guest [guest, guest+size), or NULL. Signal handler: no lock, no allocation.
static void *alias_of(uint64_t guest, uint64_t size) {
  for (int attempt = 0; attempt < 64; attempt++) {
    const uint64_t s1 = atomic_load_explicit(&g_snap_seq, memory_order_acquire);
    if (s1 & 1) continue;
    uint32_t lo = 0, hi = atomic_load_explicit(&g_snap_n, memory_order_acquire);
    void *found = NULL;
    while (lo < hi) { // sorted by address, disjoint
      const uint32_t mid = (lo + hi) / 2;
      const SnapRange r = g_snap[mid];
      if (guest < r.lo) hi = mid;
      else if (guest >= r.hi) lo = mid + 1;
      else {
        if (r.alias && size <= r.hi - guest) found = r.alias + (guest - r.lo);
        break;
      }
    }
    // The entry reads above must be complete before the sequence is read again (arm64 may reorder plain loads
    // past an acquire load): a torn entry never passes.
    atomic_thread_fence(memory_order_acquire);
    if (atomic_load_explicit(&g_snap_seq, memory_order_acquire) == s1) return found;
  }
  return NULL; // a writer is stuck behind this very thread: no emulation this time
}

// [kyty-seam] lines follow the shared convention (nps5_log.h): I lines unchanged, NPS5_LOG=kyty-seam:W silences them.
#define KLOG(...) NPS5_SLOG("kyty-seam", 'I', __VA_ARGS__)
#define KLOGW(...) NPS5_SLOG("kyty-seam", 'W', __VA_ARGS__)
#define KTRACE(...) do { if (g_trace) KLOG(__VA_ARGS__); } while (0)

__attribute__((noreturn)) static void fatal(const char *what) {
  NPS5_SLOG("kyty-seam", 'E', "FATAL: %s", what);
  abort();
}

bool nps5_kyty_active(void) { return g_active; }
GuestContext *nps5_kyty_ctx(void) {
  GuestContext *c = nps5_hostcall_ctx();
  return c ? c : recomp_get_current_ctx();
}

// Routes added after Kyty libraries without them were in use (pinned test rigs, KYTY_LIB overrides, an older
// components.lock pin). Before the route existed the thunk called AnyPS5's function under NPS5_GPU=kyty too, so with
// a library that lacks the NID it keeps doing that instead of stopping the process at the first call.
//   v1.4.7: sceAgcDcbSetIndexSize, sceAgcDmaDataPatchSetDstAddressOrOffset,
//           sceAgcDmaDataPatchSetSrcAddressOrOffsetOrImmediate, sceAgcFuseShaderHalves (Kyty NIDs 138-141)
bool nps5_kyty_route_keeps_anyps5(const char *nid) {
    static const char *const late[] = {"GIIW2J37e70", "IxYiarKlXxM", "cdDRpqcFGbU", "nApJjpKNBl4"};
    for (size_t i = 0; nid && i < sizeof late / sizeof *late; i++)
        if (strcmp(nid, late[i]) == 0) return true;
    return false;
}

// Opt-in routes: exports the table did not have that a later title imports and calls under NPS5_GPU=kyty. They are
// bound to the library only with NPS5_KYTY_OPTIN_ROUTES=1 (the title's profile sets it); without it the thunk keeps
// AnyPS5's function, as before the route existed, so the titles already on this runtime see no change. Kyty implements
// all four, but only kyty_gpu builds with seam rows 142-145 (the PPSA34056 Kyty line) export them: with an older
// library the route is unbound and a call stops the process (the start-up line names the NID).
//   2026-12: sceAgcGetPacketSize, sceAgcJumpPatchSetTarget_0300, sceAgcUpdatePrimState,
//            sceVideoOutLatencyControlWaitBeforeInput (AnyPS5's starts AnyPS5's own presentation device beside Kyty's)
bool nps5_kyty_route_optin(const char *nid) {
    static const char *const optin[] = {"Lkf86B98qPc", "Ikfdt-rIqCE", "Y3ymLfZ1384", "eb-gvTYQcoY"};
    for (size_t i = 0; nid && i < sizeof optin / sizeof *optin; i++)
        if (strcmp(nid, optin[i]) == 0) return true;
    return false;
}
static bool optin_routes_on(void) {
    const char *e = getenv("NPS5_KYTY_OPTIN_ROUTES");
    return e && atoi(e) > 0;
}

// A route the library lacks whose thunk keeps AnyPS5's function (bound at load); says so.
static bool keep_anyps5(const Nps5KytyRoute *r) {
    if (!nps5_kyty_route_keeps_anyps5(r->nid) || !*r->slot || *r->slot == r->raw) return false;
    KLOGW("kyty_gpu has no entry for %s (%s, %s): the library is older than this runtime, the export stays with "
          "AnyPS5 (update kyty_gpu to route it)",
          r->nid, r->name, r->library);
    return true;
}

void *nps5_kyty_entry(unsigned index) {
  void *e = index < nps5_kyty_route_count && g_entries ? g_entries[index] : NULL;
  if (!e) {
    const Nps5KytyRoute *r = index < nps5_kyty_route_count ? &nps5_kyty_routes[index] : NULL;
    fprintf(stderr, "[kyty-seam] FATAL: the game called %s (NID %s, %s) and kyty_gpu does not implement it\n", r ? r->name : "?", r ? r->nid : "?",
            r ? r->library : "?");
    abort();
  }
  return e;
}

// ---- alias views --------------------------------------------------------------------------------------------------

static uint8_t *alias_make(uint64_t lo, uint64_t hi) {
  if (!g_want_alias || g_nps5_arena.flat) return NULL;
  mach_vm_address_t at = 0;
  vm_prot_t cur = 0, max = 0;
  const mach_vm_address_t src = (mach_vm_address_t)(uintptr_t)g_nps5_arena.bias + lo;
  kern_return_t kr = mach_vm_remap(mach_task_self(), &at, hi - lo, 0, VM_FLAGS_ANYWHERE, mach_task_self(), src, FALSE, &cur, &max, VM_INHERIT_NONE);
  if (kr != KERN_SUCCESS) {
    KLOG("no alias for guest 0x%llx +0x%llx (mach_vm_remap %d): the library reads and writes the guest view", (unsigned long long)lo, (unsigned long long)(hi - lo), kr);
    return NULL;
  }
  // The copy inherits the protection of the guest view at this moment; the alias is always read-write.
  if (mach_vm_protect(mach_task_self(), at, hi - lo, FALSE, VM_PROT_READ | VM_PROT_WRITE) != KERN_SUCCESS) {
    mach_vm_deallocate(mach_task_self(), at, hi - lo);
    return NULL;
  }
  return (uint8_t *)(uintptr_t)at;
}
static void alias_free(uint8_t *alias, uint64_t bytes) {
  if (alias) mach_vm_deallocate(mach_task_self(), (mach_vm_address_t)(uintptr_t)alias, bytes);
}

// What the GPU may see, as nps5_anyps5.c decides it for AnyPS5's driver: committed direct, flexible and mmap memory of
// the application area. 0 = not registered.
static uint32_t flags_for(uint64_t g, uint64_t size, int prot, int kind, const char *name) {
  if (prot == 0) return 0;
  uint32_t f = 0;
  switch (kind) {
  case NPS5_EXT_MAPPED: break;
  case NPS5_EXT_FLEXIBLE: f |= KYTY_GPU_MEMORY_FLEXIBLE; break;
  case NPS5_EXT_DIRECT: f |= KYTY_GPU_MEMORY_DIRECT; break;
  default: return 0;
  }
  if (g < USER_ZONE) return 0;
  if (g < AGC_DRIVER_PAGE + AGC_DRIVER_PAGE_BYTES && g + size > AGC_DRIVER_PAGE) return 0;
  if (name && strncmp(name, "agc_", 4) == 0) return 0;
  if (name && strcmp(name, KYTY_DRIVER_DMEM_NAME) == 0) f |= KYTY_GPU_MEMORY_DIRECT; // the library treats it as direct memory
  if (prot & 1) f |= KYTY_GPU_MEMORY_CPU_READ;
  if (prot & 2) f |= KYTY_GPU_MEMORY_CPU_WRITE | KYTY_GPU_MEMORY_CPU_READ;
  // The GPU may read whatever is registered (command buffers and shader binaries also live in plain mmap memory) and
  // write what the guest may write or opened for the GPU (SCE_KERNEL_PROT_GPU_WRITE 0x20).
  f |= KYTY_GPU_MEMORY_GPU_READ;
  if (prot & 0x22) f |= KYTY_GPU_MEMORY_GPU_WRITE;
  return f;
}

// ---- range table side effects (the table logic is nps5_kyty_ranges_logic.h; all under g_mu) ----
static uint8_t *ops_alias_make(void *u, uint64_t lo, uint64_t hi) {
    (void)u;
    return alias_make(lo, hi);
}
static void ops_alias_free(void *u, uint8_t *alias, uint64_t bytes) {
    (void)u;
    alias_free(alias, bytes);
}
static void ops_publish(void *u) {
    (void)u;
    snap_publish();
}
static void ops_reg(void *u, uint64_t lo, uint64_t size, uint32_t flags, uint8_t *alias) {
    (void)u;
    const int rc = g_api->register_memory(lo, size, flags, alias);
    if (rc != KYTY_GPU_OK)
        KLOG("register_memory(0x%llx, 0x%llx, 0x%x) -> %d", (unsigned long long)lo, (unsigned long long)size, flags,
             rc);
    KTRACE("register 0x%llx +0x%llx flags 0x%x alias %p", (unsigned long long)lo, (unsigned long long)size, flags,
           (void *)alias);
}
static void ops_unreg(void *u, uint64_t lo, uint64_t size) {
    (void)u;
    const int rc = g_api->unregister_memory(lo, size);
    if (rc != KYTY_GPU_OK)
        KLOG("unregister_memory(0x%llx, 0x%llx) -> %d", (unsigned long long)lo, (unsigned long long)size, rc);
    KTRACE("unregister 0x%llx +0x%llx", (unsigned long long)lo, (unsigned long long)size);
}
static void ops_forget(void *u, uint64_t lo, uint64_t size) {
    (void)u;
    nps5_kyty_watch_forget(lo, size);
}
static KRangeOps ranges_ops(void) {
    return (KRangeOps){.v = &g_ranges,
                       .n = &g_nranges,
                       .cap = &g_capranges,
                       .fast = g_ranges_fast,
                       .degraded = &g_ranges_degraded,
                       .u = NULL,
                       .alias_make = ops_alias_make,
                       .alias_free = ops_alias_free,
                       .publish = ops_publish,
                       .reg = ops_reg,
                       .unreg = ops_unreg,
                       .forget = ops_forget};
}
static void range_add(uint64_t lo, uint64_t hi, uint32_t flags) {
    const KRangeOps o = ranges_ops();
    kr_range_add(&o, lo, hi, flags);
}
static void drop_span(uint64_t lo, uint64_t hi) {
    const KRangeOps o = ranges_ops();
    kr_drop_span(&o, lo, hi);
}

static void hook_map(void *user, uint64_t addr, uint64_t size, int prot, int kind, const char *name) {
  (void)user;
  const uint32_t f = flags_for(addr, size, prot, kind, name);
  pthread_mutex_lock(&g_mu);
  const KRangeOps o = ranges_ops();
  kr_map(&o, addr, size, f);
  pthread_mutex_unlock(&g_mu);
}

static void hook_unmap(void *user, uint64_t addr, uint64_t size) {
  (void)user;
  pthread_mutex_lock(&g_mu);
  drop_span(addr, addr + size);
  pthread_mutex_unlock(&g_mu);
}

static void hook_protect(void *user, uint64_t addr, uint64_t size, int prot, int kind, const char *name) {
  (void)user;
  const uint32_t f = flags_for(addr, size, prot, kind, name);
  const uint64_t hi = addr + size;
  pthread_mutex_lock(&g_mu);
  if (!f) {
    drop_span(addr, hi);
    pthread_mutex_unlock(&g_mu);
    return;
  }
  // Fully inside one registered range: a protection change the library is told about; the alias stays. Anything
  // else (parts were inaccessible and never registered): register the whole span afresh.
  const KRangeOps o = ranges_ops();
  const ptrdiff_t at = kr_find_containing(&o, addr, hi);
  if (at >= 0) {
      KRange *r = &g_ranges[at];
      if (r->lo == addr && r->hi == hi) r->flags = f; // a partial change keeps the range's flags as registered
      if (g_api->protect_memory) {
          const int rc = g_api->protect_memory(addr, size, f);
          if (rc != KYTY_GPU_OK)
              KLOG("protect_memory(0x%llx, 0x%llx, 0x%x) -> %d", (unsigned long long)addr, (unsigned long long)size, f,
                   rc);
      }
      KTRACE("protect 0x%llx +0x%llx flags 0x%x", (unsigned long long)addr, (unsigned long long)size, f);
      pthread_mutex_unlock(&g_mu);
      return;
  }
  drop_span(addr, hi);
  range_add(addr, hi, f);
  pthread_mutex_unlock(&g_mu);
}

// Two guest ranges share their pages (direct memory mapped twice). A watch on one does not trap a store through the
// other. Not handled in the spike: said in the log so a stale-data bug can be traced to it.
static void hook_alias(void *user, uint64_t a, uint64_t b, uint64_t size) {
  (void)user;
  KLOG("WARNING: guest 0x%llx and 0x%llx (+0x%llx) share pages; page watches cannot see writes through the other address", (unsigned long long)a,
       (unsigned long long)b, (unsigned long long)size);
}

// ---- host callbacks -----------------------------------------------------------------------------------------------

static void cb_log(void *user, int level, const char *message) {
  (void)user;
  fprintf(stderr, "[kyty %d] %s\n", level, message ? message : "");
}
static int cb_add_event(void *user, int64_t equeue, uint32_t kind, int64_t ident, void *udata) {
  (void)user;
  return p_add_event ? p_add_event(equeue, kind, ident, udata) : (int)0x80020009u;
}
static int cb_delete_event(void *user, int64_t equeue, uint32_t kind, int64_t ident) {
  (void)user;
  return p_delete_event ? p_delete_event(equeue, kind, ident) : (int)0x80020009u;
}
static void cb_deliver_event(void *user, uint32_t kind, int64_t ident, uint64_t data) {
  (void)user;
  if (p_deliver_event) p_deliver_event(kind, ident, data);
}
static int cb_query_memory(void *user, uint64_t address, uint64_t *base, uint64_t *size, uint32_t *flags, const void **alias) {
  (void)user;
  int rc = -1;
  pthread_mutex_lock(&g_mu);
  const KRangeOps o = ranges_ops();
  const ptrdiff_t at = kr_find_addr(&o, address);
  if (at >= 0) {
      const KRange *r = &g_ranges[at];
      if (base) *base = r->lo;
      if (size) *size = r->hi - r->lo;
      if (flags) *flags = r->flags;
      if (alias) *alias = r->alias;
      rc = 0;
  }
  pthread_mutex_unlock(&g_mu);
  return rc;
}
static const char *cb_app0(void *user) {
  (void)user;
  const char *e = getenv("NPS5_APP0_DIR");
  return e && *e ? e : ps4_vfs_get_app_root();
}
static void cb_publish_pad(void *user, int port, const KytyGpuPadState *state) {
  (void)user;
  if (p_publish_pad && state) p_publish_pad(port, state);
}
static void cb_publish_pad_motion(void *user, int port, const KytyGpuPadMotion *motion) {
  (void)user;
  if (!p_publish_pad_motion || !motion) return;
  const float six[6] = {motion->acceleration[0], motion->acceleration[1], motion->acceleration[2],
                        motion->angular_velocity[0], motion->angular_velocity[1], motion->angular_velocity[2]};
  p_publish_pad_motion(port, six);
}
static void cb_request_exit(void *user, int code) {
  (void)user;
  KLOG("the library asked to exit (code %d)", code);
  if (p_request_exit) p_request_exit(code);
  else exit(code);
}
static const KytyGpuHostInfo *cb_host_info(void *user) {
  (void)user;
  return &g_info;
}
static int cb_protect_guest(void *user, uint64_t address, uint64_t size, uint32_t watch) {
  (void)user;
  return nps5_kyty_watch_set(address, size, watch);
}
static int cb_run_on_main(void *user, void (*fn)(void *), void *arg, int wait) {
  (void)user;
  if (!fn) return -1;
  if (pthread_main_np()) { // already there (start_graphics is called from the main thread at start-up)
    if (wait) fn(arg);
    else dispatch_async_f(dispatch_get_main_queue(), arg, fn);
    return 0;
  }
  if (wait) dispatch_sync_f(dispatch_get_main_queue(), arg, fn);
  else dispatch_async_f(dispatch_get_main_queue(), arg, fn);
  return 0;
}
static uint64_t cb_call_guest(void *user, uint64_t function, const uint64_t *a) {
  (void)user;
  if (!nps5_hostcall_ctx() || !a) {
    KLOG("call_guest(0x%llx) outside a routed call on a guest thread: refused", (unsigned long long)function);
    return ~0ull;
  }
  return nps5_hostcall_run(a[0], a[1], a[2], a[3], a[4], a[5], function);
}

static int cb_fault_load(void *user, uint64_t *address, uint32_t *size) {
  (void)user;
  return nps5_kyty_watch_fault_load(address, size);
}
static int cb_fault_load_apply(void *user, const void *bytes, uint32_t size) {
  (void)user;
  return nps5_kyty_watch_fault_load_apply(bytes, size);
}
static int cb_extract_ue5(void *user, const KytyGpuUe5Query *q, KytyGpuUe5Result *out) {
    (void)user;
    if (!q || !out) return -1;
    const int rc = nps5_ue5_extract_groups(q, out);
    KLOG("UE5 shader library: rc %d, %u containers, %u libraries, %u groups (%u decoded, %u failed, %u skipped), %llu "
         "-> %llu bytes, %llu ms",
         rc, out->containers, out->libraries, out->groups_total, out->groups_decoded, out->groups_failed,
         out->groups_skipped, (unsigned long long)out->compressed_bytes, (unsigned long long)out->raw_bytes,
         (unsigned long long)out->ms);
    return rc;
}

static KytyGpuHostCallbacks g_host = {
    .struct_size = sizeof(KytyGpuHostCallbacks),
    .abi_version = KYTY_GPU_ABI_VERSION,
    .log = cb_log,
    .add_gpu_event = cb_add_event,
    .delete_gpu_event = cb_delete_event,
    .deliver_event = cb_deliver_event,
    .query_memory = cb_query_memory,
    .app0_path = cb_app0,
    .donate_guest_range = NULL,
    .publish_pad = cb_publish_pad,
    .request_exit = cb_request_exit,
    .fetch_pad_output = NULL,
    .publish_pad_motion = cb_publish_pad_motion, // the library checks it for null; a no-op when libnps5_gpu predates it
    .host_info = cb_host_info,
    .protect_guest = cb_protect_guest,
    .run_on_main_thread = cb_run_on_main,
    .call_guest = cb_call_guest,
    .fault_load = cb_fault_load,
    .fault_load_apply = cb_fault_load_apply,
    .extract_ue5_shader_groups = cb_extract_ue5,
};

// ---- runtime wiring -----------------------------------------------------------------------------------------------

static int host_mprotect(void *host, size_t len, int prot) { return mprotect(host, len, prot); }
static int api_fault(uint64_t guest_page, int is_write) { return g_api->handle_fault ? g_api->handle_fault(guest_page, is_write) : 0; }

// Runtime modules that write guest memory the GPU reads (libSceFont glyph atlases, the video decoders) call this
// after the store, as they did under AnyPS5. The page watch cannot see a store the host makes itself with the
// guest still holding the page, so Kyty is told the range changed. A no-op when Kyty is not the back end.
void ps4_gnm_notify_cpu_write(uint64_t addr, uint64_t size) {
    if (g_api && g_api->invalidate_memory && size) g_api->invalidate_memory(addr, size);
}
// Who faults: a guest thread (it has a guest context) or a thread of the library / the host (the library's own command
// processor and workers touching guest memory through the guest's view trap on the library's own watches).
static _Atomic uint64_t g_faults_guest_thread, g_faults_other_thread, g_resolve_ns;
// ---- alias trim (NPS5_KYTY_ALIAS_TRIM_MS=<ms>, default off) ----------------------------------------------------------
// macOS counts a page in phys_footprint once per mapping that has it in the page table: every guest page the library
// has read or written through its alias view counts TWICE (measured: 1 GiB touched through both views = 2049 MiB),
// although it is one physical page. In a level the library reads gigabytes of texture source data through the alias,
// so the footprint the machine guard and the self limit look at overstates the memory by that amount. The trim drops
// the alias views' page-table entries (protection none, then read-write again: the mapping and the pages stay, the
// next access maps the page again), so only pages used through the alias since the last pass count twice. An access
// that lands in the instant between the two protection calls faults and is simply retried.
// A fault being resolved may use the alias from inside the signal handler (emulated accesses, the library's handler
// reading and writing guest bytes); a second fault there would be fatal. So a pass waits until no resolution is in
// flight and holds new ones at the gate (a few milliseconds) while the views are closed.
static _Atomic uint64_t g_trim_passes, g_trim_retries, g_trim_ns, g_trim_skipped;
static bool g_trim_on;
static _Atomic int g_trim_gate, g_alias_users;
static void alias_user_enter(void) {
  for (;;) {
    atomic_fetch_add_explicit(&g_alias_users, 1, memory_order_seq_cst);
    if (!atomic_load_explicit(&g_trim_gate, memory_order_seq_cst)) return;
    atomic_fetch_sub_explicit(&g_alias_users, 1, memory_order_seq_cst);
    while (atomic_load_explicit(&g_trim_gate, memory_order_acquire)) sched_yield();
  }
}
static void alias_user_leave(void) { atomic_fetch_sub_explicit(&g_alias_users, 1, memory_order_seq_cst); }
static bool in_alias(uint64_t host) { // signal handler: no lock
  for (int attempt = 0; attempt < 64; attempt++) {
    const uint64_t s1 = atomic_load_explicit(&g_snap_seq, memory_order_acquire);
    if (s1 & 1) continue;
    const uint32_t n = atomic_load_explicit(&g_snap_n, memory_order_acquire);
    bool found = false;
    for (uint32_t i = 0; i < n && !found; i++) {
      const SnapRange r = g_snap[i];
      const uint64_t a = (uint64_t)(uintptr_t)r.alias;
      found = a && host >= a && host - a < r.hi - r.lo;
    }
    // The entry reads above must be complete before the sequence is read again (arm64 may reorder plain loads
    // past an acquire load): a torn entry never passes.
    atomic_thread_fence(memory_order_acquire);
    if (atomic_load_explicit(&g_snap_seq, memory_order_acquire) == s1) return found;
  }
  return false;
}
static void *trim_thread(void *arg) {
  const unsigned ms = (unsigned)(uintptr_t)arg;
  for (;;) {
    usleep(ms * 1000u);
    const uint64_t t0 = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    pthread_mutex_lock(&g_mu);
    // Never wait with the gate closed: a resolution in flight may be waiting for a thread that would then stand at the
    // gate (k4hx1 hung that way). Look for an instant without one, for at most 250 ms, else skip this pass.
    bool mine = false;
    while (!mine && clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - t0 < 250000000ull) {
      if (atomic_load_explicit(&g_alias_users, memory_order_seq_cst) == 0) {
        atomic_store_explicit(&g_trim_gate, 1, memory_order_seq_cst);
        mine = atomic_load_explicit(&g_alias_users, memory_order_seq_cst) == 0;
        if (!mine) atomic_store_explicit(&g_trim_gate, 0, memory_order_seq_cst);
      }
      if (!mine) sched_yield();
    }
    if (!mine) { pthread_mutex_unlock(&g_mu); atomic_fetch_add_explicit(&g_trim_skipped, 1, memory_order_relaxed); continue; }
    for (size_t i = 0; i < g_nranges; i++) {
      const KRange *r = &g_ranges[i];
      if (!r->alias) continue;
      const mach_vm_address_t at = (mach_vm_address_t)(uintptr_t)r->alias;
      if (mach_vm_protect(mach_task_self(), at, r->hi - r->lo, FALSE, VM_PROT_NONE) == KERN_SUCCESS)
        mach_vm_protect(mach_task_self(), at, r->hi - r->lo, FALSE, VM_PROT_READ | VM_PROT_WRITE);
    }
    atomic_store_explicit(&g_trim_gate, 0, memory_order_seq_cst);
    pthread_mutex_unlock(&g_mu);
    atomic_fetch_add_explicit(&g_trim_ns, clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - t0, memory_order_relaxed);
    atomic_fetch_add_explicit(&g_trim_passes, 1, memory_order_relaxed);
  }
  return NULL;
}

static int access_resolve(void *uctx, uint64_t host_addr, int is_write) {
  if (g_trim_on && in_alias(host_addr)) { // an access of the library in the instant a trim pass had its view closed
    static _Thread_local uint64_t last;
    static _Thread_local unsigned again;
    again = last == host_addr ? again + 1 : 0;
    last = host_addr;
    if (again < 100000) {
      atomic_fetch_add_explicit(&g_trim_retries, 1, memory_order_relaxed);
      if (again > 8) sched_yield();
      return 1;
    }
  }
  const uint64_t t0 = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
  if (g_trim_on) alias_user_enter();
  const int ours = nps5_kyty_watch_fault_ctx(uctx, host_addr, is_write);
  if (g_trim_on) alias_user_leave();
  if (ours) {
    atomic_fetch_add_explicit(recomp_get_current_ctx() ? &g_faults_guest_thread : &g_faults_other_thread, 1, memory_order_relaxed);
    atomic_fetch_add_explicit(&g_resolve_ns, clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - t0, memory_order_relaxed);
  }
  return ours;
}
static void write_begin(void *host, size_t len) { if (g_trim_on) alias_user_enter(); nps5_kyty_watch_prepare(host, len, 1); if (g_trim_on) alias_user_leave(); }
static void write_end(void *host, size_t len) { (void)host; (void)len; } // the pages stay open and are known written
static void read_prepare(const void *host, size_t len) { if (g_trim_on) alias_user_enter(); nps5_kyty_watch_prepare(host, len, 0); if (g_trim_on) alias_user_leave(); }

// ABI 1.9 discard_memory (NPS5_AMPR_KYTY_DISCARD, libSceAmpr/nps5_ampr_discard.h): the caller overwrites every byte of
// the guest range [addr, addr + size) next. The library hands the whole tracker pages inside it to the CPU without
// reading back what the GPU wrote there. 1 when it did; 0 when Kyty is not the back end, the library predates 1.9, or
// nothing in the range was watched. The write itself still goes through the kernel-I/O prepare (nps5_kio.h).
int nps5_kyty_discard_for_overwrite(uint64_t addr, uint64_t size) {
    if (!g_api || size == 0 || g_api->struct_size < KYTY_GPU_API_SIZE_1_8 + sizeof(void *) || !g_api->discard_memory)
        return 0;
    if (g_trim_on) alias_user_enter();
    const int rc = g_api->discard_memory(addr, size);
    if (g_trim_on) alias_user_leave();
    return rc == 1;
}

// NPS5_KYTY_FAULT_LOG=<n> (diagnostic, default off): the first n handle_fault calls that take longer than 1 ms, with the
// thread's call stack (who touches a GPU-owned page), and the first n instructions next to an access-watched page that
// the emulator does not cover. Written from the signal handler with stdio: for diagnosis runs only.
static _Atomic int g_fault_log_left, g_declined_log_left;
static void on_slow(uint64_t guest, int is_write, unsigned kind, uint64_t ns) {
  if (atomic_fetch_sub(&g_fault_log_left, 1) <= 0) return;
  static const char *const kinds[4] = {"faulting page write-watched", "faulting page access-watched", "neighbour write-watched", "neighbour access-watched"};
  char name[64] = "";
  pthread_getname_np(pthread_self(), name, sizeof name);
  fprintf(stderr, "[kyty-seam] slow fault: %.2f ms, %s of guest 0x%llx (%s), %s thread '%s'; stack:\n", (double)ns / 1e6, is_write ? "store" : "load",
          (unsigned long long)guest, kinds[kind & 3], recomp_get_current_ctx() ? "guest" : "library/host", name);
  void *frames[48];
  const int n = backtrace(frames, 48);
  backtrace_symbols_fd(frames, n, 2);
}
static void on_declined(void *uctx, uint64_t guest, int is_write) {
  if (atomic_fetch_sub(&g_declined_log_left, 1) <= 0) return;
  const ucontext_t *uc = uctx;
  uint32_t insn = 0;
  uint64_t pc = 0;
  if (uc && uc->uc_mcontext) {
    pc = arm_thread_state64_get_pc(uc->uc_mcontext->__ss);
    memcpy(&insn, (const void *)(uintptr_t)pc, 4);
  }
  Dl_info info = {0};
  dladdr((const void *)(uintptr_t)pc, &info);
  fprintf(stderr, "[kyty-seam] not emulated: instruction 0x%08x at %s+0x%llx (%s), %s of guest 0x%llx\n", insn, info.dli_sname ? info.dli_sname : "?",
          (unsigned long long)(pc - (uint64_t)(uintptr_t)info.dli_saddr), info.dli_fname ? strrchr(info.dli_fname, '/') ? strrchr(info.dli_fname, '/') + 1 : info.dli_fname : "?",
          is_write ? "store" : "load", (unsigned long long)guest);
}

// NPS5_KYTY_WATCH_REPAIR=<bits> (default 0; ryoverlap 2026-12-09): see Nps5KytyWatchConfig.repair. 1 = a guest access
// that faults on a page the watch table does not arm, while the kernel forbids it and the guest allows it, gets the
// table's protection when the page is noted stale (a watch dropped by forget while armed, or a failed host protection
// call; else it stays the crash it was); every such
// fault is printed (first 16, from the signal handler: diagnosis). 2 = forget re-applies the guest protection of the
// pages it drops while armed. 3 = both.
static _Atomic int g_stale_log_left = 16;
static bool watch_mapped(uint64_t host) {
    Nps5FaultInfo fi;
    nps5_mem_classify(host, &fi); // async-signal-safe
    return fi.cls == NPS5_FA_MAPPED;
}
static void on_stale(uint64_t guest, int is_write, unsigned gbyte, unsigned wbyte, int kernel_prot, int repaired,
                     int mapped) {
    if (atomic_fetch_sub(&g_stale_log_left, 1) <= 0) return;
    char name[64] = "";
    pthread_getname_np(pthread_self(), name, sizeof name);
    fprintf(stderr,
            "[kyty-seam] stale protection: %s of guest 0x%llx on a page the watch table leaves open (watch 0x%02x, "
            "guest record 0x%02x%s, "
            "kernel prot %d, %s) on %s thread '%s': %s\n",
            is_write ? "store" : "load", (unsigned long long)guest, wbyte, gbyte,
            (gbyte & 0x40) ? ((gbyte & 0x20) ? " = a host protection call failed" : " = dropped by forget while armed")
                           : "",
            kernel_prot, mapped ? "live guest mapping" : "not a live guest mapping",
            recomp_get_current_ctx() ? "guest" : "library/host", name,
            repaired ? "repaired, retried" : "not repaired (crash report follows)");
}

static void print_stats(const char *when, const Nps5KytyWatchStats *p, uint64_t pg, uint64_t po, uint64_t pr, double seconds) {
  Nps5KytyWatchStats s;
  nps5_kyty_watch_stats(&s);
  const uint64_t fg = atomic_load(&g_faults_guest_thread), fo = atomic_load(&g_faults_other_thread), rn = atomic_load(&g_resolve_ns);
  const uint64_t faults = s.faults - p->faults, pages = s.fault_pages - p->fault_pages, ons = s.owner_ns - p->owner_ns;
  KLOG("watch %s: %llu sets, %llu host protects, %llu faults (%llu stores, %llu loads; %llu on guest threads, %llu on library/host threads; %llu raced retries), "
       "%llu tracker pages offered (%llu collateral from 16 KiB pages, %llu left armed), in the library's handle_fault %.1f us/page avg (%llu calls > 100 us, max %.2f ms), "
       "resolver total %.1f us/fault, %llu prepared; false sharing: %llu accesses emulated on the alias, %llu not emulable, %llu straddling into a watched page; %llu loads served by the library%s",
       when, (unsigned long long)(s.sets - p->sets), (unsigned long long)(s.host_protects - p->host_protects), (unsigned long long)faults,
       (unsigned long long)(s.write_faults - p->write_faults), (unsigned long long)(faults - (s.write_faults - p->write_faults)), (unsigned long long)(fg - pg),
       (unsigned long long)(fo - po), (unsigned long long)(s.raced - p->raced), (unsigned long long)pages, (unsigned long long)(s.collateral_pages - p->collateral_pages),
       (unsigned long long)(s.unresolved - p->unresolved), pages ? (double)ons / 1000.0 / (double)pages : 0.0, (unsigned long long)(s.slow_calls - p->slow_calls),
       (double)s.owner_max_ns / 1e6, faults ? (double)(rn - pr) / 1000.0 / (double)faults : 0.0, (unsigned long long)(s.prepares - p->prepares), (unsigned long long)(s.emulated - p->emulated),
       (unsigned long long)(s.emu_declined - p->emu_declined), (unsigned long long)(s.straddles - p->straddles), (unsigned long long)(s.loads_served - p->loads_served), "");
  static const char *const kind[4] = {"faulting page write-watched", "faulting page access-watched", "neighbour write-watched", "neighbour access-watched"};
  for (int i = 0; i < 4; i++) {
    const uint64_t c = s.kind_calls[i] - p->kind_calls[i], ns = s.kind_ns[i] - p->kind_ns[i];
    if (c) KLOG("watch %s:   %-28s %6llu calls, %8.1f us avg, %8.2f ms total", when, kind[i], (unsigned long long)c, (double)ns / 1000.0 / (double)c, (double)ns / 1e6);
  }
  if (seconds > 0 && faults) KLOG("watch %s: %.0f faults/s, %.1f ms/s inside handle_fault", when, (double)faults / seconds, (double)ons / 1e6 / seconds);
  if (s.forget_armed != p->forget_armed || s.stale_faults != p->stale_faults || s.protect_failed != p->protect_failed)
      KLOG("watch %s: %llu host pages dropped while armed (%llu protections restored at the drop), %llu host "
           "protection calls failed, "
           "%llu stale-protection faults (%llu repaired)",
           when, (unsigned long long)(s.forget_armed - p->forget_armed),
           (unsigned long long)(s.forget_restored - p->forget_restored),
           (unsigned long long)(s.protect_failed - p->protect_failed),
           (unsigned long long)(s.stale_faults - p->stale_faults),
           (unsigned long long)(s.stale_repaired - p->stale_repaired));
}

// NPS5_KYTY_STATS=<n> with n > 1: a line every n seconds with the numbers of that interval (a run that ends by a signal
// never reaches the exit line).
static void *stats_thread(void *arg) {
  const unsigned every = (unsigned)(uintptr_t)arg;
  Nps5KytyWatchStats prev = {0};
  uint64_t pg = 0, po = 0, pr = 0;
  for (;;) {
    sleep(every);
    static nps5_log_rl rl_interval, rl_trim;   // periodic lines: NPS5_LOG_RATE=FIRST,EVERY thins them (unset: all, as before)
    unsigned long long hid_;
    if (nps5_log_rl_pass_in(nps5_log_config(), &rl_interval, &hid_)) {
      if (hid_) KLOG("(x%llu repeated; %llu not shown)", hid_ + 1, hid_);
      print_stats("interval", &prev, pg, po, pr, (double)every);
      pthread_mutex_lock(&g_mu);
      const size_t nr = g_nranges;
      pthread_mutex_unlock(&g_mu);
      KLOG("range table: %zu registered ranges (NPS5_KYTY_RANGES_FAST=%d%s)", nr, g_ranges_fast,
           g_ranges_degraded ? ", degraded to linear" : "");
    }
    if (g_trim_on && nps5_log_rl_pass_in(nps5_log_config(), &rl_trim, &hid_))
      KLOG("alias trim: %llu passes (%llu skipped: no quiet instant), %.1f ms in total, %llu accesses retried", (unsigned long long)atomic_load(&g_trim_passes),
           (unsigned long long)atomic_load(&g_trim_skipped), (double)atomic_load(&g_trim_ns) / 1e6, (unsigned long long)atomic_load(&g_trim_retries));
    nps5_kyty_watch_stats(&prev);
    pg = atomic_load(&g_faults_guest_thread);
    po = atomic_load(&g_faults_other_thread);
    pr = atomic_load(&g_resolve_ns);
  }
  return NULL;
}

static void at_exit(void) {
  if (getenv("NPS5_KYTY_STATS")) {
    const Nps5KytyWatchStats zero = {0};
    print_stats("total", &zero, 0, 0, 0, 0);
  }
  // Not while a crash is being reported (the report ends in exit() on the crashing thread): the library's teardown
  // would run on top of whatever state the fault left (seen: a C++ exception from a mutex inside it, which turned
  // the report into "recursive crash").
  if (g_api && g_api->shutdown && !g_nps5_in_crash_handler && !getenv("NPS5_KYTY_NO_SHUTDOWN")) g_api->shutdown();
}

static void *sym(void *image, const char *name) { return image ? dlsym(image, name) : NULL; }

// ---- NPS5_TROPHIES=1: Kyty's trophy library (libs/libTrophy.cpp, in kyty_gpu) answers the NpTrophy2 and
// NpUniversalDataSystem calls of the game and shows the toasts. The library is told where the title's trophy package
// is (the game image's sce_sys/trophy2) and where to keep the unlock record and the list a viewer reads (the folder
// above the per-title /data root: <root>/_Trophies/<title>/). Done once, on the first call or at guest_ready.
static int (*p_trophy_configure)(const char *, const char *, const char *, int);
static int (*p_trophy_call)(const char *, const uint64_t *, int32_t *);
static int (*p_trophy_call_float)(const char *, uint64_t, uint64_t, double, int, int32_t *);
static pthread_once_t g_trophy_once = PTHREAD_ONCE_INIT;
static int g_trophy_ok;
static int g_trophy_host_set;

static void trophy_configure_once(void) {
    const char *title = getenv("NPS5_TITLE_ID");
    const char *app0 = ps4_vfs_get_app_root();
    char data[1024];
    if (!title || !*title || !app0 || !*app0 || ps4_vfs_resolve("/data", data, sizeof data) != 0) {
        KLOG("trophies: no title id, game image or /data root (NPS5_TITLE_ID=%s): the shims answer as stubs",
             title ? title : "");
        return;
    }
    char *slash = strrchr(data, '/');
    if (!slash || slash == data) return;
    *slash = '\0'; // the folder above /data
    if (p_trophy_configure(title, app0, data, -1) != 0) {
        KLOG("trophies: kyty_gpu refused the configuration");
        return;
    }
    g_trophy_ok = 1;
    KLOG("trophies: %s, unlock record and list under %s/_Trophies/%s", title, data, title);
}

static int trophy_call(const char *nid, const uint64_t *args, int32_t *result) {
    pthread_once(&g_trophy_once, trophy_configure_once);
    return g_trophy_ok ? p_trophy_call(nid, args, result) : 0;
}

static int trophy_call_float(const char *nid, uint64_t a0, uint64_t a1, double v, int is_f32, int32_t *result) {
    pthread_once(&g_trophy_once, trophy_configure_once);
    return g_trophy_ok ? p_trophy_call_float(nid, a0, a1, v, is_f32, result) : 0;
}

static const Nps5TrophyHost g_trophy_host = {.call = trophy_call, .call_float = trophy_call_float};

static void trophies_register(void) {
    const char *e = getenv("NPS5_TROPHIES");
    if (!e || strcmp(e, "1") != 0) return;
    p_trophy_configure = (int (*)(const char *, const char *, const char *, int))sym(g_lib, "KytyGpuTrophyConfigure");
    p_trophy_call = (int (*)(const char *, const uint64_t *, int32_t *))sym(g_lib, "KytyGpuTrophyCall");
    p_trophy_call_float =
        (int (*)(const char *, uint64_t, uint64_t, double, int, int32_t *))sym(g_lib, "KytyGpuTrophyCallFloat");
    if (!p_trophy_configure || !p_trophy_call || !p_trophy_call_float) {
        KLOG("WARNING: NPS5_TROPHIES=1 but kyty_gpu has no KytyGpuTrophy* exports: rebuild it; the trophy shims answer "
             "as stubs");
        return;
    }
    nps5_trophy_set_host(&g_trophy_host);
    g_trophy_host_set = 1;
    KLOG("trophies: on (NPS5_TROPHIES=1)");
}

bool nps5_kyty_startup(GuestContext *ctx, void *gpu_image) {
  const char *e = getenv("NPS5_GPU");
  if (!e || strcmp(e, "kyty") != 0) return false;
  g_trace = getenv("NPS5_KYTY_TRACE") && atoi(getenv("NPS5_KYTY_TRACE")) > 0;
  const char *al = getenv("NPS5_KYTY_ALIAS");
  g_want_alias = !(al && strcmp(al, "0") == 0);
  const char *rf = getenv("NPS5_KYTY_RANGES_FAST");
  g_ranges_fast = rf && strcmp(rf, "1") == 0;
  if (g_ranges_fast) KLOG("range table: binary search (NPS5_KYTY_RANGES_FAST=1)");

  const char *path = getenv("NPS5_KYTY_GPU_LIB");
  // An explicit path, or the copy next to the binary: never a bare name (that would search the working directory
  // and DYLD paths for a library to load).
  const char *tries[] = {path, "@rpath/kyty_gpu.dylib", "@executable_path/kyty_gpu.dylib", "@executable_path/libkyty_gpu.dylib"};
  for (size_t i = path && *path ? 0 : 1; i < sizeof tries / sizeof *tries && !g_lib; i++) {
    g_lib = dlopen(tries[i], RTLD_NOW | RTLD_LOCAL);
    if (!g_lib && i == 0) { fprintf(stderr, "[kyty-seam] FATAL: NPS5_KYTY_GPU_LIB=%s: %s\n", path, dlerror()); abort(); }
  }
  if (!g_lib) { fprintf(stderr, "[kyty-seam] FATAL: NPS5_GPU=kyty but kyty_gpu.dylib is not loadable (%s); set NPS5_KYTY_GPU_LIB\n", dlerror()); abort(); }
  KytyGpuGetApiFn get = (KytyGpuGetApiFn)dlsym(g_lib, "KytyGpuGetApi");
  if (!get) fatal("kyty_gpu has no KytyGpuGetApi");
  g_api = get(KYTY_GPU_ABI_VERSION);
  if (!g_api) fatal("kyty_gpu refused this host's ABI (KytyGpuGetApi returned null)");
  if ((g_api->abi_version >> 16) != KYTY_GPU_ABI_VERSION_MAJOR || g_api->struct_size < KYTY_GPU_API_SIZE_1_7 ||
      (g_api->abi_version & 0xffff) < 6)
      fatal("kyty_gpu is not an ABI 1.6 library (hosted memory): rebuild it with this kytyGpuApi.h");
  // The watch table is built for one host page size.
  if (getpagesize() != (1 << NPS5_KW_HOST_SHIFT)) fatal("host page size is not the one the watch table was built for");
  if (!g_api->init || !g_api->register_memory || !g_api->unregister_memory) fatal("kyty_gpu lacks init/register_memory/unregister_memory");

  nps5_ue5_set_process(ctx);
  const Nps5Arena *a = &g_nps5_arena;
  g_info = (KytyGpuHostInfo){.struct_size = sizeof g_info,
                             .flags = KYTY_GPU_HOST_HOSTED_MEMORY | KYTY_GPU_HOST_MAIN_QUEUE,
                             .guest_bias = (uint64_t)(uintptr_t)a->bias,
                             .guest_lo = a->guest_lo,
                             .guest_hi = a->guest_hi,
                             .host_page_size = (uint32_t)getpagesize(),
                             .tracker_page_size = 1u << NPS5_KW_TRACK_SHIFT};
  p_add_event = (int (*)(int64_t, uint32_t, int64_t, void *))sym(gpu_image, "Nps5KytyHostAddGpuEvent");
  p_delete_event = (int (*)(int64_t, uint32_t, int64_t))sym(gpu_image, "Nps5KytyHostDeleteGpuEvent");
  p_deliver_event = (void (*)(uint32_t, int64_t, uint64_t))sym(gpu_image, "Nps5KytyHostDeliverEvent");
  p_publish_pad = (void (*)(int, const KytyGpuPadState *))sym(gpu_image, "Nps5KytyHostPublishPad");
  p_publish_pad_motion = (void (*)(int, const float *))sym(gpu_image, "Nps5KytyHostPublishPadMotion");
  p_start_pad_script = (int (*)(void))sym(gpu_image, "Nps5KytyHostStartPadScript");
  p_request_exit = (void (*)(int))sym(gpu_image, "Nps5KytyHostRequestExit");
  if (!p_add_event || !p_deliver_event)
    KLOG("WARNING: libnps5_gpu has no Nps5KytyHost* exports (AnyPS5 branch nps5-kyty-seam): GPU events will not reach the game");
  if (p_start_pad_script && p_start_pad_script() > 0) g_info.flags |= KYTY_GPU_HOST_SCRIPTED_PAD;

  if (!a->flat) {
    // NPS5_KYTY_EMULATE: 0 report every armed neighbour of a faulting tracker page to the library (the first seam);
    // 1 (default) carry accesses next to an access-watched page out on the alias; 2 never report a neighbour.
    const char *em = getenv("NPS5_KYTY_EMULATE");
    const int flog = getenv("NPS5_KYTY_FAULT_LOG") ? atoi(getenv("NPS5_KYTY_FAULT_LOG")) : 0;
    atomic_store(&g_fault_log_left, flog);
    atomic_store(&g_declined_log_left, flog);
    const Nps5KytyWatchConfig wc = {
        .guest_lo = a->guest_lo,
        .guest_hi = a->guest_hi,
        .bias = (uint64_t)(uintptr_t)a->bias,
        .host_protect = host_mprotect,
        .handle_fault = api_fault,
        .emulate = em ? atoi(em) : 1,
        .alias_of = g_want_alias ? alias_of : NULL,
        .slow_ns = 1000000,
        .on_slow = atomic_load(&g_fault_log_left) > 0 ? on_slow : NULL,
        .on_declined = atomic_load(&g_declined_log_left) > 0 ? on_declined : NULL,
        .progress_verdict = getenv("NPS5_KYTY_PROGRESS_VERDICT") && atoi(getenv("NPS5_KYTY_PROGRESS_VERDICT")) > 0,
        .repair = getenv("NPS5_KYTY_WATCH_REPAIR") ? (atoi(getenv("NPS5_KYTY_WATCH_REPAIR")) & 3) : 0,
        .mapped = watch_mapped,
        .on_stale = on_stale};
    if (nps5_kyty_watch_init(&wc) != 0) fatal("cannot reserve the page watch table");
    if (wc.repair)
        KLOG("watch repair: NPS5_KYTY_WATCH_REPAIR=%d (%s%s%s)", wc.repair,
             (wc.repair & NPS5_KW_REPAIR_FAULT) ? "stale protections repaired at the fault" : "",
             wc.repair == 3 ? ", " : "",
             (wc.repair & NPS5_KW_REPAIR_FORGET) ? "guest protection restored when an armed page is dropped" : "");
  }

  int rc = g_api->init(&g_host);
  if (rc != KYTY_GPU_OK) { fprintf(stderr, "[kyty-seam] FATAL: kyty_gpu init -> %d\n", rc); abort(); }

  trophies_register();

  // Routes. A NID the library lacks is fatal only when the game calls it, except a route added after libraries that
  // lack it shipped (nps5_kyty_route_keeps_anyps5): that thunk keeps calling AnyPS5's function, as it did before the
  // route existed. An opt-in route (nps5_kyty_route_optin) without NPS5_KYTY_OPTIN_ROUTES=1 is not looked up at all: its
  // thunk keeps AnyPS5's function.
  g_entries = calloc(nps5_kyty_route_count ? nps5_kyty_route_count : 1, sizeof *g_entries);
  if (!g_entries) fatal("out of memory");
  unsigned bound = 0, kept = 0, optin_kept = 0;
  const bool host_pointers = g_api->pointer_mode == KYTY_GPU_POINTERS_HOST;
  const bool optin = optin_routes_on();
  for (unsigned i = 0; i < nps5_kyty_route_count; i++) {
    const Nps5KytyRoute *r = &nps5_kyty_routes[i];
    if (!optin && nps5_kyty_route_optin(r->nid)) {
        optin_kept++;
        continue;
    }
    void *entry = g_api->nid_entry ? g_api->nid_entry(r->nid) : NULL;
    if (!entry) entry = dlsym(g_lib, r->nid);
    g_entries[i] = entry;
    if (entry) bound++;
    else if (keep_anyps5(r)) {
        kept++;
        continue;
    } else
        KLOG("kyty_gpu has no entry for %s (%s, %s): a call will stop the process", r->nid, r->name, r->library);
    // Host-pointer mode: the thunk's own marshalling is what the library wants, so it is called directly. Guest
    // mode (default), and every missing entry: through the adapter.
    *r->slot = host_pointers && entry ? entry : r->raw;
  }
  KLOG("NPS5_GPU=kyty: %s, ABI %u.%u, %u of %u exports bound%s, pointers %s, bias 0x%llx, host page %u, alias views %s",
       g_api->build ? g_api->build : "?", g_api->abi_version >> 16, g_api->abi_version & 0xffff, bound,
       nps5_kyty_route_count, kept ? " (others kept on AnyPS5)" : "", host_pointers ? "host" : "guest",
       (unsigned long long)g_info.guest_bias, g_info.host_page_size, g_want_alias ? "on" : "off");
  if (optin_kept)
      KLOG("%u opt-in routes kept on AnyPS5 (NPS5_KYTY_OPTIN_ROUTES=1 binds them)", optin_kept);
  else if (optin)
      KLOG("opt-in routes bound (NPS5_KYTY_OPTIN_ROUTES=1)");

  // Guest memory: the watch owner of the GPU-visible ranges is the library, through the runtime's one resolver chain
  // and one set of host access hooks. AnyPS5's registry and write watch are not installed by the caller.
  if (!a->flat) {
    if (!nps5_diag_add_context_resolver(access_resolve)) fatal("no free fault resolver slot");
    const Nps5HostAccessHooks hooks = {.protect = nps5_kyty_watch_guest_protect, .write_begin = write_begin, .write_end = write_end, .read_prepare = read_prepare};
    nps5_mem_set_host_access_hooks(&hooks);
  }
  g_active = true;
  const Nps5VmHooks h = {.on_map = hook_map, .on_protect = hook_protect, .on_unmap = hook_unmap, .user = NULL, .on_alias = hook_alias};
  if (recomp_vm_hooks_register(&h) < 0) fatal("cannot register the VM hooks");
  atexit(at_exit);
  if (getenv("NPS5_KYTY_STATS") && atoi(getenv("NPS5_KYTY_STATS")) > 1) {
    pthread_t th;
    if (pthread_create(&th, NULL, stats_thread, (void *)(uintptr_t)atoi(getenv("NPS5_KYTY_STATS"))) == 0) pthread_detach(th);
  }

  if (g_want_alias && getenv("NPS5_KYTY_ALIAS_TRIM_MS") && atoi(getenv("NPS5_KYTY_ALIAS_TRIM_MS")) > 0) {
    pthread_t th;
    g_trim_on = true;
    if (pthread_create(&th, NULL, trim_thread, (void *)(uintptr_t)atoi(getenv("NPS5_KYTY_ALIAS_TRIM_MS"))) == 0) pthread_detach(th);
    KLOG("alias trim every %d ms (NPS5_KYTY_ALIAS_TRIM_MS): the alias views are not left counted twice in the footprint", atoi(getenv("NPS5_KYTY_ALIAS_TRIM_MS")));
  }
  if (!a->flat && a->mode == NPS5_ADDR_BASE && !getenv("NPS5_KYTY_NO_DRIVER_DMEM")) {
    // Reported to the library by hook_map (flags_for adds DIRECT for this name).
    const uint64_t lo = a->guest_org + KYTY_DRIVER_DMEM;
    if (recomp_vm_alloc_fixed(ctx, lo, KYTY_DRIVER_DMEM_BYTES, 3, 0, KYTY_DRIVER_DMEM_NAME) == lo)
      KLOG("driver memory: guest 0x%llx +0x%x mapped and registered by the host", (unsigned long long)lo, KYTY_DRIVER_DMEM_BYTES);
    else
      KLOG("driver memory: cannot map guest 0x%llx (the library maps it itself)", (unsigned long long)lo);
  }
  if (!getenv("NPS5_KYTY_LAZY_START") && g_api->start_graphics) {
    rc = g_api->start_graphics();
    if (rc != KYTY_GPU_OK) { fprintf(stderr, "[kyty-seam] FATAL: kyty_gpu start_graphics -> %d\n", rc); abort(); }
  }
  return true;
}

// Once, on the launch thread (the guest thread, never the process's main thread, which runs the window loop), after the image,
// static TLS and preloaded modules are up and before the guest entry: lets a 1.8 library read the UE5 shader library through
// extract_ue5_shader_groups. May block for the whole launch phase. A 1.7 library (no guest_ready) is left alone.
void nps5_kyty_guest_ready(GuestContext *ctx) {
    static int called;
    if (!g_active || !g_api || called) return;
    called = 1;
    if (g_trophy_host_set) pthread_once(&g_trophy_once, trophy_configure_once);
    if (g_api->struct_size < sizeof(KytyGpuApi) || !g_api->guest_ready || !g_host.extract_ue5_shader_groups) return;
    nps5_ue5_set_process(ctx);
    const int rc = g_api->guest_ready();
    KLOG("guest_ready -> %d", rc);
}

// Pad vibration audio to the Kyty library's DualSense haptics (USB 4-channel device / Bluetooth HID audio). lr: stereo
// float frames. Returns the microseconds queued, 0 when the library is not loaded or no DualSense took it. Called from
// the haptics pump thread (never the audio thread).
uint64_t nps5_kyty_queue_pad_audio(uint32_t freq, const float *lr, uint32_t frames) {
  typedef uint64_t (*Fn)(uint32_t, int, const void *, uint32_t, uint32_t, int, float);
  static Fn fn;
  static int tried;
  if (!g_lib) return 0;
  if (!tried) { fn = (Fn)dlsym(g_lib, "KytyGpuQueuePadAudio"); tried = 1; }
  return fn ? fn(freq, 0, lr, frames, 2, 1, 1.0f) : 0;
}

#else
#include <stdint.h>
uint64_t nps5_kyty_queue_pad_audio(uint32_t freq, const float *lr, uint32_t frames) { (void)freq; (void)lr; (void)frames; return 0; }
void nps5_kyty_guest_ready(GuestContext *ctx) { (void)ctx; }
#endif // NPS5_HAVE_ANYPS5_AGC
