// SPDX-License-Identifier: GPL-2.0-or-later

#ifndef PS4_AIO_TEST
#include "ps4_vfs.h"
#include "ps4_aio.h"
#include "recomp_runtime.h"
#else
// Standalone synthetic guest and host I/O for the tests below.
#include <assert.h>
#include <stdint.h>
typedef struct {
    uint8_t *mem_base;
    uint64_t rax, rdi, rsi, rdx, rcx, r8;
} GuestContext;
#define SHIM_RETURN() return
typedef int32_t OrbisKernelAioSubmitId;
typedef struct { int64_t returnValue; uint32_t state; } OrbisKernelAioResult;
typedef struct { int fd; uint64_t buf, nbyte, offset, result; } OrbisKernelAioRWRequest;
enum { ORBIS_KERNEL_AIO_STATE_SUBMITTED = 1, ORBIS_KERNEL_AIO_STATE_PROCESSING,
       ORBIS_KERNEL_AIO_STATE_COMPLETED, ORBIS_KERNEL_AIO_STATE_ABORTED };
#endif
#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#ifndef PS4_AIO_TEST
#include "nps5_kio.h"
#endif
#include "ps4_aio_publish.h"
#ifdef PS4_AIO_TEST
static ssize_t test_io(int fd, void *buf, size_t size, off_t offset);
#define nps5_kpread test_io
#define nps5_kpwrite test_io
#define ps4_vfs_pread test_io
#define ps4_vfs_is_virtual_fd(fd) 0
#define ps4_vfs_readlog_note(...) ((void)0)
#endif

#define ORBIS_KERNEL_AIO_MAX_QUEUES 512

#ifndef ORBIS_KERNEL_ERROR_EAGAIN
#define ORBIS_KERNEL_ERROR_EAGAIN   0x80020023u
#endif
#define ORBIS_KERNEL_ERROR_EFAULT   0x8002000E
#define ORBIS_KERNEL_ERROR_EINVAL   0x80020016
#define ORBIS_KERNEL_ERROR_ETIMEDOUT 0x8002003C

static pthread_mutex_t g_aio_mutex = PTHREAD_MUTEX_INITIALIZER;
// Static storage makes first use race-free. All slot accesses hold g_aio_mutex.
static int32_t g_id_state[ORBIS_KERNEL_AIO_MAX_QUEUES];
static int32_t g_id_index = 1;

// Ordered mode retains terminal IDs until Delete. A deleted ID stays pinned
// while its submitting thread is still outside the lock doing host I/O.
typedef struct {
    GuestContext *ctx;
    const OrbisKernelAioRWRequest *requests;
    int32_t next, count;
    bool deleted;
} AioPending;
static AioPending g_pending[ORBIS_KERNEL_AIO_MAX_QUEUES];

void ps4_aio_init(void) {}

void ps4_aio_destroy(void) {
    pthread_mutex_lock(&g_aio_mutex);
    memset(g_id_state, 0, sizeof(g_id_state));
    memset(g_pending, 0, sizeof(g_pending));
    g_id_index = 1;
    pthread_mutex_unlock(&g_aio_mutex);
}

static void publish_request(GuestContext *ctx, uint64_t result, uint32_t state, int64_t value) {
    if (!result) return;
    OrbisKernelAioResult *res = (OrbisKernelAioResult *)(ctx->mem_base + result);
    ps4_aio_publish_result(&res->returnValue, &res->state, state, value, ps4_aio_order_enabled());
}

static int32_t cancel_locked(int32_t id) {
    if (id <= 0 || id >= ORBIS_KERNEL_AIO_MAX_QUEUES)
        return ORBIS_KERNEL_AIO_STATE_PROCESSING;
    if (ps4_aio_order_enabled()) {
        if (!g_id_state[id]) return ORBIS_KERNEL_AIO_STATE_PROCESSING;
        if (g_id_state[id] != ORBIS_KERNEL_AIO_STATE_PROCESSING) return g_id_state[id];
        AioPending *p = &g_pending[id];
        for (; p->next < p->count; ++p->next)
            publish_request(p->ctx, p->requests[p->next].result, ORBIS_KERNEL_AIO_STATE_ABORTED, -ECANCELED);
    }
    g_id_state[id] = ORBIS_KERNEL_AIO_STATE_ABORTED;
    return g_id_state[id];
}

