// End-to-end test program of [ryfog] (tools/ryfog_test.sh): a shader-request job factory shaped like the wrapped one (rdi = out
// job, rsi = request {names, count, capacity with bit 31 = not owned, key}, rdx = 0) whose list "move" takes an owned array over
// and copies a not-owned one, a builder that hands it owned requests (directly and through a function pointer) and then runs the
// request's destructor (frees an owned array that is still there), and made-up define names. The script wraps the factory with
// nps5_ryfog_calc_job and runs the program with the switch off and on (rule from the addresses this program prints), and checks:
// the jobs' lists (names in order), which path the move took (stolen / copied), what the destructor freed, that every request
// came back with its own words, and the stack canary around the calls.
#include "../ps5/src/ps5test.h"
#include <stdint.h>

typedef struct Req {
    const char **ptr;
    uint32_t count, cap, key, pad;
    void *owner;
} Req;
typedef struct Job {
    const char *names[64];
    uint32_t n, key;
    const char **stolen; // the request's array when it was taken over
} Job;

static const char s_def[] = "GFX_DEFERRED_COMPUTE", s_noin[] = "TEST_NO_INDOOR", s_nowave[] = "TEST_NO_WAVE",
                  s_cust[] = "TEST_CUSTOM", s_custsw[] = "TEST_CUSTOM_SW", s_cells[] = "TEST_CELLS",
                  s_portal[] = "TEST_PORTAL", s_fog[] = "TEST_FOG_ONLY", s_cloud[] = "TEST_CLOUD_PASS";

static long g_stolen, g_copied, g_freed, g_badfree;
static const char *g_pool[8][16]; // the "heap" the builder's owned arrays come from

// the factory (wrapped by the script): moves the request's list into the job like the title's list move constructor
T_NOINLINE void calc_job(Job *out, Req *req, void *zero) {
    if (zero) {
        out->n = 0xffff;
        return;
    }
    out->key = req->key;
    out->n = req->count;
    out->stolen = 0;
    if ((int32_t)req->cap >= 0) { // owned: take it over, the request is left empty
        for (uint32_t i = 0; i < req->count && i < 64; i++)
            out->names[i] = req->ptr[i];
        out->stolen = req->ptr;
        req->ptr = 0;
        req->count = 0;
        g_stolen++;
    } else { // not owned: copy
        for (uint32_t i = 0; i < req->count && i < 64; i++)
            out->names[i] = req->ptr[i];
        g_copied++;
    }
}
void (*volatile g_factory)(Job *, Req *, void *) = calc_job;

static void destroy(Req *r, const char **orig) {
    if (r->ptr && (int32_t)r->cap >= 0) {
        if (r->ptr == orig)
            g_freed++;
        else
            g_badfree++;
    }
    r->ptr = 0;
    r->count = 0;
}

static void print_job(const char *label, const Job *j) {
    uint64_t h = T_FNV0;
    t_str(label);
    t_str("=");
    for (uint32_t i = 0; i < j->n && i < 64; i++) {
        if (i) t_str(",");
        t_str(j->names[i]);
        h = t_fnv(h, j->names[i], 1);
    }
    t_str("\n");
}

static int run(int slot, const char **names, uint32_t n, uint32_t key, int via_ptr, Job *job) {
    const char **a = g_pool[slot];
    for (uint32_t i = 0; i < n; i++)
        a[i] = names[i];
    Req r = {a, n, n, key, 0, (void *)0x1234};
    volatile uint64_t canary[4] = {0x1111, 0x2222, 0x3333, 0x4444};
    if (via_ptr)
        g_factory(job, &r, 0);
    else
        calc_job(job, &r, 0);
    int ok = canary[0] == 0x1111 && canary[1] == 0x2222 && canary[2] == 0x3333 && canary[3] == 0x4444 && r.key == key &&
             r.owner == (void *)0x1234;
    // the request is either empty (taken over) or exactly as it was (copied / restored by the shim)
    const int restored = r.ptr == a && r.count == n && r.cap == n;
    const int emptied = r.ptr == 0 && r.count == 0 && r.cap == n && job->stolen == a;
    destroy(&r, a);
    return ok && (restored || emptied);
}

int main(void) {
    t_hex("addr_cust", (uint64_t)(uintptr_t)s_cust);
    t_hex("addr_cells", (uint64_t)(uintptr_t)s_cells);
    t_hex("addr_portal", (uint64_t)(uintptr_t)s_portal);
    // a mode-0 style list (family names scattered), a reference-form list, a list without any family name
    const char *m0[] = {s_def, s_noin, s_nowave, s_cust, s_custsw, s_portal, s_fog};
    const char *ref[] = {s_def, s_noin, s_cust, s_cells, s_portal, s_cloud};
    const char *none[] = {s_noin, s_def, s_fog};
    Job j1, j2, j3, j4;
    int ok = run(0, m0, 7, 0x11, 0, &j1);
    ok &= run(1, m0, 7, 0x12, 1, &j2);
    ok &= run(2, ref, 6, 0x13, 0, &j3);
    ok &= run(3, none, 3, 0x14, 1, &j4);
    print_job("job1", &j1);
    print_job("job2", &j2);
    print_job("job3", &j3);
    print_job("job4", &j4);
    t_dec("keys", (long long)(j1.key + j2.key + j3.key + j4.key));
    t_dec("stolen", g_stolen);
    t_dec("copied", g_copied);
    t_dec("freed", g_freed);
    t_dec("badfree", g_badfree);
    t_dec("requests_ok", ok);
    t_str("result=DONE\n");
    return 0;
}
