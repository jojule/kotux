// SPDX-License-Identifier: GPL-2.0-only
// Check the write gate and the exact file ranges without relying on disk timing.
#include <TargetConditionals.h>
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#if TARGET_OS_OSX && defined(F_RDADVISEV) && READ_ADVISE_RANGES_MAX >= 64
#define PAGE 4096u
#define BLOCK (1u << 20)
#define SET(bits,i) ((bits)[(i) >> 3] |= 1 << ((i) & 7))
struct part_file { bool cached; };
static bool missing, rejected, reset;
static unsigned calls, count;
static off_t opened;
static struct radvisory ranges[READ_ADVISE_RANGES_MAX];

static int part_fd(struct part_file *f, off_t offset) {
    assert(f->cached);
    opened = offset;
    if (missing) { errno = EIO; return -1; }
    return 7;
}

static void uncached(int fd) {
    assert(fd == 7);
    reset = true;
}

static int advise(int fd, int command, struct radvisoryv *hint) {
    assert(fd == 7 && command == F_RDADVISEV && !hint->rav_flags);
    assert(hint->rav_count && hint->rav_count <= READ_ADVISE_RANGES_MAX);
    calls++;
    count = hint->rav_count;
    memcpy(ranges, hint->rav_ranges, count * sizeof *ranges);
    if (rejected) { errno = ENOTSUP; return -1; }
    return 0;
}
#define fcntl advise
#include "base-ahead.inc"
#undef fcntl

static void gate(void) {
    enum { PAGES = 16384 };
    unsigned char buf[1 + PAGES/8] = {0}, *dirty = buf + 1;
    // 1,022 isolated pages and one run spanning two bitmap words.
    for (unsigned i = 0; i < 1022; i++) SET(dirty, 2*i);
    SET(dirty, 4095);
    SET(dirty, 4096);
    assert(!scattered_base(dirty, PAGES, 4*PAGE));
    SET(dirty, PAGES-1);
    assert(scattered_base(dirty, PAGES, 4*PAGE));
    assert(!scattered_base(dirty, PAGES, PAGE));

    // Exactly four pages per run, then one more page in the first run.
    memset(dirty, 0, PAGES/8);
    memset(dirty, 0x0f, 1024);
    assert(scattered_base(dirty, PAGES, 4*PAGE));
    SET(dirty, 4);
    assert(!scattered_base(dirty, PAGES, 4*PAGE));
    memset(dirty, 0xff, PAGES/8);
    assert(!scattered_base(dirty, PAGES, 4*PAGE));
}

static void windows(void) {
    enum { PAGES = 1 << 20, FIRST = PAGES - BLOCK/PAGE };
    static unsigned char dirty[PAGES/8];
    struct part_file f = {.cached = true};
    SET(dirty, FIRST-1); // previous window
    SET(dirty, FIRST);
    SET(dirty, FIRST+3);
    SET(dirty, FIRST+5);
    for (unsigned i = FIRST+8; i < FIRST+12; i++) SET(dirty, i); // fully changed
    SET(dirty, FIRST+16);
    // Three partially changed host pages, below the minimum for advice.
    assert(!advise_base(&f, dirty, FIRST) && !calls);

    SET(dirty, PAGES-1);
    assert(!advise_base(&f, dirty, FIRST) && calls == 1 && count == 3);
    assert(opened == (off_t)FIRST * PAGE);
    assert(ranges[0].ra_offset == opened && ranges[0].ra_count == 8*PAGE);
    assert(ranges[1].ra_offset == opened + 16*PAGE && ranges[1].ra_count == 4*PAGE);
    assert(ranges[2].ra_offset == (off_t)(PAGES-4)*PAGE && ranges[2].ra_count == 4*PAGE);
    assert(f.cached && !reset);

    // An open failure still fails the save. Unsupported advice disables only the hint path.
    missing = true;
    assert(advise_base(&f, dirty, FIRST) == -1 && errno == EIO && calls == 1);
    missing = false;
    rejected = true;
    errno = 0;
    assert(!advise_base(&f, dirty, FIRST) && !errno && calls == 2 && reset && !f.cached);
}
#endif

int main(void) {
#ifdef KOTUX_BASE_ADVICE
    gate();
    windows();
    puts("PASS scattered RAM writes and partial-page read-ahead");
#else
    puts("SKIP scattered RAM writes (no vectored read-ahead)");
#endif
    return 0;
}