static void delete_locked(int32_t id) {
    if (id < 0 || id >= ORBIS_KERNEL_AIO_MAX_QUEUES) return;
    if (!ps4_aio_order_enabled()) {
        g_id_state[id] = ORBIS_KERNEL_AIO_STATE_ABORTED;
    } else if (g_pending[id].ctx) {
        cancel_locked(id);
        g_pending[id].deleted = true;
    } else {
        g_id_state[id] = 0;
    }
}

// sceKernelAioInitializeImpl(void *p, s32 size) -> s32
void shim_sceKernelAioInitializeImpl(GuestContext *ctx) {
    ctx->rax = 0;
    SHIM_RETURN();
}

// sceKernelAioInitializeParam() -> s32
void shim_sceKernelAioInitializeParam(GuestContext *ctx) {
    ctx->rax = 0;
    SHIM_RETURN();
}

// sceKernelAioSetParam() -> s32
void shim_sceKernelAioSetParam(GuestContext *ctx) {
    ctx->rax = 0;
    SHIM_RETURN();
}

// sceKernelAioDeleteRequest(OrbisKernelAioSubmitId id, s32 *ret) -> s32
void shim_sceKernelAioDeleteRequest(GuestContext *ctx) {
    OrbisKernelAioSubmitId id = (OrbisKernelAioSubmitId)ctx->rdi;
    uint64_t ret_guest_addr = ctx->rsi;

    if (!ret_guest_addr) {
        ctx->rax = (uint64_t)ORBIS_KERNEL_ERROR_EFAULT;
        SHIM_RETURN();
    }

    pthread_mutex_lock(&g_aio_mutex);
    delete_locked(id);
    pthread_mutex_unlock(&g_aio_mutex);

    int32_t *ret_ptr = (int32_t *)(ctx->mem_base + ret_guest_addr);
    *ret_ptr = 0;
    ctx->rax = 0;
    SHIM_RETURN();
}

// sceKernelAioDeleteRequests(OrbisKernelAioSubmitId id[], s32 num, s32 ret[]) -> s32
void shim_sceKernelAioDeleteRequests(GuestContext *ctx) {
    uint64_t id_arr_addr = ctx->rdi;
    int32_t num = (int32_t)ctx->rsi;
    uint64_t ret_arr_addr = ctx->rdx;

    if (!id_arr_addr || !ret_arr_addr) {
        ctx->rax = (uint64_t)ORBIS_KERNEL_ERROR_EFAULT;
        SHIM_RETURN();
    }

    const OrbisKernelAioSubmitId *ids = (const OrbisKernelAioSubmitId *)(ctx->mem_base + id_arr_addr);
    int32_t *rets = (int32_t *)(ctx->mem_base + ret_arr_addr);

    pthread_mutex_lock(&g_aio_mutex);
    for (int32_t i = 0; i < num; i++) {
        OrbisKernelAioSubmitId id = ids[i];
        delete_locked(id);
        rets[i] = 0;
    }
    pthread_mutex_unlock(&g_aio_mutex);

    ctx->rax = 0;
    SHIM_RETURN();
}

// sceKernelAioPollRequest(OrbisKernelAioSubmitId id, s32 *state) -> s32
void shim_sceKernelAioPollRequest(GuestContext *ctx) {
    OrbisKernelAioSubmitId id = (OrbisKernelAioSubmitId)ctx->rdi;
    uint64_t state_guest_addr = ctx->rsi;

    if (!state_guest_addr) {
        ctx->rax = (uint64_t)ORBIS_KERNEL_ERROR_EFAULT;
        SHIM_RETURN();
    }

    int32_t current_state = ORBIS_KERNEL_AIO_STATE_COMPLETED;
    pthread_mutex_lock(&g_aio_mutex);
    if (id >= 0 && id < ORBIS_KERNEL_AIO_MAX_QUEUES) {
        current_state = g_id_state[id];
    }
    pthread_mutex_unlock(&g_aio_mutex);

    int32_t *state_ptr = (int32_t *)(ctx->mem_base + state_guest_addr);
    *state_ptr = current_state;
    ctx->rax = 0;
    SHIM_RETURN();
}

