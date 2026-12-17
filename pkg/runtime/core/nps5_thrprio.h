// Guest thread priority -> host scheduling class (NPS5_THREAD_PRIO, kernel/threading/ps4_threading.c). Pure logic.
//
// The console's scheduler runs the game's audio and frame threads ahead of its worker pool because the game gives them
// a better priority (a lower number: 256 is the best, 767 the worst, 700 the default). Without this every guest thread
// has one host class, so on a Mac with fewer free cores than the game has runnable threads the audio thread waits its
// turn behind the workers. The map keeps the ORDER the game asked for; it does not invent one:
//   better than the default by at least `top_gap`  -> user-interactive (the game's top tier: its audio threads)
//   better than the default by at least `hi_gap`   -> user-interactive, one step below the top tier
//   the default, or within the gaps                -> unchanged (user-initiated, as before)
//   worse than the default by at least `lo_gap`    -> user-initiated with a lowered relative priority (still P cores)
// plus name lists for threads whose game priority says nothing (ui_names -> user-interactive, low_names -> lowered).
#ifndef NPS5_THRPRIO_H
#define NPS5_THRPRIO_H
#include <string.h>

enum { NPS5_TP_KEEP = 0, NPS5_TP_INTERACTIVE = 1, NPS5_TP_LOWERED = 2 };

typedef struct {
    int def_prio; // 700
    int hi_gap; // 0 = the priority number never raises a thread
    int top_gap; // raised threads at least this far above the default are the top tier (0 = one tier)
    int lo_gap; // 0 = the priority number never lowers a thread
    int lo_rel; // relative priority of lowered threads inside user-initiated, -1 .. -15
    char ui_names[160]; // comma list of substrings
    char low_names[160];
} nps5_thrprio_cfg;

typedef struct {
    int cls; // NPS5_TP_*
    int rel; // relative priority inside the class (0 or negative)
} nps5_thrprio_out;

static inline int nps5_thrprio_name_in(const char *list, const char *name) {
    if (!name || !name[0]) return 0;
    const char *p = list;
    while (*p) {
        const char *e = strchr(p, ',');
        size_t n = e ? (size_t)(e - p) : strlen(p);
        if (n > 0 && n < 64) {
            char tok[64];
            memcpy(tok, p, n);
            tok[n] = 0;
            if (strstr(name, tok)) return 1;
        }
        if (!e) break;
        p = e + 1;
    }
    return 0;
}

static inline nps5_thrprio_out nps5_thrprio_map(const nps5_thrprio_cfg *c, int guest_prio, const char *name) {
    nps5_thrprio_out o = {NPS5_TP_KEEP, 0};
    if (nps5_thrprio_name_in(c->ui_names, name)) {
        o.cls = NPS5_TP_INTERACTIVE;
        return o;
    }
    if (nps5_thrprio_name_in(c->low_names, name)) {
        o.cls = NPS5_TP_LOWERED;
        o.rel = c->lo_rel;
        return o;
    }
    if (guest_prio < 256 || guest_prio > 767) return o; // not a priority the console accepts: leave the thread alone
    if (c->hi_gap > 0 && guest_prio <= c->def_prio - c->hi_gap) {
        o.cls = NPS5_TP_INTERACTIVE;
        if (c->top_gap > c->hi_gap && guest_prio > c->def_prio - c->top_gap) o.rel = -1;
    } else if (c->lo_gap > 0 && guest_prio >= c->def_prio + c->lo_gap) {
        o.cls = NPS5_TP_LOWERED;
        o.rel = c->lo_rel;
    }
    return o;
}
#endif
