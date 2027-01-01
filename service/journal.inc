// SPDX-License-Identifier: GPL-2.0-only
// Included by checkpoint.c. Each slot is independently recoverable: a base
// RAM clone, a bounded sequence of page replacements, and the matching disk
// clone. The signed state authenticates the frame lengths and hashes, the
// final RAM digest tree, disk hashes, kernel globals and relocation map.
struct batch {
    bool incremental, background;
    unsigned count;
    struct cut cut;
#ifdef KOTUX_TESTING
    Digest audit;
    bool compare;
#endif
};

static int clone_slot(int from, const char *suffix, const char *to, size_t size) {
    char src[PATH_MAX];
    path(src, from, suffix);
    int fd = exact(src, size, O_RDONLY);
    if (fd < 0) return -1;
    int rc = clone_fd(fd, to);
    close(fd);
    return rc;
}

#ifdef KOTUX_TESTING
// Read back what the next start would see, independently of the page digests.
static int audit_file(const char *set, size_t bytes, Digest result) {
    struct part_file files = part_set(set, bytes, O_RDONLY);
    unsigned char *buf = malloc(BLOCK);
    CC_SHA256_CTX ctx;
    CC_SHA256_Init(&ctx);
    int rc = buf ? 0 : -1;
    for (size_t at = 0; !rc && at < bytes; at += BLOCK) {
        rc = part_io(&files, buf, BLOCK, at, false);
        if (!rc) CC_SHA256_Update(&ctx, buf, BLOCK);
    }
    CC_SHA256_Final(result, &ctx);
    part_close(&files);
    free(buf);
    return rc;
}
// CommonCrypto takes a 32-bit byte count. A full 4 GiB one-shot call
// would hash the empty string on both sides of the journal audit.
static void audit_digest(const unsigned char *memory, size_t bytes, Digest result) {
    CC_SHA256_CTX ctx;
    CC_SHA256_Init(&ctx);
    while (bytes) {
        CC_LONG chunk = bytes > BLOCK ? BLOCK : (CC_LONG)bytes;
        CC_SHA256_Update(&ctx, memory, chunk);
        memory += chunk;
        bytes -= chunk;
    }
    CC_SHA256_Final(result, &ctx);
}
#endif

// A clone can be cut into smaller windows, but nothing joins several files into
// one without copying all pages.
static int transfer_parts(struct part_file from, struct part_file to) {
    return from.part % to.part ? copy_parts(&from, &to) : clone_parts(&from, &to);
}

static bool room_for_copy(int slot, size_t size) {
    const struct part_file base = part_set(slot_set(slot), size, O_RDONLY);
    struct statfs fs;
    return !fstatfs(store.lock, &fs) &&
        (uint64_t)fs.f_bavail * fs.f_bsize > part_blocks(&base) * 512 + 1024 * (uint64_t)BLOCK;
}

static int sync_live(void) {
    return msync(kotux_ram, kotux_ram_bytes(), MS_SYNC) || flush_live() ? -1 : 0;
}