// sceKernelAioPollRequests(OrbisKernelAioSubmitId id[], s32 num, s32 state[]) -> s32
void shim_sceKernelAioPollRequests(GuestContext *ctx) {
    uint64_t id_arr_addr = ctx->rdi;
    int32_t num = (int32_t)ctx->rsi;
    uint64_t state_arr_addr = ctx->rdx;

    if (!id_arr_addr || !state_arr_addr) {
        ctx->rax = (uint64_t)ORBIS_KERNEL_ERROR_EFAULT;
        SHIM_RETURN();
    }

    const OrbisKernelAioSubmitId *ids = (const OrbisKernelAioSubmitId *)(ctx->mem_base + id_arr_addr);
    int32_t *states = (int32_t *)(ctx->mem_base + state_arr_addr);

    pthread_mutex_lock(&g_aio_mutex);
    for (int32_t i = 0; i < num; i++) {
        OrbisKernelAioSubmitId id = ids[i];
        if (id >= 0 && id < ORBIS_KERNEL_AIO_MAX_QUEUES) {
            states[i] = g_id_state[id];
        } else {
            states[i] = ORBIS_KERNEL_AIO_STATE_COMPLETED;
        }
    }
    pthread_mutex_unlock(&g_aio_mutex);

    ctx->rax = 0;
    SHIM_RETURN();
}

// sceKernelAioCancelRequest(OrbisKernelAioSubmitId id, s32 *state) -> s32
void shim_sceKernelAioCancelRequest(GuestContext *ctx) {
    OrbisKernelAioSubmitId id = (OrbisKernelAioSubmitId)ctx->rdi;
    uint64_t state_guest_addr = ctx->rsi;

    if (!state_guest_addr) {
        ctx->rax = (uint64_t)ORBIS_KERNEL_ERROR_EFAULT;
        SHIM_RETURN();
    }

    int32_t res_state;
    pthread_mutex_lock(&g_aio_mutex);
    res_state = cancel_locked(id);
    pthread_mutex_unlock(&g_aio_mutex);

    int32_t *state_ptr = (int32_t *)(ctx->mem_base + state_guest_addr);
    *state_ptr = res_state;
    ctx->rax = 0;
    SHIM_RETURN();
}

// sceKernelAioCancelRequests(OrbisKernelAioSubmitId id[], s32 num, s32 state[]) -> s32
void shim_sceKernelAioCancelRequests(GuestContext *ctx) {
    uint64_t id_arr_addr = ctx->rdi;
    int32_t num = (int32_t)ctx->rsi;
    uint64_t state_arr_addr = ctx->rdx;

    if (!id_arr_addr || !state_arr_addr) {
        ctx->rax = (uint64_t)ORBIS_KERNEL_ERROR_EFAULT;
        SHIM_RETURN();
    }

    const OrbisKernelAioSubmitId *ids = (const OrbisKernelAioSubmitId *)(ctx->mem_base + id_arr_addr);
    int32_t *states = (int32_t *)(ctx->mem_base + state_arr_addr);

    pthread_mutex_lock(&g_aio_mutex);
    for (int32_t i = 0; i < num; i++) {
        OrbisKernelAioSubmitId id = ids[i];
        states[i] = cancel_locked(id);
    }
    pthread_mutex_unlock(&g_aio_mutex);

    ctx->rax = 0;
    SHIM_RETURN();
}

