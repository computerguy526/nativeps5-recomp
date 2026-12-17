// SPDX-License-Identifier: GPL-2.0-or-later
//
// AnyPS5 integration glue (docs/m2/anyps5-integration.md).
//
// 1. Allocation registration. The AGC driver keeps a registry of GPU-visible guest ranges
//    (AgcGuestMemory.h, keyed by GUEST address). The VM layer (nps5_vm.c) notifies observers
//    (Nps5VmHooks): on_map after the pages exist, on_protect before the host mprotect, on_unmap BEFORE the
//    pages are released, so AgcGuestAllocationUnregister can wait for GPU work that still leases the range.
//    This file mirrors the registered ranges so partial unmaps/protects and PROT_NONE <-> accessible
//    transitions map onto the driver's register/unregister/protect calls.
// 2. Driver memory. The driver maps its own 2 MiB page at guest 0xE_E000_0000 with MAP_FIXED inside
//    our reservation; that guest range is claimed in the extent list first so no guest mapping lands on it.

#include "nps5_anyps5_config.h"

#if NPS5_HAVE_ANYPS5_AGC

#include <dlfcn.h>
#include <pthread.h>
#include <math.h>
#include "nps5_framerate_logic.h"
#include "nps5_cheatturbo_logic.h"
#include "nps5_patches.h"
#include <stdatomic.h>
#include <time.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "nps5_diag.h"
#include "nps5_hostcall.h"
#include "nps5_perf.h"
#include "nps5_thunk.h"
#include "nps5_mem.h"
#include "recomp_runtime.h"
#include "ps4_vfs.h"
#include "ps4_kernel_sys.h"
#include "ps4_sfo.h"
#include "nps5_kyty.h"

#define AGC_GUEST_READ 1u
#define AGC_GUEST_WRITE 2u
#define AGC_GUEST_GPU 4u
#define AGC_GUEST_WATCH 8u // AnyPS5 nps5-coherence: put the range under the driver's page write watch
int AgcGuestAllocationRegister(uint64_t guest, uint64_t bytes, uint32_t flags);
int AgcGuestAllocationUnregister(uint64_t guest, uint64_t bytes);
int AgcGuestAllocationProtect(uint64_t guest, uint64_t bytes, uint32_t flags);
const char *AgcGuestAllocationLastError(void);
// libSceAgcDriver: microseconds spent in draw-time pipeline creation and Vulkan device creation (AnyPS5 nps5-gpufu).
uint64_t AgcDriverStallMicros(void);
// libc.prx (AnyPS5): the write watch's own fault entry, the one its libkernel exception delivery calls: records a write to a
// watched page and unprotects it. Returns true when the fault was the watch's.
bool GuestWriteWatchHandleFault_nid_postfix(uintptr_t address);

// ---- Write watch (docs/m3/writewatch.md; AnyPS5 docs/nps5-coherence.md) -------------------------------------------------
// With the watch the driver knows which guest pages the CPU wrote since it last looked (it write-protects them and takes
// the first store as a fault) and can leave GPU results on the GPU until the CPU reads the pages (it makes them
// inaccessible and takes the first access as a fault). Without it every texture and buffer the driver reuses is compared
// byte by byte with a copy. The entry points are newer than the rest of the interface and are looked up by name, so a
// runtime built from this file still runs on AnyPS5 libraries without them (then nothing is watched, as before).
static int (*p_watch_available)(void);                                   // AgcGuestWriteWatchAvailable
static int (*p_allocation_watch)(uint64_t guest, uint64_t bytes, int w); // AgcGuestAllocationWatch
static bool (*p_handle_access)(uintptr_t host, int is_write);            // GuestWriteWatchHandleAccess_nid_postfix
static int (*p_watch_protect)(void *host, size_t bytes, int prot);       // GuestWriteWatchProtect_nid_postfix
static bool (*p_begin_host_write)(void *host, size_t bytes);             // GuestArenaBeginHostWrite_nid_postfix
static void (*p_end_host_write)(void *host, size_t bytes);               // GuestArenaEndHostWrite_nid_postfix
static void (*p_prepare_host_read)(const void *host, size_t bytes);      // GuestArenaPrepareHostRead_nid_no_patch
static bool g_watch; // ranges are registered with AGC_GUEST_WATCH

// libkernel.prx (AnyPS5): Aps5RunOnMainThread runs a function on the calling thread unless told that the host serves the
// main queue. The runtime's main thread does (ps4_host_run_main_loop: CFRunLoopRun), the guest runs on another thread,
// and SDL's video subsystem and windows must live on the main thread.
void Aps5HostServesMainQueue_nid_no_patch(void);
// libc.prx: guest path prefix -> host directory.
void AddPathAlias_nid_no_patch(const char *guest_prefix, const char *host_path);

#define NPS5_AGC_DRIVER_PAGE 0xEE0000000ULL // MacOsDriverMemoryBase (Driver/DriverMemory.hpp)
#define NPS5_AGC_DRIVER_PAGE_BYTES (2u << 20)
#define NPS5_AGC_USER_ZONE 0x200000000ULL

// Mirror of what is registered with the driver: sorted, disjoint [lo, hi) ranges with their flags. Only touched
// from the VM hooks (serialised: on_map/on_protect by vm_mutex, on_unmap by the busy extents plus g_mu).
typedef struct {
  uint64_t lo, hi;
  uint32_t flags;
} Range;

static pthread_mutex_t g_mu = PTHREAD_MUTEX_INITIALIZER;
static Range *g_reg;
static size_t g_nreg, g_capreg;
// Guest ranges whose pages are also mapped at another guest address (direct memory mapped twice): never watched. Sorted
// by nothing, may overlap; trimmed when the range is unmapped. Under g_mu.
static Range *g_alias;
static size_t g_nalias, g_capalias;

static bool aliased(uint64_t lo, uint64_t hi) {
  for (size_t i = 0; i < g_nalias; i++)
    if (g_alias[i].lo < hi && lo < g_alias[i].hi) return true;
  return false;
}
static void alias_add(uint64_t lo, uint64_t hi) {
  if (g_nalias == g_capalias) {
    size_t c = g_capalias ? g_capalias * 2 : 16;
    Range *n = realloc(g_alias, c * sizeof *n);
    if (!n) return;
    g_alias = n;
    g_capalias = c;
  }
  g_alias[g_nalias++] = (Range){lo, hi, 0};
}
// Drops [lo, hi) from the alias list (the range is unmapped; what replaces it starts unaliased).
static void alias_cut(uint64_t lo, uint64_t hi) {
  for (size_t i = 0; i < g_nalias;) {
    Range r = g_alias[i];
    if (r.hi <= lo || r.lo >= hi) { i++; continue; }
    g_alias[i] = g_alias[--g_nalias];
    if (r.lo < lo) alias_add(r.lo, lo);
    if (hi < r.hi) alias_add(hi, r.hi);
  }
}
static int g_hook_id = -1;
static int g_trace = -1;

static int trace_on(void) {
  if (g_trace < 0) {
    const char *t = getenv("NPS5_ANYPS5_TRACE"); // 1: calls with results; 2: also at entry
    g_trace = t ? (atoi(t) > 1 ? 2 : atoi(t) > 0) : 0; // "0" is off
  }
  return g_trace;
}

// Which mappings the GPU may see: committed mappings of the application area (direct and flexible
// memory, mmap). Stacks, the image/system zone and the driver's own page are not. Returns the driver flags, or 0
// when the range is not registered (also for protection NONE: nothing for the GPU to read).
static uint32_t flags_for(uint64_t g, uint64_t size, int prot, int kind, const char *name) {
  if (prot == 0) return 0;
  switch (kind) {
  case NPS5_EXT_MAPPED:
  case NPS5_EXT_FLEXIBLE:
  case NPS5_EXT_DIRECT: break;
  default: return 0;
  }
  if (g < NPS5_AGC_USER_ZONE) return 0;
  if (g < NPS5_AGC_DRIVER_PAGE + NPS5_AGC_DRIVER_PAGE_BYTES && g + size > NPS5_AGC_DRIVER_PAGE) return 0;
  if (name && strncmp(name, "agc_", 4) == 0) return 0;
  uint32_t f = ((prot & 3) ? AGC_GUEST_READ : 0) | ((prot & 2) ? AGC_GUEST_WRITE : 0);
  if ((prot & 0x30) || kind != NPS5_EXT_MAPPED) f |= AGC_GUEST_GPU;
  if ((f & AGC_GUEST_WRITE) && !(f & AGC_GUEST_READ)) f |= AGC_GUEST_READ;
  return f ? f : AGC_GUEST_READ;
}