// Both processes must always map the same working files. The tracker has
// already rotated its maps. An ordinary save only copies the changed pages.
// If they don't fit, or the tracker can't tell them, freeze a clone. Only an
// immutable cut is read after release.
static int capture_ram(int slot, struct record *r, struct batch *b) {
    size_t bytes = ram_bytes(r);
    unsigned stride = getpagesize();
    if (stride < PAGE || stride % PAGE || BLOCK % stride) return fail(EINVAL);
    const struct record *last = store.last;
    struct cut *cut = &b->cut;
#ifdef KOTUX_TESTING
    if (getenv("KOTUX_AUDIT")) {
        b->compare = true;
        audit_digest(kotux_ram, bytes, b->audit);
    }
    if (last && getenv("KOTUX_SHORT_JOURNAL") && last->frames >= 3) store.force_full = true;
#endif
    b->incremental = last && !store.force_full && !store.failed && !pressure &&
        last->frames < MAX_FRAMES && last->entries < MAX_ENTRIES;
    const bool audit = cut->tracked && tracker.mode == VERIFY;
    if (cut->tracked && pack.ready && pack_fits(candidate_bytes(r))) {
        record_phase(KOTUX_RAM_CLONE, 0);
        pack_ram(r, cut);
        if (b->background && !audit) return 0;
    }
#ifdef KOTUX_TESTING
    // As a CPU that parks late may do: write to a page that nobody has touched before the cut.
    if (getenv("KOTUX_LATE_WRITE")) {
        for (char *page = kotux_ram; page < (char *)kotux_ram + bytes; page += PAGE)
            if (!memcmp(page, "a page to write to late:", 24)) page[24]++;
        if (b->compare) audit_digest(kotux_ram, bytes, b->audit);
    }
#endif
    // A suspended or squeezed guest needs clean pages that the OS can drop.
    // Its RAM is flushed in any case, and then a clone is a free new base.
    record_phase(KOTUX_RAM_SYNC, 0);
    if (sync_live()) return -1;
    cut->cloned = !cut->packed || !b->background;
    struct part_file live = part_set("working", bytes, O_RDONLY);
    cut->ram = part_set(cut->cloned ? slot_set(slot) : "verify", bytes, O_RDONLY);
    if (audit) cut->audit = cut->ram.set;
    record_phase(KOTUX_RAM_CLONE, 0);
    if (clone_parts(&live, &cut->ram)) return -1;
    // The hashes must describe the clone, because it can become the base, or live
    // RAM after a restore. A CPU that was slow to fall asleep can have written to its
    // stack after the cut. So look at such pages too, and read all of them from the clone.
    if (cut->cloned && cut->tracked && late_writes()) cut->packed = false;
    return 0;
}

static void close_cut(struct batch *b) {
    struct cut *cut = &b->cut;
    part_close(&cut->ram);
    if (pack.size) pack_reset(b->background && store.idle <= 4);
    if (cut->audit && !cut->cloned) (void)unlink_parts(cut->audit);
    cut->audit = NULL;
    cut->packed = false;
}

// A full journal frame can exceed 16 MiB. Keep only a small window of
// entries in memory on both publication and replay, including on export.
#define WINDOW_ENTRIES 32
static int stream_frame(struct cut *cut, int fd, size_t offset, struct record *r, struct frame *frame) {
    struct entry *entries = malloc(WINDOW_ENTRIES * sizeof *entries);
    if (!entries) return -1;
    CC_SHA256_CTX ctx;
    CC_SHA256_Init(&ctx);
    unsigned count = 0, used = 0, packed = 0;
    int rc = -1;
    for (unsigned i = 0; i < ram_bytes(r) / PAGE; i++) {
        unsigned at = packed;
        if (cut->packed && TEST(tracker.candidates, i)) packed++;
        if (!TEST(r->dirty, i)) continue;
        if (count == frame->count) { errno = EIO; goto done; }
        struct entry *e = &entries[used++];
        e->page = i;
        memcpy(e->before, previous_hashes.pages[i], sizeof e->before);
        if (cut_read(cut, e->data, PAGE, (off_t)at * PAGE, (off_t)i * PAGE)) goto done;
        if (++count == frame->count || used == WINDOW_ENTRIES) {
            size_t length = used * sizeof *entries;
            CC_SHA256_Update(&ctx, entries, (CC_LONG)length);
            if (full_io(fd, entries, length, offset, true)) goto done;
            offset += length;
            used = 0;
        }
    }
    if (count != frame->count) { errno = EIO; goto done; }
    CC_SHA256_Final(frame->hash, &ctx);
    rc = 0;
done:
    free(entries);
    return rc;
}