// sceKernelAioWaitRequest(OrbisKernelAioSubmitId id, s32 *state, u32 *usec) -> s32
void shim_sceKernelAioWaitRequest(GuestContext *ctx) {
    OrbisKernelAioSubmitId id = (OrbisKernelAioSubmitId)ctx->rdi;
    uint64_t state_guest_addr = ctx->rsi;
    uint64_t usec_guest_addr = ctx->rdx;

    if (!state_guest_addr) {
        ctx->rax = (uint64_t)ORBIS_KERNEL_ERROR_EFAULT;
        SHIM_RETURN();
    }

    uint32_t max_usec = 0;
    if (usec_guest_addr) {
        max_usec = *(const uint32_t *)(ctx->mem_base + usec_guest_addr);
    }

    uint32_t timer = 0;
    int32_t timed_out = 0;
    int32_t cur_state;

    while (1) {
        pthread_mutex_lock(&g_aio_mutex);
        cur_state = (id >= 0 && id < ORBIS_KERNEL_AIO_MAX_QUEUES) ? g_id_state[id] : ORBIS_KERNEL_AIO_STATE_COMPLETED;
        pthread_mutex_unlock(&g_aio_mutex);

        if (cur_state != ORBIS_KERNEL_AIO_STATE_PROCESSING && cur_state != ORBIS_KERNEL_AIO_STATE_SUBMITTED) {
            break;
        }
        usleep(10);
        timer += 10;
        if (max_usec > 0 && timer > max_usec) {
            timed_out = 1;
            break;
        }
    }

    int32_t *state_ptr = (int32_t *)(ctx->mem_base + state_guest_addr);
    *state_ptr = cur_state;

    if (timed_out) {
        ctx->rax = (uint64_t)ORBIS_KERNEL_ERROR_ETIMEDOUT;
    } else {
        ctx->rax = 0;
    }
    SHIM_RETURN();
}

// sceKernelAioWaitRequests(OrbisKernelAioSubmitId id[], s32 num, s32 state[], u32 mode, u32 *usec) -> s32
void shim_sceKernelAioWaitRequests(GuestContext *ctx) {
    uint64_t id_arr_addr = ctx->rdi;
    int32_t num = (int32_t)ctx->rsi;
    uint64_t state_arr_addr = ctx->rdx;
    uint32_t mode = (uint32_t)ctx->rcx;
    uint64_t usec_guest_addr = ctx->r8;

    if (!id_arr_addr || !state_arr_addr) {
        ctx->rax = (uint64_t)ORBIS_KERNEL_ERROR_EFAULT;
        SHIM_RETURN();
    }

    uint32_t max_usec = 0;
    if (usec_guest_addr) {
        max_usec = *(const uint32_t *)(ctx->mem_base + usec_guest_addr);
    }

    const OrbisKernelAioSubmitId *ids = (const OrbisKernelAioSubmitId *)(ctx->mem_base + id_arr_addr);
    int32_t *states = (int32_t *)(ctx->mem_base + state_arr_addr);

    uint32_t timer = 0;
    int32_t timed_out = 0;
    int32_t completion = 0;

    for (int32_t i = 0; i < num; i++) {
        OrbisKernelAioSubmitId id = ids[i];
        if (!completion && !timed_out) {
            while (1) {
                pthread_mutex_lock(&g_aio_mutex);
                int32_t st = (id >= 0 && id < ORBIS_KERNEL_AIO_MAX_QUEUES) ? g_id_state[id] : ORBIS_KERNEL_AIO_STATE_COMPLETED;
                pthread_mutex_unlock(&g_aio_mutex);

                if (st != ORBIS_KERNEL_AIO_STATE_PROCESSING && st != ORBIS_KERNEL_AIO_STATE_SUBMITTED) {
                    break;
                }
                usleep(10);
                timer += 10;
                if (max_usec > 0 && timer > max_usec) {
                    timed_out = 1;
                    break;
                }
            }
        }

        pthread_mutex_lock(&g_aio_mutex);
        int32_t final_st = (id >= 0 && id < ORBIS_KERNEL_AIO_MAX_QUEUES) ? g_id_state[id] : ORBIS_KERNEL_AIO_STATE_COMPLETED;
        pthread_mutex_unlock(&g_aio_mutex);

        if (mode == 0x02 && final_st == ORBIS_KERNEL_AIO_STATE_COMPLETED) {
            completion = 1;
        }
        states[i] = final_st;
    }

    if (timed_out) {
        ctx->rax = (uint64_t)ORBIS_KERNEL_ERROR_ETIMEDOUT;
    } else {
        ctx->rax = 0;
    }
    SHIM_RETURN();
}