static int reg_insert(size_t at, uint64_t lo, uint64_t hi, uint32_t flags) {
  if (g_nreg == g_capreg) {
    size_t c = g_capreg ? g_capreg * 2 : 64;
    Range *n = realloc(g_reg, c * sizeof *n);
    if (!n) return -1;
    g_reg = n;
    g_capreg = c;
  }
  memmove(g_reg + at + 1, g_reg + at, (g_nreg - at) * sizeof *g_reg);
  g_reg[at] = (Range){lo, hi, flags};
  g_nreg++;
  return 0;
}

static void register_range(uint64_t lo, uint64_t hi, uint32_t flags) {
  // Watched: what the GPU may see, unless the same pages are mapped at a second address. The mirror keeps the plain flags.
  const uint32_t watch = g_watch && (flags & AGC_GUEST_GPU) && !aliased(lo, hi) ? AGC_GUEST_WATCH : 0;
  if (AgcGuestAllocationRegister(lo, hi - lo, flags | watch) != 0) {
    fprintf(stderr, "[anyps5] AgcGuestAllocationRegister(0x%llx, 0x%llx) failed: %s\n", (unsigned long long)lo, (unsigned long long)(hi - lo),
            AgcGuestAllocationLastError());
    return;
  }
  size_t at = 0;
  while (at < g_nreg && g_reg[at].lo < lo) at++;
  if (reg_insert(at, lo, hi, flags) != 0) AgcGuestAllocationUnregister(lo, 0);
  if (trace_on()) fprintf(stderr, "[anyps5] register 0x%llx +0x%llx flags %u\n", (unsigned long long)lo, (unsigned long long)(hi - lo), flags);
}

// Removes [lo, hi) from the registry and the mirror (splitting entries that stick out on either side).
static void unregister_span(uint64_t lo, uint64_t hi) {
  for (size_t i = 0; i < g_nreg;) {
    Range r = g_reg[i];
    if (r.hi <= lo || r.lo >= hi) { i++; continue; }
    const uint64_t a = r.lo > lo ? r.lo : lo, b = r.hi < hi ? r.hi : hi;
    AgcGuestAllocationUnregister(a, a == r.lo && b == r.hi ? 0 : b - a);
    if (trace_on()) fprintf(stderr, "[anyps5] unregister 0x%llx +0x%llx\n", (unsigned long long)a, (unsigned long long)(b - a));
    memmove(g_reg + i, g_reg + i + 1, (g_nreg - i - 1) * sizeof *g_reg);
    g_nreg--;
    if (r.lo < a && reg_insert(i++, r.lo, a, r.flags) != 0) continue;
    if (b < r.hi && reg_insert(i++, b, r.hi, r.flags) != 0) continue;
  }
}

static void hook_map(void *user, uint64_t addr, uint64_t size, int prot, int kind, const char *name) {
  (void)user;
  const uint32_t f = flags_for(addr, size, prot, kind, name);
  pthread_mutex_lock(&g_mu);
  for (size_t i = 0; i < g_nreg; i++) // a replayed range already registered
    if (g_reg[i].lo == addr && g_reg[i].hi == addr + size && g_reg[i].flags == f) { pthread_mutex_unlock(&g_mu); return; }
  unregister_span(addr, addr + size);
  if (f) register_range(addr, addr + size, f);
  pthread_mutex_unlock(&g_mu);
}

static void hook_unmap(void *user, uint64_t addr, uint64_t size) {
  (void)user;
  pthread_mutex_lock(&g_mu);
  unregister_span(addr, addr + size);
  alias_cut(addr, addr + size);
  pthread_mutex_unlock(&g_mu);
}

// Two guest ranges share their pages: neither can be watched (a store through one does not fault on the other). `a` is the
// new mapping (reported before its on_map), `b` an older one that may be registered and watched.
static void hook_alias(void *user, uint64_t a, uint64_t b, uint64_t size) {
  (void)user;
  if (!g_watch) return;
  pthread_mutex_lock(&g_mu);
  alias_add(a, a + size);
  alias_add(b, b + size);
  const uint64_t r[2] = {a, b};
  for (int k = 0; k < 2; k++)
    for (size_t i = 0; i < g_nreg; i++) { // the registered parts only
      const uint64_t lo = g_reg[i].lo > r[k] ? g_reg[i].lo : r[k], hi = g_reg[i].hi < r[k] + size ? g_reg[i].hi : r[k] + size;
      if (lo >= hi) continue;
      if (p_allocation_watch(lo, hi - lo, 0) != 0)
        fprintf(stderr, "[anyps5] AgcGuestAllocationWatch(0x%llx, 0x%llx, 0) failed: %s\n", (unsigned long long)lo, (unsigned long long)(hi - lo), AgcGuestAllocationLastError());
      if (trace_on()) fprintf(stderr, "[anyps5] unwatch 0x%llx +0x%llx (aliased)\n", (unsigned long long)lo, (unsigned long long)(hi - lo));
    }
  pthread_mutex_unlock(&g_mu);
}

// Sets the flags of [a, b), which lies inside one mirror entry (splitting it).
static void set_flags(uint64_t a, uint64_t b, uint32_t f) {
  for (size_t i = 0; i < g_nreg; i++) {
    const Range r = g_reg[i];
    if (r.lo > a || r.hi < b) continue;
    memmove(g_reg + i, g_reg + i + 1, (g_nreg - i - 1) * sizeof *g_reg);
    g_nreg--;
    if (r.lo < a) reg_insert(i++, r.lo, a, r.flags);
    reg_insert(i++, a, b, f);
    if (b < r.hi) reg_insert(i, b, r.hi, r.flags);
    return;
  }
}

static void hook_protect(void *user, uint64_t addr, uint64_t size, int prot, int kind, const char *name) {
  (void)user;
  const uint32_t f = flags_for(addr, size, prot, kind, name);
  const uint64_t hi = addr + size;
  pthread_mutex_lock(&g_mu);
  if (!f) { // no longer visible to the GPU
    unregister_span(addr, hi);
    pthread_mutex_unlock(&g_mu);
    return;
  }
  // Tracked parts change flags; untracked parts (the range was PROT_NONE) are registered now.
  Range *parts = NULL;
  size_t np = 0;
  for (size_t i = 0; i < g_nreg; i++)
    if (g_reg[i].hi > addr && g_reg[i].lo < hi) np++;
  if (np && !(parts = malloc(np * sizeof *parts))) { pthread_mutex_unlock(&g_mu); return; }
  np = 0;
  for (size_t i = 0; i < g_nreg; i++)
    if (g_reg[i].hi > addr && g_reg[i].lo < hi)
      parts[np++] = (Range){g_reg[i].lo > addr ? g_reg[i].lo : addr, g_reg[i].hi < hi ? g_reg[i].hi : hi, g_reg[i].flags};
  uint64_t cur = addr;
  for (size_t i = 0; i < np; i++) {
    if (parts[i].lo > cur) register_range(cur, parts[i].lo, f);
    if (parts[i].flags != f) {
      if (AgcGuestAllocationProtect(parts[i].lo, parts[i].hi - parts[i].lo, f) == 0) {
        set_flags(parts[i].lo, parts[i].hi, f);
        if (trace_on()) fprintf(stderr, "[anyps5] protect 0x%llx +0x%llx flags %u\n", (unsigned long long)parts[i].lo, (unsigned long long)(parts[i].hi - parts[i].lo), f);
      } else
        fprintf(stderr, "[anyps5] AgcGuestAllocationProtect(0x%llx, 0x%llx) failed: %s\n", (unsigned long long)parts[i].lo,
                (unsigned long long)(parts[i].hi - parts[i].lo), AgcGuestAllocationLastError());
    }
    cur = parts[i].hi;
  }
  if (cur < hi) register_range(cur, hi, f);
  free(parts);
  pthread_mutex_unlock(&g_mu);
}

// Installs the VM hooks (core/nps5_vm.c): everything mapped now is registered by the replay, later maps, protection
// changes and unmaps follow. The unmap hook runs before the host pages are released.
// The driver's write watch (libc.prx GuestWriteWatch) write-protects the guest pages it watches and resolves the first
// write in a SIGSEGV/SIGBUS handler. nps5_diag's crash handler is installed above it, so it must offer such faults to the
// watch before it reports a crash (nps5_diag_add_fault_resolver); the watch's own sigaction handler stays as the fallback.
static bool write_watch_resolve(uint64_t host_addr) { return GuestWriteWatchHandleFault_nid_postfix((uintptr_t)host_addr); }
// The same with read traps (pages the driver made inaccessible until their GPU results are stored).
static bool watch_access_resolve(uint64_t host_addr, int is_write) { return p_handle_access((uintptr_t)host_addr, is_write); }
static void watch_write_begin(void *host, size_t len) { (void)p_begin_host_write(host, len); }
static void watch_write_end(void *host, size_t len) { p_end_host_write(host, len); }
static void watch_read_prepare(const void *host, size_t len) { p_prepare_host_read(host, len); }

