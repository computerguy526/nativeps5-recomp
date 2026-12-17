// SPDX-License-Identifier: GPL-2.0-or-later
//
// Result publication order of an AIO request (kernel/aio/ps4_aio_publish.h, raycrash-2026-12-15 hypothesis 2).
// Ordered mode: a reader that acquire-loads a terminal state always sees the final returnValue. Default mode: the
// historical store order (state first) is kept, and the struct layout matches the guest's (returnValue +0, state +8).
// Built and run by pkg/runtime/mem_vm_darwin_test.go (TestAioPublishOrder).
#include "ps4_aio.h"
#include "ps4_aio_publish.h"
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define N 200000
static OrbisKernelAioResult res[N];
static volatile int g_go;

static void *writer(void *p) {
    bool ordered = p != NULL;
    while (!g_go) {
    }
    for (int i = 0; i < N; i++)
        ps4_aio_publish_result(&res[i].returnValue, &res[i].state, ORBIS_KERNEL_AIO_STATE_COMPLETED, 1000 + i, ordered);
    return NULL;
}

int main(void) {
    setvbuf(stdout, NULL, _IONBF, 0);
    int fail = 0;
    if (__builtin_offsetof(OrbisKernelAioResult, returnValue) != 0 ||
        __builtin_offsetof(OrbisKernelAioResult, state) != 8) {
        printf("FAIL layout\n");
        fail = 1;
    }
    // the env switch
    unsetenv("NPS5_AIO_ORDER");
    if (ps4_aio_order_enabled()) {
        printf("FAIL: order enabled by default\n");
        fail = 1;
    }

    // default mode keeps the historical order: with the state already set the value is the one just stored
    OrbisKernelAioResult one = {0};
    ps4_aio_publish_result(&one.returnValue, &one.state, ORBIS_KERNEL_AIO_STATE_ABORTED, -5, false);
    if (one.state != ORBIS_KERNEL_AIO_STATE_ABORTED || one.returnValue != -5) {
        printf("FAIL default publish\n");
        fail = 1;
    }

    // ordered mode, concurrent reader: terminal state implies final returnValue
    memset(res, 0, sizeof res);
    pthread_t t;
    pthread_create(&t, NULL, writer, (void *)1);
    g_go = 1;
    long seen = 0, bad = 0;
    for (int i = 0; i < N; i++) {
        while (__atomic_load_n(&res[i].state, __ATOMIC_ACQUIRE) != ORBIS_KERNEL_AIO_STATE_COMPLETED) {
        }
        seen++;
        if (res[i].returnValue != 1000 + i) bad++;
    }
    pthread_join(t, NULL);
    if (bad || seen != N) {
        printf("FAIL ordered: %ld of %ld results seen with a stale returnValue\n", bad, seen);
        fail = 1;
    }
    printf(fail ? "AIO FAIL\n" : "AIO OK\n");
    return fail;
}