// Keep the host call outside the ID lock. Capture errno before re-locking.
static ssize_t execute_request(GuestContext *ctx, const OrbisKernelAioRWRequest *req, bool writing) {
    int fd = req->fd;
    void *buf = ctx->mem_base + req->buf;
    size_t nbyte = (size_t)req->nbyte;
    off_t offset = (off_t)req->offset;
    if (writing) return nps5_kpwrite(fd, buf, nbyte, offset);
    const int vfd = ps4_vfs_is_virtual_fd(fd);
    ssize_t ret = vfd ? ps4_vfs_pread(fd, buf, nbyte, offset) : nps5_kpread(fd, buf, nbyte, offset);
    if (ret > 0 && !vfd)
        ps4_vfs_readlog_note(fd, (long long)offset, (long long)ret);
    return ret;
}

static int32_t take_id_locked(bool ordered) {
    int32_t id;
    do {
        id = g_id_index;
        if (++g_id_index == ORBIS_KERNEL_AIO_MAX_QUEUES) g_id_index = 1;
    } while (ordered && g_id_state[id]);
    g_id_state[id] = ORBIS_KERNEL_AIO_STATE_PROCESSING;
    return id;
}

static uint32_t submit_commands(GuestContext *ctx, bool writing, bool multiple) {
    if (!ctx->rdi || !ctx->rcx) return ORBIS_KERNEL_ERROR_EFAULT;
    const OrbisKernelAioRWRequest *requests = (const OrbisKernelAioRWRequest *)(ctx->mem_base + ctx->rdi);
    OrbisKernelAioSubmitId *out = (OrbisKernelAioSubmitId *)(ctx->mem_base + ctx->rcx);
    const int32_t size = (int32_t)ctx->rsi;
    const int32_t groups = multiple ? size : 1;
    const int32_t count = multiple ? 1 : size;
    const bool ordered = ps4_aio_order_enabled();
    int32_t ids[ORBIS_KERNEL_AIO_MAX_QUEUES];

    if (ordered) {
        // Reserve the entire batch before performing any I/O or writing guest IDs.
        pthread_mutex_lock(&g_aio_mutex);
        int32_t available = 0;
        for (int i = 1; i < ORBIS_KERNEL_AIO_MAX_QUEUES && available < groups; ++i)
            available += !g_id_state[i];
        if (available < groups) {
            pthread_mutex_unlock(&g_aio_mutex);
            return ORBIS_KERNEL_ERROR_EAGAIN;
        }
        for (int32_t i = 0; i < groups; ++i) {
            ids[i] = take_id_locked(true);
            g_pending[ids[i]] = (AioPending){.ctx = ctx, .requests = requests + i, .count = count};
        }
        pthread_mutex_unlock(&g_aio_mutex);
    }

    for (int32_t i = 0; i < groups; ++i) {
        pthread_mutex_lock(&g_aio_mutex);
        int32_t id = ordered ? ids[i] : take_id_locked(false);
        bool failed = false;
        for (int32_t j = 0; j < count; ++j) {
            if (ordered && g_id_state[id] == ORBIS_KERNEL_AIO_STATE_ABORTED) break;
            OrbisKernelAioRWRequest req = requests[i + j];
            pthread_mutex_unlock(&g_aio_mutex);
            ssize_t ret = execute_request(ctx, &req, writing);
            int64_t value = ret < 0 ? -errno : ret;
            pthread_mutex_lock(&g_aio_mutex);
            // Cancel may already have published this and all remaining results.
            if (ordered && g_id_state[id] == ORBIS_KERNEL_AIO_STATE_ABORTED) break;
            failed |= ret < 0;
            publish_request(ctx, req.result, ret < 0 ? ORBIS_KERNEL_AIO_STATE_ABORTED
                                                     : ORBIS_KERNEL_AIO_STATE_COMPLETED, value);
            if (ordered) ++g_pending[id].next;
        }
        if (!ordered) {
            g_id_state[id] = ORBIS_KERNEL_AIO_STATE_COMPLETED;
        } else {
            if (g_pending[id].deleted) g_id_state[id] = 0;
            else if (g_id_state[id] == ORBIS_KERNEL_AIO_STATE_PROCESSING)
                g_id_state[id] = failed ? ORBIS_KERNEL_AIO_STATE_ABORTED : ORBIS_KERNEL_AIO_STATE_COMPLETED;
            g_pending[id] = (AioPending){0};
        }
        out[i] = id;
        pthread_mutex_unlock(&g_aio_mutex);
    }
    return 0;
}