// Decides whether guest memory is watched and wires the runtime side of it; before the VM hooks register anything.
// NPS5_AGC_WRITE_WATCH=0 turns it off (the driver reads the same variable).
static void nps5_anyps5_setup_watch(void) {
  const char *e = getenv("NPS5_AGC_WRITE_WATCH");
  if (e && strcmp(e, "0") == 0) return;
  p_watch_available = (int (*)(void))dlsym(RTLD_DEFAULT, "AgcGuestWriteWatchAvailable");
  p_allocation_watch = (int (*)(uint64_t, uint64_t, int))dlsym(RTLD_DEFAULT, "AgcGuestAllocationWatch");
  p_handle_access = (bool (*)(uintptr_t, int))dlsym(RTLD_DEFAULT, "GuestWriteWatchHandleAccess_nid_postfix");
  p_watch_protect = (int (*)(void *, size_t, int))dlsym(RTLD_DEFAULT, "GuestWriteWatchProtect_nid_postfix");
  p_begin_host_write = (bool (*)(void *, size_t))dlsym(RTLD_DEFAULT, "GuestArenaBeginHostWrite_nid_postfix");
  p_end_host_write = (void (*)(void *, size_t))dlsym(RTLD_DEFAULT, "GuestArenaEndHostWrite_nid_postfix");
  p_prepare_host_read = (void (*)(const void *, size_t))dlsym(RTLD_DEFAULT, "GuestArenaPrepareHostRead_nid_no_patch");
  if (!p_watch_available || !p_allocation_watch || !p_handle_access || !p_watch_protect || !p_begin_host_write || !p_end_host_write ||
      !p_prepare_host_read) {
    if (trace_on()) fprintf(stderr, "[anyps5] write watch: not offered by these AnyPS5 libraries; guest memory is compared\n");
    return;
  }
  if (!p_watch_available()) return;
  if (g_nps5_arena.flat) return; // the test arena has no host protections to track
  if (!nps5_diag_add_access_resolver(watch_access_resolve)) {
    fprintf(stderr, "[ps4-recomp] WARNING: no free fault resolver slot; the AGC write watch stays off\n");
    return;
  }
  const Nps5HostAccessHooks hooks = {.protect = p_watch_protect, .write_begin = watch_write_begin, .write_end = watch_write_end,
                                     .read_prepare = watch_read_prepare};
  nps5_mem_set_host_access_hooks(&hooks);
  g_watch = true;
  if (trace_on()) fprintf(stderr, "[anyps5] write watch: on for GPU-visible guest memory\n");
}

// AnyPS5 stamps the title's VideoOut flip/vblank status (processTimeCounter, processTime, tsc) and AMPR timestamps with the
// process-time and TSC exports of its libkernel. Those must be the clocks the title itself reads (docs/m3/clock.md: 2.13 GHz
// ticks, GPU-stall credit excluded), not AnyPS5's own 1 GHz cntvct clock: UE's frame pacer derives its sleep from a vblank
// stamp and its own clock reads, and two clocks at different rates made it sleep for hundreds of ms (docs/m3/stall.md).
typedef struct {
  uint64_t (*process_time)(void);
  uint64_t (*process_time_counter)(void);
  uint64_t (*counter_frequency)(void);
  uint64_t (*read_tsc)(void);
  uint64_t (*tsc_frequency)(void);
} Nps5AnyPS5GuestClock;
static const Nps5AnyPS5GuestClock g_anyps5_guest_clock = {sceKernelGetProcessTime, sceKernelGetProcessTimeCounter, sceKernelGetProcessTimeCounterFrequency,
                                                           sceKernelReadTsc, sceKernelGetTscFrequency};

static void nps5_anyps5_install_guest_clock(void) {
  if (getenv("NPS5_ANYPS5_OWN_CLOCK")) return; // A/B switch: AnyPS5 keeps stamping with its own clock
  void *k = dlopen("@rpath/libkernel.prx", RTLD_NOW | RTLD_NOLOAD);
  void (*set)(const Nps5AnyPS5GuestClock *) = k ? (void (*)(const Nps5AnyPS5GuestClock *))dlsym(k, "KernelSetGuestClock_nid_postfix") : NULL;
  if (!set) {
    fprintf(stderr, "[anyps5] WARNING: AnyPS5 libkernel has no KernelSetGuestClock; flip/vblank stamps use its own clock\n");
    return;
  }
  set(&g_anyps5_guest_clock);
}

static void nps5_anyps5_install_hooks(void) {
  Nps5VmHooks h = {.on_map = hook_map, .on_protect = hook_protect, .on_unmap = hook_unmap, .user = NULL, .on_alias = hook_alias};
  g_hook_id = recomp_vm_hooks_register(&h);
  if (g_hook_id < 0) fprintf(stderr, "[ps4-recomp] WARNING: cannot register the AGC allocation hooks\n");
}

// Cheat turbo (opt-in, off by default; see nps5_cheatturbo_logic.h): while the cheat_jump patch is on, a held Cross
// pulses. Applied to the pad state the guest is about to see (first entry of scePadReadState / scePadRead; real and
// virtual pads alike).
static int g_ct_idx = -1; // patch index of cheat_jump; -1 = title has none
static Nps5CheatTurbo g_ct;
static pthread_once_t g_ct_once = PTHREAD_ONCE_INIT;
static void cheat_turbo_init(void) {
    for (int i = 0, n = nps5_patches_count(); i < n; i++) {
        const Nps5PatchDesc *d = nps5_patches_desc(i);
        if (d && d->key && !strcmp(d->key, "cheat_jump")) g_ct_idx = i;
    }
    nps5_ct_defaults(&g_ct, nps5_ct_env_period_ms());
    if (g_ct_idx >= 0)
        fprintf(stderr,
                "[cheats] jump turbo armed (patch cheat_jump #%d, period %llu ms; active while the cheat is on)\n",
                g_ct_idx, (unsigned long long)(g_ct.period_us / 1000));
}
static void cheat_turbo_pad(void *data, const char *fn) {
    // pthread_once: every pad thread sees the index and the turbo state only once both are set up
    static pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER;
    static unsigned pulses; // releases inserted (log: the first one and every 25th)
    (void)fn;
    pthread_once(&g_ct_once, cheat_turbo_init);
    const int idx = g_ct_idx;
    Nps5CheatTurbo *const ct = &g_ct;
    if (idx < 0 || !data) return;
    const int on = nps5_patches_get(idx) != 0;
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    uint32_t b;
    memcpy(&b, data, 4);
    pthread_mutex_lock(&mu);
    const uint32_t nb = nps5_ct_step(ct, b, on, (uint64_t)ts.tv_sec * 1000000u + (uint64_t)ts.tv_nsec / 1000u + 1);
    const int pulse = nb != b && ct->released == 0;
    ct->released = nb != b;
    pthread_mutex_unlock(&mu);
    if (nb != b) memcpy(data, &nb, 4);
    if (pulse && (pulses++ % 25) == 0) fprintf(stderr, "[cheats] jump turbo: Cross held, pulse %u\n", pulses);
}

// NPS5_PAD_TRACE=<n> (diagnosis): the first n pad / user-service calls and then every 300th pad read: name, handle,
// result, and for a read the buttons / sticks / analog triggers the guest gets. Off by default.
static void pad_trace(GuestContext *ctx, const char *name) {
    static int lim = -2;
    static _Atomic uint64_t seen, reads;
    if (lim == -2) {
        const char *e = getenv("NPS5_PAD_TRACE");
        lim = e && *e ? atoi(e) : 0;
    }
    if (lim <= 0 || name[0] != 's' || (strncmp(name, "scePad", 6) != 0 && strncmp(name, "sceUserService", 14) != 0))
        return;
    const int is_read = !strcmp(name, "scePadReadState") || !strcmp(name, "scePadRead_nid_postfix") ||
                        !strcmp(name, "scePadReadStateExt");
    const uint64_t k = atomic_fetch_add(&seen, 1);
    const uint64_t r = is_read ? atomic_fetch_add(&reads, 1) : 0;
    if (k >= (uint64_t)lim && !(is_read && r % 300 == 0)) return;
    if (is_read && (int32_t)ctx->rax >= 0 && ctx->rsi) {
        const uint8_t *d = (const uint8_t *)NPS5_G2H(ctx, ctx->rsi);
        uint32_t b;
        memcpy(&b, d, 4);
        fprintf(stderr,
                "[padtrace] #%llu read %llu %s(handle 0x%x) -> %d: buttons 0x%x sticks %u,%u %u,%u l2 %u r2 %u "
                "(process time %llu us)\n",
                (unsigned long long)k, (unsigned long long)r, name, (unsigned)ctx->rdi, (int)(int32_t)ctx->rax, b, d[4],
                d[5], d[6], d[7], d[8], d[9], (unsigned long long)sceKernelGetProcessTime());
    } else {
        fprintf(stderr, "[padtrace] #%llu %s(0x%llx, 0x%llx, 0x%llx) -> 0x%x\n", (unsigned long long)k, name,
                (unsigned long long)ctx->rdi, (unsigned long long)ctx->rsi, (unsigned long long)ctx->rdx,
                (unsigned)(int32_t)ctx->rax);
    }
}

