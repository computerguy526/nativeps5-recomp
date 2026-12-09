// Unit test of the guest argv block with NPS5_GUEST_ARGS (pkg/runtime/core/nps5_guest_args.h, recomp_setup_entry_args).
//   bash tools/guest_args_unit.sh
// The block is built here the way recomp_setup_entry_args builds it (program name at +0x120, host words, then the
// NPS5_GUEST_ARGS words, argv[argc] = NULL, int32 argc + u32 0 at +0, entry address at +0x110), on a plain 64 KiB buffer.
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "nps5_guest_args.h"

static int fails;
#define CHECK(c)                                                                                                       \
    do {                                                                                                               \
        if (!(c)) {                                                                                                    \
            fprintf(stderr, "FAIL %s:%d %s\n", __FILE__, __LINE__, #c);                                                \
            fails++;                                                                                                   \
        }                                                                                                              \
    } while (0)

enum { BLK = 0x10000 };
static const uint64_t ARGS = 0x7f0000000ULL; // guest address of the block (any value: only stored, never followed)
static const uint64_t ENTRY = 0x401000ULL;

static uint64_t u64(const uint8_t *b, uint64_t off) {
    uint64_t v;
    memcpy(&v, b + off, 8);
    return v;
}
static void put64(uint8_t *b, uint64_t off, uint64_t v) { memcpy(b + off, &v, 8); }
static const char *str_at(const uint8_t *b, uint64_t guest) { return (const char *)b + (guest - ARGS); }

// recomp_setup_entry_args on a buffer: host argv (argv[0] ignored unless /app0/...), then `extra` (NULL = unset).
static int build(uint8_t *b, int host_argc, const char **host_argv, const char *extra) {
    memset(b, 0xAB, BLK); // stale bytes: everything the block needs must be written
    uint64_t str = ARGS + 0x120;
    const char *p0 = "/app0/eboot.bin";
    if (host_argc > 0 && host_argv[0] && strncmp(host_argv[0], "/app0/", 6) == 0) p0 = host_argv[0];
    strncpy((char *)b + (str - ARGS), p0, 255);
    b[str - ARGS + 255] = 0;
    const uint64_t p0_addr = str;
    str += (strlen(p0) + 1 + 7) & ~7ULL;
    put64(b, 8, p0_addr);
    int argc = 1;
    for (int i = 1; i < host_argc && argc < 32; i++) {
        strncpy((char *)b + (str - ARGS), host_argv[i], 255);
        b[str - ARGS + 255] = 0;
        put64(b, 8 + 8 * (uint64_t)argc, str);
        str += (strlen(host_argv[i]) + 1 + 7) & ~7ULL;
        argc++;
    }
    if (extra && *extra) {
        uint64_t off = str - ARGS;
        argc = nps5_guest_args_append(b, ARGS, &off, argc, extra);
    }
    put64(b, 8 + 8 * (uint64_t)argc, 0);
    int32_t a32 = argc;
    memcpy(b, &a32, 4);
    memset(b + 4, 0, 4);
    put64(b, 0x110, ENTRY);
    return argc;
}

static uint8_t A[BLK], B[BLK];

int main(void) {
    const char *host1[] = {"/Applications/x/nps5-title"};

    // Unset and empty / blank: argc 1, the block byte-identical to the one without the feature.
    build(A, 1, host1, NULL);
    CHECK(build(B, 1, host1, "") == 1 && memcmp(A, B, BLK) == 0);
    CHECK(build(B, 1, host1, "   \t ") == 1 && memcmp(A, B, BLK) == 0);
    CHECK(u64(A, 0) == 1 && u64(A, 16) == 0 && strcmp(str_at(A, u64(A, 8)), "/app0/eboot.bin") == 0);
    CHECK(u64(A, 0x110) == ENTRY);

    // One word: argc 2 (the u64 getargc reads), argv[1] the word after the program name, NULL terminator, entry intact.
    CHECK(build(B, 1, host1, "-nofeature") == 2);
    CHECK(u64(B, 0) == 2);
    CHECK(strcmp(str_at(B, u64(B, 8)), "/app0/eboot.bin") == 0);
    CHECK(u64(B, 16) == ARGS + 0x130 && strcmp(str_at(B, u64(B, 16)), "-nofeature") == 0);
    CHECK(u64(B, 24) == 0);
    CHECK(u64(B, 0x110) == ENTRY);
    CHECK(memcmp(A + 0x120, B + 0x120, 16) == 0); // the program name did not move

    // Several words, spaces and tabs, leading / trailing blanks; strings 8-byte aligned, no overlap.
    CHECK(build(B, 1, host1, "  -nofeature\t-limit  60 ") == 4);
    CHECK(strcmp(str_at(B, u64(B, 16)), "-nofeature") == 0);
    CHECK(strcmp(str_at(B, u64(B, 24)), "-limit") == 0);
    CHECK(strcmp(str_at(B, u64(B, 32)), "60") == 0);
    CHECK(u64(B, 40) == 0);
    CHECK(u64(B, 24) == u64(B, 16) + 16 && u64(B, 32) == u64(B, 24) + 8); // 11 bytes -> 16, 7 bytes -> 8
    CHECK((u64(B, 16) & 7) == 0 && (u64(B, 24) & 7) == 0 && (u64(B, 32) & 7) == 0);

    // Host words come first, the env words after them.
    const char *host3[] = {"/Applications/x/nps5-title", "-hostword", "x"};
    CHECK(build(B, 3, host3, "plainword") == 4);
    CHECK(strcmp(str_at(B, u64(B, 16)), "-hostword") == 0 && strcmp(str_at(B, u64(B, 24)), "x") == 0);
    CHECK(strcmp(str_at(B, u64(B, 32)), "plainword") == 0 && u64(B, 40) == 0);

    // At most 32 words in all: argv[32] = NULL at +0x108 stays below the entry address at +0x110.
    char many[40 * 4 + 1] = {0};
    for (int i = 0; i < 40; i++)
        strcat(many, "-w ");
    CHECK(build(B, 1, host1, many) == 32);
    CHECK(u64(B, 0) == 32 && u64(B, 8 + 8 * 32) == 0 && u64(B, 0x110) == ENTRY);
    CHECK(strcmp(str_at(B, u64(B, 8 + 8 * 31)), "-w") == 0);

    // A word longer than 255 bytes is cut at 255 (as the host words are).
    char longw[301];
    memset(longw, 'a', 300);
    longw[300] = 0;
    CHECK(build(B, 1, host1, longw) == 2);
    CHECK(strlen(str_at(B, u64(B, 16))) == 255);

    // Strings never pass the end of the first 32 KiB: a nearly full string area takes no more words.
    memset(B, 0, BLK);
    uint64_t off = NPS5_GUEST_ARGS_STR_END - 8;
    CHECK(nps5_guest_args_append(B, ARGS, &off, 1, "abcdefgh") == 1 && off == NPS5_GUEST_ARGS_STR_END - 8);
    CHECK(nps5_guest_args_append(B, ARGS, &off, 1, "abcdefg") == 2 && off == NPS5_GUEST_ARGS_STR_END);
    CHECK(nps5_guest_args_append(B, ARGS, &off, 2, "a") == 2);
    // NULL inputs change nothing.
    off = 0x120;
    CHECK(nps5_guest_args_append(NULL, ARGS, &off, 1, "x") == 1 && nps5_guest_args_append(B, ARGS, NULL, 1, "x") == 1);
    CHECK(nps5_guest_args_append(B, ARGS, &off, 1, NULL) == 1 && off == 0x120);

    printf(fails ? "guest_args_unit: %d FAILED\n" : "guest_args_unit: ok\n", fails);
    return fails != 0;
}