void shim_sceKernelAioSubmitReadCommands(GuestContext *ctx) {
    ctx->rax = submit_commands(ctx, false, false);
    SHIM_RETURN();
}

void shim_sceKernelAioSubmitReadCommandsMultiple(GuestContext *ctx) {
    ctx->rax = submit_commands(ctx, false, true);
    SHIM_RETURN();
}

void shim_sceKernelAioSubmitWriteCommands(GuestContext *ctx) {
    ctx->rax = submit_commands(ctx, true, false);
    SHIM_RETURN();
}

void shim_sceKernelAioSubmitWriteCommandsMultiple(GuestContext *ctx) {
    ctx->rax = submit_commands(ctx, true, true);
    SHIM_RETURN();
}

#ifdef PS4_AIO_TEST
// cc -std=gnu11 -pthread -DPS4_AIO_TEST ps4_aio.c -o /tmp/aio-test
// NPS5_AIO_ORDER=0 /tmp/aio-test && NPS5_AIO_ORDER=1 /tmp/aio-test
#include <stddef.h>
typedef struct {
    uint64_t pad;
    OrbisKernelAioRWRequest req[512];
    OrbisKernelAioResult result[512];
    int32_t ids[512], states[512];
} TestGuest;
static TestGuest guest;
static GuestContext submit = {.mem_base = (uint8_t *)&guest, .rdi = offsetof(TestGuest, req),
                              .rcx = offsetof(TestGuest, ids)};
static pthread_mutex_t gate = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t changed = PTHREAD_COND_INITIALIZER;
static bool blocked;
static int calls;

static ssize_t test_io(int fd, void *buf, size_t size, off_t offset) {
    (void)buf;
    (void)offset;
    ++calls;
    if (fd < 0) { errno = EIO; return -1; }
    if (fd == 42) {
        pthread_mutex_lock(&gate);
        blocked = true;
        pthread_cond_signal(&changed);
        while (blocked) pthread_cond_wait(&changed, &gate);
        pthread_mutex_unlock(&gate);
    }
    return size;
}

static void *submit_thread(void *arg) {
    shim_sceKernelAioSubmitReadCommands(arg);
    return NULL;
}