// NPS5_PAD_LAT=1 (input-latency instrument, off by default): a line per guest pad read whose state changed (nps5_padlat.h).
#include "nps5_padlat.h"
static void pad_lat(GuestContext *ctx, const char *name) {
    static int st = 0; // 0 = not read, 1 = on, -1 = off
    static Nps5PadLat pl;
    static _Atomic int lock;
    if (st < 0) return;
    if (name[0] != 's' || strncmp(name, "scePadRead", 10) != 0) return;
    if (!(!strcmp(name, "scePadReadState") || !strcmp(name, "scePadRead_nid_postfix") ||
          !strcmp(name, "scePadReadStateExt")))
        return;
    if ((int32_t)ctx->rax < 0 || !ctx->rsi || (name[10] == '_' && (int32_t)ctx->rax == 0))
        return; // scePadRead: rax = states written
    while (atomic_exchange_explicit(&lock, 1, memory_order_acquire)) {
    }
    if (st == 0) {
        nps5_padlat_init(&pl, getenv("NPS5_PAD_LAT"));
        st = pl.on ? 1 : -1;
        if (st > 0)
            fprintf(stderr,
                    "[padlat] on: a line per pad read whose state changed (sticks beyond +-2), at most %d lines\n",
                    NPS5_PADLAT_MAX_LINES);
    }
    if (st > 0) {
        const Nps5PadState s = nps5_padlat_decode((const uint8_t *)NPS5_G2H(ctx, ctx->rsi));
        // mach_us = mach_absolute_time in us (CLOCK_UPTIME_RAW, the clock of CACurrentMediaTime and of Kyty's [psmlat] lines)
        const uint64_t now = clock_gettime_nsec_np(CLOCK_UPTIME_RAW) / 1000;
        uint64_t reads = 0, last = 0;
        uint32_t n = 0;
        if (nps5_padlat_read(&pl, (int32_t)ctx->rdi, &s, now, &reads, &last, &n))
            fprintf(stderr,
                    "[padlat] change #%u mach_us=%llu buttons 0x%x sticks %u,%u %u,%u l2 %u r2 %u (reads since last "
                    "%llu, last read mach_us=%llu) process_us=%llu\n",
                    n, (unsigned long long)now, s.buttons, s.lx, s.ly, s.rx, s.ry, s.l2, s.r2,
                    (unsigned long long)reads, (unsigned long long)last, (unsigned long long)sceKernelGetProcessTime());
    }
    atomic_store_explicit(&lock, 0, memory_order_release);
}

void nps5_anyps5_leave(GuestContext *ctx, const char *name) {
  nps5_hostcall_leave(ctx);
  pad_trace(ctx, name);
  pad_lat(ctx, name);
  if (name[0] == 's' && !strncmp(name, "scePad", 6) &&
      (!strcmp(name, "scePadReadState") || !strcmp(name, "scePadRead_nid_postfix")) && (int32_t)ctx->rax >= 0)
      cheat_turbo_pad((void *)NPS5_G2H(ctx, ctx->rsi), name);
  if (trace_on()) { // the clock credit grows while shaders compile: log every further 250 ms of it
    static uint64_t shown;
    const uint64_t c = AgcDriverStallMicros();
    if (c >= shown + 250000) {
      shown = c;
      fprintf(stderr, "[anyps5] host GPU setup time excluded from the guest clock so far: %.0f ms (process time %llu us)\n", c / 1000.0,
              (unsigned long long)sceKernelGetProcessTime());
    }
  }
  if (trace_on()) fprintf(stderr, "[anyps5] %s(0x%llx, 0x%llx, 0x%llx, 0x%llx) -> 0x%llx\n", name, (unsigned long long)ctx->rdi, (unsigned long long)ctx->rsi,
                          (unsigned long long)ctx->rdx, (unsigned long long)ctx->rcx, (unsigned long long)ctx->rax);
}

// Real-time game speed (opt-in, per title). Astro Bot advances a fixed 1/60 s per frame from one global block
// {f64 rate (60.0), f32 1/rate, pad, u64 period in us (16666)}; below 60 fps the game runs in slow motion. With
// NPS5_FRAMERATE_BLOCK=<guest addr hex> (profile game.tsv key framerate_block; Astro's is 93d4040 of 01.007; the old
// NPS5_ASTRO_REALTIME=1 is a deprecated alias of it, see nps5_framerate_cfg.h), every
// AGC flip packet (one per game frame) measures the wall-clock frame time, smooths it, and rewrites the three fields
// consistently, so game time follows real time. The block layout is verified before use; if the expected values are not
// there the feature switches itself off with a log line. Clamp 20..60 fps. NPS5_FRAMERATE_MIN / _MAX override the clamp.
// Not covered: cloth (ClothSimulation dt) keeps seeing the real dt.
static struct {
  int state; // 0 = not read yet, 1 = active, -1 = off
  uint64_t addr, last_ns, last_log_ns;
  double ema, cur, lo, hi;
  uint32_t frames, tries, rewrites, log_frames;
  Nps5Fr l;
  int no_freeze_av, no_freeze_load, last_frozen;
  unsigned long long video_max_ms; // NPS5_FRAMERATE_VIDEO_MAX_MS (VIDEO=scene)
  Nps5FrLoad load;
  // per-level floor (NPS5_FRAMERATE_MIN_LEVELS) and live override (NPS5_FRAMERATE_FILE); base_* = the configured clamp
  const char *levels, *file, *scene;
  double base_lo, base_hi, file_lo, file_hi;
  uint64_t last_file_ns;
  double hk_fps; // NPS5_FRAMERATE_HOTKEY floor, 0 = hotkey off
  int hk_applied; // hotkey state the clamp was last computed for
} g_fr;
// Hotkey state (0 configured / 1 floor / 2 off), written by the window thread, read by the flip thread.
static _Atomic int g_fr_hk;
// Snapshot replay has no GuestContext. The first flip after resume owns the
// restored block and must discard old samples even if the rate is unchanged.
static _Atomic int g_fr_restore_pending;

// Freeze sources (see nps5_framerate_logic.h). Weak refs: the video shim and the VFS counters live in other modules.
extern int nps5_avplayer_playing_count(void) __attribute__((weak_import));
extern int nps5_avplayer_freezing_count(unsigned long long max_ms) __attribute__((weak_import));
extern _Atomic int nps5_vfs_phase __attribute__((weak_import));
extern _Atomic unsigned long long nps5_vfs_bytes_read __attribute__((weak_import));
extern const char *nps5_vfs_current_scene(void) __attribute__((weak_import)); // kernel/vfs/ps4_vfs.c
// Loading = a new levels/<name> phase appeared in the last 5 s, or the VFS read more than 6 MB within a second (+2 s);
// the VFS part is capped per run of busy seconds (NPS5_FRAMERATE_LOAD_MAX_MS, default 8000, 0 = no cap), after that it
// counts as streaming until 5 quiet seconds (nps5_fr_load_step). Returns 0, or 1 video, 2 phase, 3 VFS volume.
static int nps5_framerate_frozen(uint64_t now) {
    if (!g_fr.no_freeze_av) {
        if (g_fr.l.video_scene &&
            nps5_avplayer_freezing_count) { // VIDEO=scene: looped / over-long videos do not freeze
            if (nps5_avplayer_freezing_count(g_fr.video_max_ms) > 0) return 1;
        } else if (nps5_avplayer_playing_count && nps5_avplayer_playing_count() > 0)
            return 1;
    }
  if (g_fr.no_freeze_load) return 0;
  if (&nps5_vfs_bytes_read && &nps5_vfs_phase) {
      const int r = nps5_fr_load_step(&g_fr.load, now, atomic_load_explicit(&nps5_vfs_phase, memory_order_relaxed),
                                      atomic_load_explicit(&nps5_vfs_bytes_read, memory_order_relaxed));
      return r ? r + 1 : 0;
  }
  return 0;
}

