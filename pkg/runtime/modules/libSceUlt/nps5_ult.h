// SPDX-License-Identifier: GPL-2.0-or-later
//
// libSceUlt (user-level threads) HLE: ulthread runtimes, waiting-queue resource pools and mutexes.
// The shims (nps5_ult.c) read the guest registers and call the functions below; the unit test
// (tests/ult/ult_unit.c) calls the functions directly with synthetic object addresses.
#ifndef NPS5_ULT_H
#define NPS5_ULT_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// Error codes of the system module (SCE_ULT_ERROR_*).
#define NPS5_ULT_OK 0
#define NPS5_ULT_ERROR_NULL ((int32_t)0x80810001u)
#define NPS5_ULT_ERROR_ALIGNMENT ((int32_t)0x80810002u)
#define NPS5_ULT_ERROR_RANGE ((int32_t)0x80810003u)
#define NPS5_ULT_ERROR_INVALID ((int32_t)0x80810004u)
#define NPS5_ULT_ERROR_PERMISSION ((int32_t)0x80810005u)
#define NPS5_ULT_ERROR_STATE ((int32_t)0x80810006u)
#define NPS5_ULT_ERROR_BUSY ((int32_t)0x80810007u)

// Mutex option block: bit 0 of the 32-bit word at +16 (after the 12-byte header and the build
// version) makes the mutex recursive.
#define NPS5_ULT_MUTEX_OPT_ATTRIBUTE_OFFSET 16
#define NPS5_ULT_MUTEX_ATTR_RECURSIVE 1u

// Work-area sizes the system module asks for (the guest allocates them and hands them to Create).
uint64_t nps5_ult_runtime_work_area_size(uint32_t max_ulthreads, uint32_t worker_threads);
uint64_t nps5_ult_wqpool_work_area_size(uint32_t num_threads, uint32_t num_sync_objects);

// Objects are identified by their guest address (obj). The guest object itself is never written:
// all state is host-side, so the size the guest reserved for an object does not matter.
int32_t nps5_ult_runtime_create(uint64_t obj, const char *name, uint32_t max_ulthreads, uint32_t worker_threads,
                                uint64_t work_area);
int32_t nps5_ult_runtime_destroy(uint64_t obj);
int32_t nps5_ult_wqpool_create(uint64_t obj, const char *name, uint32_t num_threads, uint32_t num_sync_objects,
                               uint64_t work_area);
int32_t nps5_ult_wqpool_destroy(uint64_t obj);
// attribute: NPS5_ULT_MUTEX_ATTR_* (0 without an option block).
int32_t nps5_ult_mutex_create(uint64_t obj, const char *name, uint64_t pool, uint32_t attribute);
int32_t nps5_ult_mutex_destroy(uint64_t obj);
int32_t nps5_ult_mutex_lock(uint64_t obj);
int32_t nps5_ult_mutex_trylock(uint64_t obj);
int32_t nps5_ult_mutex_unlock(uint64_t obj);

// Counters for the log and the tests.
typedef struct {
  uint64_t runtimes, pools, mutexes;    // live objects
  uint64_t locks, contended, unlocks;   // successful Lock/TryLock, Locks that had to wait, successful Unlock
  uint64_t errors;                      // calls answered with an error
} Nps5UltStats;
void nps5_ult_stats(Nps5UltStats *out);

// 1: the shims answer through this module; 0: the unbound answer (0, nothing done, counted as an
// unresolved import). NPS5_ULT=1/0 decides; unset, a title that runs with NPS5_UNRESOLVED_RET0=1 (validated
// with these imports unbound) keeps the unbound answer and every other title gets the module.
int nps5_ult_enabled(void);
// Tests: forget the cached switch and every object.
void nps5_ult_reset_for_test(void);

#ifdef __cplusplus
}
#endif
#endif