int main(void) {
    const bool ordered = ps4_aio_order_enabled();
    const int done = ORBIS_KERNEL_AIO_STATE_COMPLETED, aborted = ORBIS_KERNEL_AIO_STATE_ABORTED;
    GuestContext batch = {.mem_base = submit.mem_base, .rdi = offsetof(TestGuest, ids),
                          .rsi = 2, .rdx = offsetof(TestGuest, states)};
    GuestContext single = {.mem_base = submit.mem_base, .rdi = 1, .rsi = offsetof(TestGuest, states)};
    for (int i = 0; i < 512; ++i) {
        guest.req[i].result = offsetof(TestGuest, result) + i * sizeof(OrbisKernelAioResult);
        guest.req[i].nbyte = 7;
    }
    submit.rsi = 2;
    guest.req[1].fd = -1;
    shim_sceKernelAioSubmitWriteCommandsMultiple(&submit);
    assert(!submit.rax && guest.ids[0] == 1 && guest.ids[1] == 2);
    shim_sceKernelAioPollRequests(&batch);
    assert(guest.states[0] == done && guest.states[1] == (ordered ? aborted : done));
    assert(guest.result[1].state == ORBIS_KERNEL_AIO_STATE_ABORTED && guest.result[1].returnValue == -EIO);
    shim_sceKernelAioCancelRequest(&single);
    assert(guest.states[0] == (ordered ? done : aborted));
    shim_sceKernelAioCancelRequests(&batch);
    assert(guest.states[0] == (ordered ? done : aborted) && guest.states[1] == aborted);
    assert(guest.result[0].state == ORBIS_KERNEL_AIO_STATE_COMPLETED && guest.result[0].returnValue == 7);
    if (!ordered) return 0;

    guest.req[1].result = 0;
    submit.rsi = 3;
    shim_sceKernelAioSubmitWriteCommands(&submit);
    single.rdi = guest.ids[0];
    shim_sceKernelAioWaitRequest(&single);
    assert(guest.states[0] == aborted && guest.result[2].returnValue == 7);

    ps4_aio_destroy();
    memset(guest.result, 0, sizeof(guest.result));
    guest.req[1].result = offsetof(TestGuest, result[1]);
    guest.req[1].fd = 42;
    single.rdi = 1;
    pthread_t thread;
    assert(!pthread_create(&thread, NULL, submit_thread, &submit));
    // Observe publication without a mutex or join providing an extra fence.
    int spins = 0;
    while (!__atomic_load_n(&guest.result[0].state, __ATOMIC_ACQUIRE)) {
        assert(++spins < 10000);
        usleep(100);
    }
    assert(guest.result[0].state == ORBIS_KERNEL_AIO_STATE_COMPLETED);
    assert(guest.result[0].returnValue == 7);
    pthread_mutex_lock(&gate);
    while (!blocked) pthread_cond_wait(&changed, &gate);
    shim_sceKernelAioCancelRequest(&single);
    assert(guest.states[0] == aborted);
    for (int i = 1; i < 3; ++i) {
        assert(guest.result[i].state == ORBIS_KERNEL_AIO_STATE_ABORTED);
        assert(guest.result[i].returnValue == -ECANCELED);
    }
    int before = calls;
    blocked = false;
    pthread_cond_signal(&changed);
    pthread_mutex_unlock(&gate);
    assert(!pthread_join(thread, NULL));
    shim_sceKernelAioPollRequest(&single);
    assert(guest.states[0] == aborted && guest.result[1].returnValue == -ECANCELED && calls == before);

    guest.req[1].fd = 0;
    submit.rsi = 510;
    shim_sceKernelAioSubmitReadCommandsMultiple(&submit);
    assert(!submit.rax && guest.ids[0] == 2 && guest.ids[509] == 511);
    before = calls;
    submit.rsi = 1;
    shim_sceKernelAioSubmitReadCommands(&submit);
    assert(submit.rax == 0x80020023u && calls == before);
    single.rdi = 17;
    shim_sceKernelAioDeleteRequest(&single);
    submit.rsi = 2;
    shim_sceKernelAioSubmitReadCommandsMultiple(&submit);
    assert(submit.rax == 0x80020023u && calls == before && guest.ids[0] == 2);
    submit.rsi = 1;
    shim_sceKernelAioSubmitReadCommands(&submit);
    assert(!submit.rax && guest.ids[0] == 17);
    shim_sceKernelAioDeleteRequests(&batch);
    submit.rsi = 2;
    shim_sceKernelAioSubmitReadCommandsMultiple(&submit);
    assert(!submit.rax && guest.ids[0] == 3 && guest.ids[1] == 17);
    return 0;
}
#endif