#include "nps5_framerate_cfg.h"
static void nps5_framerate_init(void) {
  int alias = 0;
  g_fr.addr = nps5_framerate_cfg(getenv("NPS5_FRAMERATE_BLOCK"), getenv("NPS5_ASTRO_REALTIME"), &alias);
  if (alias) fprintf(stderr, "[framerate] NPS5_ASTRO_REALTIME is deprecated: use NPS5_FRAMERATE_BLOCK=<guest addr hex> (profile key framerate_block); using 0x%llx\n", (unsigned long long)g_fr.addr);
  g_fr.state = g_fr.addr ? 1 : -1;
  if (!nps5_framerate_clamp(getenv("NPS5_FRAMERATE_MIN"), getenv("NPS5_FRAMERATE_MAX"), &g_fr.lo, &g_fr.hi))
    fprintf(stderr, "[framerate] NPS5_FRAMERATE_MIN/MAX not within 1 <= min <= max <= 240: using 20..60\n");
  nps5_fr_defaults(&g_fr.l, g_fr.lo, g_fr.hi);
  g_fr.base_lo = g_fr.lo;
  g_fr.base_hi = g_fr.hi;
  g_fr.file_lo = -1;
  g_fr.levels = getenv("NPS5_FRAMERATE_MIN_LEVELS");
  if (g_fr.levels && nps5_fr_level_floor(g_fr.levels, "", 0) == -2) {
      fprintf(stderr, "[framerate] NPS5_FRAMERATE_MIN_LEVELS=%s: want <level>=<fps 1..240>[,...] (ignored)\n",
              g_fr.levels);
      g_fr.levels = NULL;
  }
  if (g_fr.levels && !*g_fr.levels) g_fr.levels = NULL;
  g_fr.file = getenv("NPS5_FRAMERATE_FILE");
  g_fr.hk_fps = nps5_fr_hotkey_cfg(getenv("NPS5_FRAMERATE_HOTKEY"));
  if (g_fr.file && !*g_fr.file) g_fr.file = NULL;
  if (g_fr.levels || g_fr.file)
      fprintf(stderr, "[framerate] clamp per level %s, live file %s\n", g_fr.levels ? g_fr.levels : "-",
              g_fr.file ? g_fr.file : "-");
  // NPS5_FRAMERATE_LEGACY=1 old behaviour; _NO_FREEZE_AV / _NO_FREEZE_LOAD=1 keep one freeze off; _EMA (0.02), _HYST_PCT (5),
  // _HYST_MS (1000), _WARM (60 frames without a rewrite after a freeze) tune the smoothing (nps5_fr_tune checks the ranges).
  if (getenv("NPS5_FRAMERATE_LEGACY") && atoi(getenv("NPS5_FRAMERATE_LEGACY")) > 0) g_fr.l.legacy = 1;
  g_fr.no_freeze_av = getenv("NPS5_FRAMERATE_NO_FREEZE_AV") && atoi(getenv("NPS5_FRAMERATE_NO_FREEZE_AV")) > 0;
  g_fr.no_freeze_load = getenv("NPS5_FRAMERATE_NO_FREEZE_LOAD") && atoi(getenv("NPS5_FRAMERATE_NO_FREEZE_LOAD")) > 0;
  double load_ms = 8000.0;
  if (nps5_fr_tune_one(getenv("NPS5_FRAMERATE_LOAD_MAX_MS"), 0.0, 600000.0, 0, &load_ms))
      fprintf(stderr,
              "[framerate] NPS5_FRAMERATE_LOAD_MAX_MS (0..600000, 0 = no cap) not a number in range: using 8000\n");
  nps5_fr_load_init(&g_fr.load, (uint64_t)(load_ms * 1e6));
  if (nps5_fr_up_cfg(&g_fr.l, getenv("NPS5_FRAMERATE_UP")))
      fprintf(stderr, "[framerate] NPS5_FRAMERATE_UP (0 off, 1 = gain 1.15, or 1.05..2) not understood: off\n");
  else if (g_fr.l.up_gain > 1.0)
      fprintf(stderr,
              "[framerate] up: a rate above the block moves it to %.2f x the rate within 250 ms, also while a level "
              "loads\n",
              g_fr.l.up_gain);
  // meshdesign 2026-12-13 4.3, both off by default: NPS5_FRAMERATE_VIDEO=scene (+ _VIDEO_MAX_MS), NPS5_FRAMERATE_UP_PROBE=1.
  if (nps5_fr_video_cfg(&g_fr.l, getenv("NPS5_FRAMERATE_VIDEO")))
      fprintf(stderr, "[framerate] NPS5_FRAMERATE_VIDEO (all or scene) not understood: all\n");
  double vmax = 120000.0;
  if (nps5_fr_tune_one(getenv("NPS5_FRAMERATE_VIDEO_MAX_MS"), 0.0, 3600000.0, 0, &vmax))
      fprintf(stderr,
              "[framerate] NPS5_FRAMERATE_VIDEO_MAX_MS (0..3600000, 0 = no cap) not a number in range: using 120000\n");
  g_fr.video_max_ms = (unsigned long long)vmax;
  if (g_fr.l.video_scene)
      fprintf(
          stderr,
          "[framerate] video=scene: only a video that has not looped and has played < %llu ms freezes the block%s\n",
          g_fr.video_max_ms, g_fr.l.up_gain > 1.0 ? "; up also during a video" : "");
  if (nps5_fr_probe_cfg(&g_fr.l, getenv("NPS5_FRAMERATE_UP_PROBE")))
      fprintf(stderr, "[framerate] NPS5_FRAMERATE_UP_PROBE (0 or 1) not understood: off\n");
  else if (g_fr.l.probe && !(g_fr.l.up_gain > 1.0)) {
      fprintf(stderr, "[framerate] NPS5_FRAMERATE_UP_PROBE=1 needs NPS5_FRAMERATE_UP: probe off\n");
      g_fr.l.probe = 0;
  } else if (g_fr.l.probe)
      fprintf(stderr,
              "[framerate] up probe: step %.2f, %llu-ms verdict, fast down on a failed probe, back-off 2..32 s\n",
              NPS5_FR_PROBE_STEP, NPS5_FR_PROBE_WINDOW_NS / 1000000ull);
  if (nps5_fr_down_cfg(&g_fr.l, getenv("NPS5_FRAMERATE_DOWN_FAST")))
      fprintf(stderr, "[framerate] NPS5_FRAMERATE_DOWN_FAST (0 or 1) not understood: off\n");
  else if (g_fr.l.down_fast && !(g_fr.l.up_gain > 1.0)) {
      fprintf(stderr, "[framerate] NPS5_FRAMERATE_DOWN_FAST=1 needs NPS5_FRAMERATE_UP: off\n");
      g_fr.l.down_fast = 0;
  } else if (g_fr.l.down_fast)
      fprintf(stderr,
              "[framerate] down fast: a rate %.0f %% under the block for %llu ms moves it down at once (steps of at "
              "most %.0f %%)\n",
              NPS5_FR_DOWN_FRAC * 100, NPS5_FR_DOWN_HYST_NS / 1000000ull, NPS5_FR_DOWN_MOST * 100);
  // ratchet 2026-12-14, off by default: NPS5_FRAMERATE_SETTLE=1 (with UP): the block follows the measured mean rate up (never above it)
  if (nps5_fr_settle_cfg(&g_fr.l, getenv("NPS5_FRAMERATE_SETTLE")))
      fprintf(stderr, "[framerate] NPS5_FRAMERATE_SETTLE (0, 1 or 2) not understood: off\n");
  else if (g_fr.l.settle && !(g_fr.l.up_gain > 1.0)) {
      fprintf(stderr, "[framerate] NPS5_FRAMERATE_SETTLE=%d needs NPS5_FRAMERATE_UP: off\n", g_fr.l.settle);
      g_fr.l.settle = 0;
  } else if (g_fr.l.settle == 2)
      fprintf(stderr, "[framerate] settle=2: tracking controller (groups of flip intervals, at most 6 automatic writes "
                      "per 10 s)\n");
  else if (g_fr.l.settle)
      fprintf(stderr,
              "[framerate] settle: the mean rate of two %.0f-ms windows more than %.0f %% off the block moves it to "
              "that mean (250 ms while climbing); one interval > %.0f ms is a pause, not a rate\n",
              NPS5_FR_SETTLE_WINDOW_S * 1000, NPS5_FR_SETTLE_FRAC * 100, NPS5_FR_PAUSE_S * 1000);
  if (nps5_fr_tune(&g_fr.l, getenv("NPS5_FRAMERATE_EMA"), getenv("NPS5_FRAMERATE_HYST_PCT"), getenv("NPS5_FRAMERATE_HYST_MS"), getenv("NPS5_FRAMERATE_WARM")))
    fprintf(stderr, "[framerate] NPS5_FRAMERATE_EMA (0 < v <= 1) / _HYST_PCT (0..50) / _HYST_MS (0..60000) / _WARM (0..36000): a value outside its range is ignored, the default stays\n");
}

