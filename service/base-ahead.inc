// SPDX-License-Identifier: GPL-2.0-only
// Included by journal.inc. A small write to a clone can first have to read
// the rest of the host page. Keep large sequential writes out of the cache.
#if TARGET_OS_OSX && defined(F_RDADVISEV) && READ_ADVISE_RANGES_MAX >= 64
#define KOTUX_BASE_ADVICE 1

// Count runs of dirty guest pages in the cut. Include the previous word's
// high bit so a run across a word boundary still counts just once.
static bool scattered_base(const unsigned char *dirty, unsigned pages, unsigned host_page) {
    if (host_page != 4 * PAGE) return false;
    unsigned runs = 0, changed = 0;
    uint64_t carry = 0;
    for (unsigned i = 0; i < pages / 64; i++) {
        uint64_t word;
        memcpy(&word, dirty + i * sizeof word, sizeof word);
        runs += __builtin_popcountll(word & ~((word << 1) | carry));
        changed += __builtin_popcountll(word);
        carry = word >> 63;
    }
    return runs >= 1024 && changed <= 4 * runs;
}

// All RAM files have MiB-aligned windows. In the current MiB ask only for
// the partially changed 16 KiB pages, coalescing adjacent ranges.
static int advise_base(struct part_file *base, const unsigned char *dirty, unsigned first) {
    struct radvisory ranges[BLOCK / (4 * PAGE)];
    unsigned count = 0, partial = 0;
    for (unsigned i = first; i < first + BLOCK / PAGE; i += 4) {
        unsigned mask = (dirty[i / 8] >> (i % 8)) & 15;
        if (!mask || mask == 15) continue;
        partial++;
        off_t at = (off_t)i * PAGE;
        if (count && ranges[count-1].ra_offset + ranges[count-1].ra_count == at)
            ranges[count-1].ra_count += 4 * PAGE;
        else
            ranges[count++] = (struct radvisory){.ra_offset = at, .ra_count = 4 * PAGE};
    }
    if (partial < 4) return 0;
    int fd = part_fd(base, (off_t)first * PAGE);
    if (fd < 0) return -1;
    struct radvisoryv hint = {.rav_count = count, .rav_ranges = ranges};
    int saved = errno;
    if (fcntl(fd, F_RDADVISEV, &hint)) {
        // An older host or filesystem can reject this optional operation.
        uncached(fd);
        base->cached = false;
    }
    errno = saved;
    return 0;
}
#endif