static int append_frame(int slot, struct record *r, struct cut *cut, unsigned n, bool keep) {
    struct record *last = store.last;
    r->frames = last->frames;
    memcpy(r->journal, last->journal, sizeof last->journal);
    struct frame *frame = &r->journal[r->frames++];
    frame->count = n;
    r->entries = last->entries + n;
    size_t offset = last->entries * sizeof(struct entry);

    // Appending to a new clone keeps failed writes and compaction entirely
    // outside both published recovery points.
    char file[PATH_MAX];
    path(file, slot, "journal");
    if (last->frames) {
        if (clone_slot(store.slot, "journal", file, offset)) return -1;
    } else if (unlink(file) && errno != ENOENT) return -1;
    int fd = open(file, O_WRONLY | O_NOFOLLOW | (last->frames ? 0 : O_CREAT | O_EXCL), 0600);
    if (fd < 0) return -1;
    uncached(fd);
    int rc = stream_frame(cut, fd, offset, r, frame) || inject("journal") || durable(fd);
    close(fd);
    if (rc) return -1;

    // The frame is complete, so a full cut can give way to the previous base. The one of
    // a suspend can still be of use, see clean.inc. If this fails, the save needs none of it.
    part_close(&cut->ram);
    store.cloned = keep && cut->cloned && !move_parts(slot_set(slot), CLEAN, ram_bytes(r));
    const struct part_file base = part_set(slot_set(slot), ram_bytes(r), O_RDONLY);
    return transfer_parts(part_set(slot_set(store.slot), ram_bytes(r), O_RDONLY), base) || sync_parts(&base) ? -1 : 0;
}

// Never replay into a published file. Only authenticated frame boundaries
// determine allocations and offsets. Verify the entire result before resume.
static int replay(int slot, const struct record *r, struct part_file *out, bool copy) {
    struct part_file base = part_set(slot_set(slot), ram_bytes(r), O_RDONLY);
    if (copy ? copy_parts(&base, out) : transfer_parts(base, *out)) return -1;
    out->cached = true; // single pages follow, in any order
    char file[PATH_MAX];
    path(file, slot, "journal");
    int fd = -1, rc = -1;
    struct entry *buf = NULL;
    if (r->frames) {
        fd = exact(file, r->entries * sizeof(struct entry), O_RDONLY);
        if (fd < 0) return -1;
        buf = malloc(WINDOW_ENTRIES * sizeof *buf);
        if (!buf) goto done;
    }
    unsigned read_count = 0;
    for (unsigned j = 0; j < r->frames; j++) {
        const struct frame *f = &r->journal[j];
        if (f->count > MAX_BATCH || f->count > r->entries - read_count) {
            errno = EBADMSG; goto done;
        }
        CC_SHA256_CTX ctx;
        CC_SHA256_Init(&ctx);
        Digest digest;
        unsigned remaining = f->count;
        while (remaining) {
            unsigned n = remaining < WINDOW_ENTRIES ? remaining : WINDOW_ENTRIES;
            size_t length = n * sizeof *buf;
            if (full_io(fd, buf, length, read_count * sizeof *buf, false)) goto done;
            CC_SHA256_Update(&ctx, buf, (CC_LONG)length);
            for (unsigned k = 0; k < n; k++) {
                if (buf[k].page >= ram_bytes(r) / PAGE) { errno = EBADMSG; goto done; }
                // Authenticate even base pages overwritten by the journal.
                unsigned char previous[PAGE];
                off_t offset = (off_t)buf[k].page * PAGE;
                if (part_io(out, previous, PAGE, offset, false)) goto done;
                CC_SHA256(previous, PAGE, digest);
                if (memcmp(digest, buf[k].before, sizeof digest)) { errno = EBADMSG; goto done; }
                if (part_io(out, buf[k].data, PAGE, offset, true)) goto done;
            }
            remaining -= n;
            read_count += n;
        }
        // Only this unpublished clone was modified. Never accept it until
        // every byte applied from the frame has authenticated.
        CC_SHA256_Final(digest, &ctx);
        if (memcmp(digest, f->hash, sizeof digest)) { errno = EBADMSG; goto done; }
    }
    if (read_count != r->entries) { errno = EBADMSG; goto done; }
    rc = 0;
done:
    free(buf);
    if (fd >= 0) close(fd);
    part_close(out);
    out->cached = false;
    return rc;
}