static void nps5_framerate_write(uint8_t *b, double want) {
    double d = want;
    float f = (float)(1.0 / want);
    uint64_t us = (uint64_t)(1e6 / want);
    memcpy(b, &d, 8);
    memcpy(b + 8, &f, 4);
    memcpy(b + 16, &us, 8);
    g_fr.cur = want;
    g_fr.rewrites++;
}
// Per-level floor + live file: recompute the clamp when the scene or the file changes (one pointer compare per flip,
// the file is read at most twice a second). No-op unless NPS5_FRAMERATE_MIN_LEVELS or NPS5_FRAMERATE_FILE is set.
static void nps5_framerate_clamp_update(uint8_t *b, uint64_t now) {
    if (!g_fr.levels && !g_fr.file && g_fr.hk_fps <= 0) return;
    int changed = 0;
    const int hk = g_fr.hk_fps > 0 ? atomic_load(&g_fr_hk) : 0;
    if (hk != g_fr.hk_applied) {
        g_fr.hk_applied = hk;
        changed = 1;
    }
    const char *sc = nps5_vfs_current_scene ? nps5_vfs_current_scene() : "";
    if (sc != g_fr.scene) {
        g_fr.scene = sc;
        changed = 1;
    }
    if (g_fr.file && now - g_fr.last_file_ns >= 500000000ull) {
        g_fr.last_file_ns = now;
        double lo = -1, hi = -1;
        FILE *fp = fopen(g_fr.file, "r");
        if (fp) {
            char t[64] = {0};
            if (!fgets(t, sizeof t, fp) || !nps5_fr_live_parse(t, &lo, &hi)) lo = hi = -1;
            fclose(fp);
        }
        if (lo != g_fr.file_lo || hi != g_fr.file_hi) {
            g_fr.file_lo = lo;
            g_fr.file_hi = hi;
            changed = 1;
        }
    }
    if (!changed) return;
    double lo, hi;
    nps5_fr_effective_hk(g_fr.levels, sc, g_fr.base_lo, g_fr.base_hi, g_fr.file_lo, g_fr.file_hi, hk, g_fr.hk_fps, &lo,
                         &hi);
    if (lo == g_fr.l.lo && hi == g_fr.l.hi) return;
    const double olo = g_fr.l.lo, ohi = g_fr.l.hi;
    double want = 0;
    const int rw = nps5_fr_set_clamp(&g_fr.l, lo, hi, &want);
    if (rw) nps5_framerate_write(b, want);
    g_fr.lo = g_fr.l.lo;
    g_fr.hi = g_fr.l.hi;
    fprintf(stderr, "[framerate] clamp %.0f..%.0f -> %.0f..%.0f fps (%s; scene %s)%s\n", olo, ohi, g_fr.l.lo, g_fr.l.hi,
            hk                 ? "hotkey"
            : g_fr.file_lo > 0 ? "live file"
                               : "level table",
            sc && *sc ? sc : "(none)", rw ? ", block rewritten" : "");
}

// Window thread (Cmd+Shift+F, ps4_metal_screen.m): cycle the live floor. Ignored unless NPS5_FRAMERATE_HOTKEY is set.
void nps5_framerate_hotkey(void) {
    const double fps = nps5_fr_hotkey_cfg(getenv("NPS5_FRAMERATE_HOTKEY"));
    if (fps <= 0) return;
    static _Atomic unsigned long long
        last_ns; // both key handlers (Metal window, Kyty window) can call: one press = one cycle
    const unsigned long long now = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    if (!nps5_fr_hotkey_claim(&last_ns, now)) return;
    int old = atomic_load(&g_fr_hk), nw;
    do
        nw = nps5_fr_hotkey_next(old);
    while (!atomic_compare_exchange_weak(&g_fr_hk, &old, nw));
    static const char *const nm[] = {"configured", "floor", "off"};
    if (nw == 1)
        fprintf(stderr, "[framerate] hotkey: floor %.0f fps (slow motion below it)\n", fps);
    else
        fprintf(stderr, "[framerate] hotkey: %s\n", nw == 2 ? "off (base clamp, no level floor / live file)" : nm[nw]);
}
static void nps5_framerate_tick(GuestContext *ctx) {
  if (g_fr.state < 0) return;
  if (g_fr.state == 0) { nps5_framerate_init(); if (g_fr.state < 0) return; }
  const int blk_ok = RECOMP_MEM_OK(ctx) && g_fr.addr != 0 && g_fr.addr < ctx->mem_size && ctx->mem_size - g_fr.addr >= 24;
  uint8_t *b = blk_ok ? (uint8_t *)NPS5_G2H(ctx, g_fr.addr) : NULL;
  const uint64_t now = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
  if (!b) { g_fr.state = -1; fprintf(stderr, "[framerate] block 0x%llx not mappable: feature off\n", (unsigned long long)g_fr.addr); return; }
  const int tracking = nps5_fr_tracking(&g_fr.l);
  const int restored = tracking && atomic_load(&g_fr_restore_pending) && atomic_exchange(&g_fr_restore_pending, 0);
  if (g_fr.frames == 0 || restored) {
      double d;
      float f;
      uint64_t us;
      memcpy(&d, b, 8);
      memcpy(&f, b + 8, 4);
      memcpy(&us, b + 16, 8);
      double target = 0;
      const int adopt = tracking ? nps5_fr_tracking_adopt(&g_fr.l, &g_fr.load, d, f, us, &target) : 0;
      const int chk = tracking ? (adopt >= 0) : nps5_fr_block_check(d, f, us);
      if (!chk) {
          if (!restored && ++g_fr.tries < 300) return; // the title may not have initialised its data yet
          g_fr.state = -1;
          fprintf(stderr, "[framerate] block 0x%llx has unexpected values (f64 %g, f32 %g, u64 %llu): feature off\n",
                  (unsigned long long)g_fr.addr, d, (double)f, (unsigned long long)us);
          return;
      }
      if (tracking) {
          if (adopt == 1) nps5_framerate_write(b, target);
          g_fr.cur = g_fr.l.cur;
          g_fr.ema = g_fr.l.ema;
          g_fr.last_ns = g_fr.last_log_ns = g_fr.l.last_ns = now;
          g_fr.log_frames = ++g_fr.frames;
          fprintf(stderr, "[framerate] block 0x%llx verified: %g fps, tracking at %g fps\n",
                  (unsigned long long)g_fr.addr, d, g_fr.cur);
          return;
      }
      // pristine: 60; a consistent rewritten triple (a snapshot load brings back the block as this feature wrote it): adopt it
      g_fr.cur = d;
      g_fr.ema = d;
      g_fr.l.cur = d;
      g_fr.l.ema = d;
      g_fr.l.period = 1.0 / d;
      g_fr.l.last_ns = now;
      fprintf(stderr,
              "[framerate] block 0x%llx verified before: f64 %g, f32 %.9g, u64 %llu%s; real-time speed on, clamp "
              "%.0f..%.0f fps\n",
              (unsigned long long)g_fr.addr, d, (double)f, (unsigned long long)us,
              chk == 1 ? " (a rewritten value, e.g. from a snapshot: adopted)" : "", g_fr.lo, g_fr.hi);
      if (d < g_fr.l.lo || d > g_fr.l.hi) { // outside this session's clamp: follow at once
          const double want = d < g_fr.l.lo ? g_fr.l.lo : g_fr.l.hi;
          g_fr.l.cur = want;
          g_fr.l.ema = want;
          g_fr.l.period = 1.0 / want;
          g_fr.l.rewrites++;
          nps5_framerate_write(b, want);
      }
      g_fr.last_ns = now;
      g_fr.last_log_ns = now;
      g_fr.log_frames = 1;
      g_fr.frames = 1;
      return;
  }
  g_fr.frames++;
  nps5_framerate_clamp_update(b, now);
  const int frozen = nps5_framerate_frozen(now);
  g_fr.last_frozen = frozen;
  double want = 0, inst = 1.0 / (((double)(now - g_fr.last_ns) * 1e-9) + 1e-9);
  const int rw = nps5_fr_step(&g_fr.l, now, frozen, &want);
  g_fr.last_ns = now;
  g_fr.ema = g_fr.l.ema;
  if (rw) nps5_framerate_write(b, want);
  if (now - g_fr.last_log_ns >= 5000000000ull) {
    double d; float f; uint64_t us;
    memcpy(&d, b, 8); memcpy(&f, b + 8, 4); memcpy(&us, b + 16, 8);
    static const char *const fz[] = {"-", "video", "phase", "vfs"};
    fprintf(stderr,
            "[framerate] frame %u measured %.1f fps (ema %.1f) block now f64 %.3f f32 %.9g u64 %llu (%u rewrites) "
            "frozen %s%s",
            g_fr.frames, inst, g_fr.ema, d, (double)f, (unsigned long long)us, g_fr.rewrites, fz[g_fr.last_frozen & 3],
            g_fr.load.streaming ? " streaming" : "");
    if (g_fr.l.probe)
        fprintf(stderr, " probe %u ok %u failed %u", g_fr.l.probe_steps, g_fr.l.probe_ok, g_fr.l.probe_fails);
    if (g_fr.l.down_fast) fprintf(stderr, " down %u", g_fr.l.down_steps);
    if (g_fr.l.settle) fprintf(stderr, " settle %u pauses %u", g_fr.l.settle_steps, g_fr.l.settle_pauses);
    // the rate over the whole interval since the last line ("measured" above is one flip's rate)
    fprintf(stderr, " window %.1f fps",
            (double)(g_fr.frames - g_fr.log_frames) * 1e9 / (double)(now - g_fr.last_log_ns));
    g_fr.log_frames = g_fr.frames;
    fputc('\n', stderr);
    g_fr.last_log_ns = now;
  }
}

