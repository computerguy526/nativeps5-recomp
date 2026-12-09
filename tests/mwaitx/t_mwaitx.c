// End-to-end test program of -mwaitx-pause (tools/mwaitx_test.sh): a spin-wait shaped like the console code that uses
// AMD MONITORX/MWAITX (arm a monitor on a counter, re-check it, MWAITX with the timer bit and a limit in EBX, re-check,
// loop). Here the "other agent" that brings the counter to zero is the loop itself, so the number of waits is known.
// Without the flag the translator cannot decode MONITORX and the first wait stops the program; with it the loop runs.
#include "../ps5/src/ps5test.h"
#include <stdint.h>

static inline void monitorx(const volatile void *p) {
    __asm__ volatile(".byte 0x0f, 0x01, 0xfa" ::"a"(p), "c"(0), "d"(0) : "memory");
}
static inline void mwaitx(uint32_t limit) {
    __asm__ volatile(".byte 0x0f, 0x01, 0xfb" ::"a"(0), "b"(limit), "c"(2) : "memory");
}

static volatile int g_counter = 5;
static volatile uint64_t g_keep = 0x1122334455667788ULL;

__attribute__((noinline)) long wait_for_zero(volatile int *c) {
    long waits = 0;
    for (;;) {
        monitorx(c);
        if (*c == 0) break;
        mwaitx(1000);
        waits++;
        (*c)--;
    }
    return waits;
}

int main(void) {
    const uint64_t before = g_keep;
    const long waits = wait_for_zero(&g_counter);
    t_dec("waits", waits);
    t_dec("counter", g_counter);
    t_dec("kept", g_keep == before);
    t_str("result=DONE\n");
    return 0;
}