static int materialize(int slot, const struct record *r, struct part_file to) {
    return replay(slot, r, &to, false) || sync_parts(&to) ? -1 : 0;
}

#include "base-ahead.inc"

// Too many changes for the journal: build a new base from the previous
// generation and the packed pages. If that one still shares extents with
// live RAM, as after a clone, write the new base out in full. The guest
// then overwrites its files in place again instead of scattering it. This can
// write all of guest RAM, so wait until the guest is quiet: a busy one soon
// needs another clone, which makes the copy worthless. Also wait until 20 seconds
// have passed without another clone, and a minute since the last time.
static int write_base(int slot, struct record *r, struct cut *cut, bool *shared) {
    struct part_file base = part_set(slot_set(slot), ram_bytes(r), O_RDWR);
    const uint64_t now = RAW_NOW();
    bool copy = *shared && store.idle > 4 && now >= store.rewrite;
#ifdef KOTUX_TESTING
    if (getenv("KOTUX_REWRITE")) copy = *shared;
#endif
    copy = copy && room_for_copy(store.slot, ram_bytes(r)) && !replay(store.slot, store.last, &base, true);
    if (copy) store.rewrite = now + 60 * SECOND;
    else if (replay(store.slot, store.last, &base, false)) return -1;
    unsigned char *buf = malloc(BLOCK);
    int rc = buf ? 0 : -1;
    const unsigned pages = ram_bytes(r) / PAGE;
    unsigned packed = 0;
#ifdef KOTUX_BASE_ADVICE
    unsigned advised_until = 0;
    base.cached = scattered_base(r->dirty, pages, getpagesize());
#endif
    for (unsigned i = 0; !rc && i < pages;) {
        if (!TEST(r->dirty, i)) {
            if (TEST(tracker.candidates, i)) packed++;
            i++;
            continue;
        }
        // Changed pages are always candidates, so a run is contiguous in both.
        unsigned start = i;
        do { i++; } while (i < pages && i - start < BLOCK/PAGE && TEST(r->dirty, i));
#ifdef KOTUX_BASE_ADVICE
        if (base.cached && start >= advised_until) {
            const unsigned first = start - start % (BLOCK / PAGE);
            advised_until = first + BLOCK / PAGE;
            if (advise_base(&base, r->dirty, first)) { rc = -1; break; }
        }
#endif
        size_t n = (size_t)(i - start) * PAGE;
        if (cut_read(cut, buf, n, (off_t)packed * PAGE, (off_t)start * PAGE) ||
            part_io(&base, buf, n, (off_t)start * PAGE, true)) rc = -1;
        packed += i - start;
    }
    free(buf);
    part_close(&base);
    base.cached = false;
    if (rc || inject("base") || sync_parts(&base)) return -1;
    char file[PATH_MAX];
    path(file, slot, "journal");
    if (unlink(file) && errno != ENOENT) return -1;
    if (copy) *shared = false;
    return 0;
}

#ifdef KOTUX_TESTING
static int audit_ram(int slot, struct record *r, struct batch *b) {
    if (b->compare) {
        // Compare the replayed bytes with the frozen guest.
        Digest sum;
        if (materialize(slot, r, part_set("audit", ram_bytes(r), O_RDWR)) ||
            audit_file("audit", ram_bytes(r), sum) || unlink_parts("audit")) return -1;
        if (memcmp(sum, b->audit, sizeof sum)) return fail(EBADMSG);
        fprintf(stderr, "audit generation=%llu frames=%u candidates=%u changed=%llu\n",
                r->generation, r->frames, b->count, kotux_changed());
    }
    return 0;
}
#endif