// [tickclamp] NPS5_TICK_MAXDT / [gametime] NPS5_GAMETIME_PROBE (opt-in, per title; nps5_tickclamp_logic.h): a fixed-step
// tick scheduler's frame-time clamp raised so the title keeps real time below its target frame rate, and a read-only probe
// of the title's own game clock (game time advanced per wall time every 5 s). Both run on the flip thread, one guest read
// (and at most one 4-byte guest write) per flip.
#include "nps5_tickclamp_logic.h"
static struct {
    int state; // 0 = not read yet, 1 = active, -1 = off
    Nps5TickClampCfg c;
    uint64_t obj; // scheduler object last seen
    uint32_t waits, writes, foreign, flips;
    int verified;
    float last_seen; // the value before our first write (logged once)
} g_tc;
static struct {
    int state; // 0 = not read yet, 1 = active, -1 = off
    Nps5GameTime g;
} g_gt;

static const uint8_t *nps5_guest_ro(GuestContext *ctx, uint64_t g, uint64_t n) {
    if (!RECOMP_MEM_OK(ctx) || !g || g >= ctx->mem_size || ctx->mem_size - g < n) return NULL;
    return (const uint8_t *)NPS5_G2H(ctx, g);
}

static void nps5_tickclamp_flip(GuestContext *ctx) {
    if (g_tc.state == 0) {
        const char *e = getenv("NPS5_TICK_MAXDT");
        if (!e || !*e) {
            g_tc.state = -1;
            return;
        }
        if (!nps5_tickclamp_parse(e, &g_tc.c)) {
            g_tc.state = -1;
            fprintf(stderr,
                    "[tickclamp] NPS5_TICK_MAXDT=%s: want <slot>,<vtable>,<off>,<ticks "
                    "2..16>[,<mode_off>:<mode_val>][,<hz>] (hex): off\n",
                    e);
            return;
        }
        g_tc.state = 1;
        fprintf(stderr, "[tickclamp] armed: slot 0x%llx vtable 0x%llx +0x%x -> %u/%.0f s (%.4f)%s\n",
                (unsigned long long)g_tc.c.slot, (unsigned long long)g_tc.c.vtable, g_tc.c.off, g_tc.c.ticks, g_tc.c.hz,
                (double)nps5_tickclamp_target(&g_tc.c), g_tc.c.mode_off ? " (mode checked)" : "");
    }
    g_tc.flips++;
    const uint8_t *s = nps5_guest_ro(ctx, g_tc.c.slot, 8);
    if (!s) {
        g_tc.state = -1;
        fprintf(stderr, "[tickclamp] slot 0x%llx not mappable: off\n", (unsigned long long)g_tc.c.slot);
        return;
    }
    uint64_t obj;
    memcpy(&obj, s, 8);
    uint64_t vt = 0;
    uint32_t mode = 0;
    float cur = 0;
    const uint32_t span = (g_tc.c.off > g_tc.c.mode_off ? g_tc.c.off : g_tc.c.mode_off) + 4;
    const uint8_t *o = (obj && !(obj & 7)) ? nps5_guest_ro(ctx, obj, span) : NULL;
    if (o) {
        memcpy(&vt, o, 8);
        if (g_tc.c.mode_off) memcpy(&mode, o + g_tc.c.mode_off, 4);
        memcpy(&cur, o + g_tc.c.off, 4);
    }
    const int d = nps5_tickclamp_decide(&g_tc.c, o ? obj : 0, vt, mode, cur);
    if (d == NPS5_TC_WAIT) {
        // not constructed yet (or another build): give up after ~10 min of flips without ever seeing it
        if (!g_tc.verified && ++g_tc.waits == 15000) {
            g_tc.state = -1;
            fprintf(stderr,
                    "[tickclamp] no scheduler with vtable 0x%llx at [0x%llx] after %u flips (last obj 0x%llx vt 0x%llx "
                    "mode %u): off\n",
                    (unsigned long long)g_tc.c.vtable, (unsigned long long)g_tc.c.slot, g_tc.waits,
                    (unsigned long long)obj, (unsigned long long)vt, mode);
        }
        return;
    }
    if (d == NPS5_TC_FOREIGN) {
        if (g_tc.foreign++ == 0)
            fprintf(stderr, "[tickclamp] scheduler 0x%llx clamp %.9g is not n/%.0f s: left alone\n",
                    (unsigned long long)obj, (double)cur, g_tc.c.hz);
        return;
    }
    if (!g_tc.verified || obj != g_tc.obj) {
        g_tc.verified = 1;
        g_tc.obj = obj;
        g_tc.last_seen = cur;
        fprintf(stderr, "[tickclamp] scheduler 0x%llx verified at flip %u: vtable ok%s, clamp %.6f s (%d ticks)\n",
                (unsigned long long)obj, g_tc.flips, g_tc.c.mode_off ? ", mode ok" : "", (double)cur,
                nps5_tickclamp_whole_ticks(cur, g_tc.c.hz));
    }
    if (d == NPS5_TC_WRITE) {
        const float want = nps5_tickclamp_target(&g_tc.c);
        memcpy((uint8_t *)NPS5_G2H(ctx, obj + g_tc.c.off), &want, 4);
        if (g_tc.writes++ < 8)
            fprintf(stderr, "[tickclamp] scheduler 0x%llx clamp %.6f -> %.6f s (%u ticks; write %u)\n",
                    (unsigned long long)obj, (double)cur, (double)want, g_tc.c.ticks, g_tc.writes);
    }
}

static void nps5_gametime_flip(GuestContext *ctx) {
    if (g_gt.state == 0) {
        const char *e = getenv("NPS5_GAMETIME_PROBE");
        if (!e || !*e) {
            g_gt.state = -1;
            return;
        }
        if (!nps5_gametime_parse(e, &g_gt.g.addr, &g_gt.g.f64)) {
            g_gt.state = -1;
            fprintf(stderr, "[gametime] NPS5_GAMETIME_PROBE=%s: want <guest addr hex>[:f32|:f64]: off\n", e);
            return;
        }
        g_gt.state = 1;
        fprintf(stderr, "[gametime] probe 0x%llx (%s), one line per 5 s\n", (unsigned long long)g_gt.g.addr,
                g_gt.g.f64 ? "f64" : "f32");
    }
    const uint8_t *b = nps5_guest_ro(ctx, g_gt.g.addr, 8);
    if (!b) {
        g_gt.state = -1;
        fprintf(stderr, "[gametime] 0x%llx not mappable: off\n", (unsigned long long)g_gt.g.addr);
        return;
    }
    double v;
    if (g_gt.g.f64)
        memcpy(&v, b, 8);
    else {
        float f;
        memcpy(&f, b, 4);
        v = f;
    }
    const uint64_t now = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    Nps5GameTimeWin w;
    if (nps5_gametime_feed(&g_gt.g, now, v, 5000000000ull, &w)) {
        float clamp = 0;
        if (g_tc.state > 0 && g_tc.obj) {
            const uint8_t *o = nps5_guest_ro(ctx, g_tc.obj, g_tc.c.off + 4);
            if (o) memcpy(&clamp, o + g_tc.c.off, 4);
        }
        fprintf(
            stderr,
            "[gametime] wall %.2f s game %.3f s speed %.3f flips %u fps %.1f | total speed %.3f resets %u clamp %.4f\n",
            w.wall_s, w.game_s, w.speed, w.flips, w.wall_s > 0 ? w.flips / w.wall_s : 0.0, w.tot_speed, g_gt.g.resets,
            (double)clamp);
    }
}

