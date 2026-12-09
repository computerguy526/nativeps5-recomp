// nps5_guest_args.h: extra guest argv words (NPS5_GUEST_ARGS), header-only so tests/guestargs can run it on a plain buffer.
//
// recomp_setup_entry_args lays out the guest argument block at args_addr: int32 argc, u32 0, u64 argv[] (guest addresses),
// argv[argc] = NULL, entry address at +0x110, strings from +0x120 (8-byte aligned). NPS5_GUEST_ARGS="-a -b" appends the words
// after the host words (a title profile env row, e.g. a Snowdrop command line option). Unset or empty = nothing appended, the
// block stays byte-identical to the one written before this existed.
#ifndef NPS5_GUEST_ARGS_H
#define NPS5_GUEST_ARGS_H

#include <stdint.h>
#include <string.h>

#define NPS5_GUEST_ARGC_MAX 32 // recomp_setup_entry_args' vector limit: argv[32] = NULL at +0x108, entry at +0x110
#define NPS5_GUEST_ARG_LEN_MAX 255 // a longer word is cut (as the host words are)
#define NPS5_GUEST_ARGS_STR_END 0x8000 // strings stay in the first 32 KiB of the 64 KiB argument block

// Appends the words of `words` (separated by spaces or tabs) to the argv vector of the block at host pointer `blk` (= guest
// address args_addr): argv[i] at blk + 8 + 8*i gets args_addr + the string's offset. *str_off is the next free string offset
// inside the block; it advances 8-byte aligned like the host words. Stops at NPS5_GUEST_ARGC_MAX words in total or when a
// string would end past NPS5_GUEST_ARGS_STR_END. Writes argv entries and strings only (the caller writes argv[argc] = NULL
// and argc). Returns the new argc.
static inline int nps5_guest_args_append(uint8_t *blk, uint64_t args_addr, uint64_t *str_off, int argc,
                                         const char *words) {
    if (!blk || !str_off || !words) return argc;
    const char *p = words;
    while (argc < NPS5_GUEST_ARGC_MAX) {
        while (*p == ' ' || *p == '\t')
            p++;
        if (!*p) break;
        const char *e = p;
        while (*e && *e != ' ' && *e != '\t')
            e++;
        size_t n = (size_t)(e - p);
        if (n > NPS5_GUEST_ARG_LEN_MAX) n = NPS5_GUEST_ARG_LEN_MAX;
        const uint64_t off = *str_off;
        if (off + n + 1 > NPS5_GUEST_ARGS_STR_END) break;
        memcpy(blk + off, p, n);
        blk[off + n] = 0;
        uint64_t a = args_addr + off;
        memcpy(blk + 8 + 8 * (uint64_t)argc, &a, 8);
        argc++;
        *str_off = off + ((n + 1 + 7) & ~7ULL);
        p = e;
    }
    return argc;
}

#endif