void nps5_rscale_flip(void); // core/nps5_rscale.c
int nps5_tick_in_root(void)
    __attribute__((weak)); // nps5_physsub.c: this thread is inside the F2 update root (dtscan section 4.3 gate)
void nps5_tick_agc_note(const char *name) __attribute__((weak)); // records the sceAgc* call made inside the root
void nps5_tick_flip_bt(GuestContext *ctx)
    __attribute__((weak)); // NPS5_PHYS_FLIP_BT=1: one guest backtrace at the 600th flip
void nps5_anyps5_enter(GuestContext *ctx, const char *name) {
    if (nps5_tick_in_root && nps5_tick_in_root()) nps5_tick_agc_note(name);
    if (name[3] == 'A' && !strcmp(name, "sceAgcDcbSetFlip")) {
        if (g_fr.state >= 0) nps5_framerate_tick(ctx);
        if (g_tc.state >= 0) nps5_tickclamp_flip(ctx);
        if (g_gt.state >= 0) nps5_gametime_flip(ctx);
        if (nps5_tick_flip_bt) nps5_tick_flip_bt(ctx);
        nps5_rscale_flip(); // core/nps5_rscale.c: render-scale controller (no-op unless the profile's render_scale is live)
    }
  nps5_hostcall_enter(ctx); // AnyPS5 calls guest callbacks (Agc command buffer out-of-space) by pointer
  if (trace_on() >= 2) fprintf(stderr, "[anyps5] > %s(0x%llx, 0x%llx, 0x%llx, 0x%llx, 0x%llx, 0x%llx)\n", name, (unsigned long long)ctx->rdi, (unsigned long long)ctx->rsi,
                               (unsigned long long)ctx->rdx, (unsigned long long)ctx->rcx, (unsigned long long)ctx->r8, (unsigned long long)ctx->r9);
}

// Per-title GPU caches (docs/nps5-pipeline-cache.md in AnyPS5): the shader disk cache, the VkPipelineCache and journal, and
// under KosmicKrisp the Metal pipeline archive (KK_PIPELINE_ARCHIVE) and the prebuilt Metal libraries (KK_METALLIB_DIR)
// all live below ANYPS5_SHADER_CACHE_DIR/<source version>/ (the driver derives the KK paths, keyed by device, driver
// build and OS build, and calls setenv with overwrite 0, so a value set here or by the user wins). Where that directory
// is, in order: ANYPS5_SHADER_CACHE_DIR; NPS5_GPU_CACHE_DIR; the title's own directory
// ~/Library/Application Support/nativeps5/<titleId>/gpu-cache when the title id is known (NPS5_TITLE_ID, else the SFO), so a
// title keeps its caches wherever it is launched from; else $PS4RECOMP_CACHE_DIR/anyps5.
// APS5_KK_COLLECT_MSL=1 by default: every Metal library the cache misses is written as MSL next to the archive, so
// tools/nps5_kk_prewarm.sh can build prebuilt libraries (which also make a cold OS Metal cache cost nothing).
static void nps5_anyps5_setup_gpu_cache(void) {
  if (!getenv("ANYPS5_SHADER_CACHE_DIR")) {
    char dir[1100] = {0};
    const char *explicit_dir = getenv("NPS5_GPU_CACHE_DIR");
    if (explicit_dir && *explicit_dir) {
      snprintf(dir, sizeof dir, "%s", explicit_dir);
    } else {
      char tid[64] = {0};
      const char *e = getenv("NPS5_TITLE_ID");
      if (e && *e) snprintf(tid, sizeof tid, "%s", e);
      else {
        Ps4SfoContext sfo = {0};
        if (ps4_sfo_find_and_load(&sfo)) {
          ps4_sfo_get_string(&sfo, "TITLE_ID", tid, sizeof tid);
          ps4_sfo_free(&sfo);
        }
      }
      const char *home = getenv("HOME");
      int ok = tid[0] && home && *home;
      for (char *c = tid; ok && *c; c++)
        if (!((*c >= '0' && *c <= '9') || (*c >= 'A' && *c <= 'Z') || (*c >= 'a' && *c <= 'z') || *c == '-' || *c == '_')) ok = 0;
      if (ok) snprintf(dir, sizeof dir, "%s/Library/Application Support/nativeps5/%s/gpu-cache", home, tid);
      else if (getenv("PS4RECOMP_CACHE_DIR")) snprintf(dir, sizeof dir, "%s/anyps5", getenv("PS4RECOMP_CACHE_DIR"));
    }
    if (dir[0]) setenv("ANYPS5_SHADER_CACHE_DIR", dir, 0);
  }
  setenv("APS5_KK_COLLECT_MSL", "1", 0);
}

void shim_aps5_sceVideoOutSubmitFlip(GuestContext *ctx);
void shim_aps5_sceAgcDcbSetFlip(GuestContext *ctx);

void nps5_anyps5_startup(GuestContext *ctx) {
  // Frame boundaries of the performance trace: a CPU-buffer flip, or the flip packet of a command buffer (AGC titles
  // flip from the DCB and never call sceVideoOutSubmitFlip).
  nps5_perf_register_flip_fn((void *)shim_aps5_sceVideoOutSubmitFlip);
  nps5_perf_register_flip_fn((void *)shim_aps5_sceAgcDcbSetFlip);
  const Nps5Arena *a = &g_nps5_arena;
  if (!a->flat && a->mode == NPS5_ADDR_BASE) {
    const uint64_t lo = a->guest_org + NPS5_AGC_DRIVER_PAGE;
    // Address space only: the driver maps its page here itself (MAP_FIXED inside the reservation).
    if (recomp_vm_alloc_fixed(ctx, lo, NPS5_AGC_DRIVER_PAGE_BYTES, 0, 0, "agc_driver_page") == lo)
      nps5_mem_decommit(lo, NPS5_AGC_DRIVER_PAGE_BYTES);
    else
      fprintf(stderr, "[ps4-recomp] WARNING: cannot claim the AGC driver page at guest 0x%llx\n", (unsigned long long)lo);
  }
  // VideoOut, Pad and UserService live in libnps5_gpu.dylib (their names would collide with the runtime's own
  // HLE of the same names at link time): bind the thunks to its exports.
  void *gpu = dlopen("@rpath/libnps5_gpu.dylib", RTLD_NOW | RTLD_LOCAL);
  if (!gpu) {
    fprintf(stderr, "[ps4-recomp] FATAL: cannot load libnps5_gpu.dylib: %s\n", dlerror());
    abort();
  }
  if (nps5_anyps5_bind_exports(gpu)) fprintf(stderr, "[ps4-recomp] WARNING: some AnyPS5 exports are missing (see above)\n");
  if (nps5_anyps5_bind_kernel()) fprintf(stderr, "[ps4-recomp] WARNING: AnyPS5 libkernel equeue exports are missing\n");
  Aps5HostServesMainQueue_nid_no_patch();
  nps5_anyps5_install_guest_clock();
  // NPS5_GPU=kyty (off by default): KytyPS5's GPU stack takes the graphics exports and is the one owner of the
  // GPU-visible guest ranges (its page watch, through the same resolver chain and host access hooks). AnyPS5's
  // allocation registry and write watch are then not installed at all; its driver is never started because none of
  // its graphics exports is called. Everything else (libkernel, pad, user service, libc) stays AnyPS5.
  if (!nps5_kyty_startup(ctx, gpu)) {
    nps5_anyps5_setup_watch();
    nps5_anyps5_install_hooks();
    if (!g_watch) nps5_diag_add_fault_resolver(write_watch_resolve);
  }
  // AnyPS5's libc maps guest paths onto the host: /app0 is the application root of the translated title.
  const char *app = ps4_vfs_get_app_root();
  if (app && *app) AddPathAlias_nid_no_patch("/app0", app);
  nps5_anyps5_setup_gpu_cache();
  // A cold first launch builds shaders and Metal pipelines for seconds while the title waits for its first flip with a
  // time-limit of its own (Calculator3D: 5 s of sceKernelGetProcessTime). That build time is host-only work: the
  // title's process-time clocks exclude it (NPS5_NO_STALL_CREDIT=1 turns that off).
  if (!getenv("NPS5_NO_STALL_CREDIT")) nps5_set_guest_clock_credit(AgcDriverStallMicros);
  // Vulkan loader for SDL (docs/nps5-video-pad.md); the ICD (KosmicKrisp) comes from the environment.
  if (!getenv("SDL_VULKAN_LIBRARY") && access("/opt/homebrew/lib/libvulkan.dylib", R_OK) == 0)
    setenv("SDL_VULKAN_LIBRARY", "/opt/homebrew/lib/libvulkan.dylib", 0);
}
#endif // NPS5_HAVE_ANYPS5_AGC
