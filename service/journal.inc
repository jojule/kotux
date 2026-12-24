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
    int fd = exact(src, size);
    if (fd < 0) return -1;
    int rc = clone_fd(fd, to);
    close(fd);
    return rc;
}

#ifdef KOTUX_TESTING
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

// Write the file out again, so that the copy shares no extents with it.
static int copy_slot(int from, const char *to, size_t size) {
    char src[PATH_MAX];
    path(src, from, "ram");
    int in = exact(src, size), out = -1, rc = -1;
    if (in < 0) return -1;
    unsigned char *buf = malloc(BLOCK);
    if (!buf || (unlink(to) && errno != ENOENT)) goto done;
    out = open(to, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW, 0600);
    if (out < 0 || ftruncate(out, size)) goto done;
    uncached(out);
    for (off_t at = 0; at < (off_t)size;) {
        at = lseek(in, at, SEEK_DATA);
        if (at < 0 && errno == ENXIO) break;
        off_t end = at < 0 ? -1 : lseek(in, at, SEEK_HOLE);
        if (end < 0) goto done;
        while (at < end) {
            size_t n = end - at < BLOCK ? end - at : BLOCK;
            if (full_io(in, buf, n, at, false) || full_io(out, buf, n, at, true)) goto done;
            at += n;
        }
    }
    rc = 0;
done: {
    int error = errno;
    free(buf);
    if (out >= 0) close(out);
    close(in);
    errno = error;
    return rc;
}
}

// Does a base consist of many small extents, on average below 128 KiB? A
// clone would hand that to working.ram, where the guest then runs on it.
static bool worn_slot(int slot, size_t size) {
    char file[PATH_MAX];
    path(file, slot, "ram");
    int fd = exact(file, size);
    if (fd < 0) return false;
    struct stat st;
    long left = fstat(fd, &st) ? LONG_MAX : st.st_blocks / 256 + 1024;
    off_t at = 0, next = -1;
    while (left > 0 && at < (off_t)size) {
        struct log2phys map = {.l2p_contigbytes = size - at, .l2p_devoffset = at};
        if (fcntl(fd, F_LOG2PHYS_EXT, &map) || map.l2p_contigbytes <= 0) {
            at = lseek(fd, at, SEEK_DATA); // a hole, or not supported here
            struct log2phys retry = {.l2p_contigbytes = size - at, .l2p_devoffset = at};
            if (at < 0 || fcntl(fd, F_LOG2PHYS_EXT, &retry) || retry.l2p_contigbytes <= 0) break;
            map = retry;
        }
        if (map.l2p_devoffset != next) left--;
        next = map.l2p_devoffset + map.l2p_contigbytes;
        at += map.l2p_contigbytes;
    }
    close(fd);
    return left <= 0;
}

static bool room_for_copy(int slot) {
    char file[PATH_MAX];
    path(file, slot, "ram");
    struct stat st;
    struct statfs fs;
    return !lstat(file, &st) && !fstatfs(store.ram >= 0 ? store.ram : store.lock, &fs) &&
        (uint64_t)fs.f_bavail * fs.f_bsize > (uint64_t)st.st_blocks * 512 + 1024 * (uint64_t)BLOCK;
}

// Both processes must always map the same working file. The tracker has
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
    b->incremental = last && !store.force_full && !pressure &&
        last->frames < MAX_FRAMES && last->entries < MAX_ENTRIES;
    const bool audit = cut->tracked && tracker.mode == VERIFY;
    if (cut->tracked && pack.ready && pack_fits(candidate_bytes(r))) {
        record_phase(KOTUX_RAM_CLONE, 0);
        pack_ram(r, cut);
        if (b->background && !audit) return 0;
    }
    // A suspended or squeezed guest needs clean pages that the OS can drop.
    // Its RAM is flushed in any case, and then a clone is a free new base.
    record_phase(KOTUX_RAM_SYNC, 0);
    if (msync(kotux_ram, bytes, MS_SYNC) || fsync(store.ram)) return -1;
    char file[PATH_MAX];
    cut->cloned = !cut->packed || !b->background;
    path(file, cut->cloned ? slot : -1, cut->cloned ? "ram" : "verify.ram");
    record_phase(KOTUX_RAM_CLONE, 0);
    if (clone_fd(store.ram, file)) return -1;
    // The hashes must describe the clone if it becomes the base. A CPU that
    // was slow to fall asleep can have written to its stack after the copy.
    if (cut->cloned && cut->packed && changed_ram()) cut->packed = false;
    if (!cut->packed && cut->tracked && (cut->fd = exact(file, bytes)) < 0) return -1;
    if (audit && (cut->audit = exact(file, bytes)) < 0) return -1;
    return cut->cloned ? 0 : unlink(file);
}

static void close_cut(struct batch *b) {
    struct cut *cut = &b->cut;
    if (!cut->packed && cut->fd >= 0) close(cut->fd);
    if (pack.size) pack_reset(b->background && store.idle <= 4);
    if (cut->audit >= 0) close(cut->audit);
    cut->fd = cut->audit = -1;
    cut->packed = false;
}

// A full journal frame can exceed 16 MiB. Keep only a small window of
// entries in memory on both publication and replay, including on export.
#define WINDOW_ENTRIES 32
static int stream_frame(const struct cut *cut, int fd, size_t offset, struct record *r, struct frame *frame) {
    struct entry *entries = malloc(WINDOW_ENTRIES * sizeof *entries);
    if (!entries) return -1;
    CC_SHA256_CTX ctx;
    CC_SHA256_Init(&ctx);
    unsigned count = 0, used = 0, packed = 0;
    int rc = -1;
    for (unsigned i = 0; i < ram_bytes(r) / PAGE; i++) {
        unsigned at = cut->packed ? packed : i;
        if (cut->packed && TEST(tracker.candidates, i)) packed++;
        if (!TEST(r->dirty, i)) continue;
        if (count == frame->count) { errno = EIO; goto done; }
        struct entry *e = &entries[used++];
        e->page = i;
        memcpy(e->before, previous_hashes.pages[i], sizeof e->before);
        if (full_io(cut->fd, e->data, PAGE, (off_t)at * PAGE, false)) goto done;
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

static int append_frame(int slot, struct record *r, const struct cut *cut, unsigned n) {
    struct record *last = store.last;
    r->frames = last->frames;
    memcpy(r->journal, last->journal, sizeof last->journal);
    struct frame *frame = &r->journal[r->frames++];
    frame->count = n;
    r->entries = last->entries + n;
    size_t offset = last->entries * sizeof(struct entry);

    char file[PATH_MAX];
    path(file, slot, "ram");
    if (clone_slot(store.slot, "ram", file, ram_bytes(r))) return -1;
    int fd = exact(file, ram_bytes(r));
    if (fd < 0) return -1;
    int rc = durable(fd);
    close(fd);
    if (rc) return -1;

    // Appending to a new clone keeps failed writes and compaction entirely
    // outside both published recovery points.
    path(file, slot, "journal");
    if (last->frames) {
        if (clone_slot(store.slot, "journal", file, offset)) return -1;
    } else if (unlink(file) && errno != ENOENT) return -1;
    fd = open(file, O_WRONLY | O_NOFOLLOW | (last->frames ? 0 : O_CREAT | O_EXCL), 0600);
    if (fd < 0) return -1;
    uncached(fd);
    rc = stream_frame(cut, fd, offset, r, frame) || inject("journal") || durable(fd);
    close(fd);
    return rc ? -1 : 0;
}

// Never replay into a published file. Only authenticated frame boundaries
// determine allocations and offsets. Verify the entire result before resume.
static int replay(int slot, const struct record *r, const char *to, bool copy) {
    if (copy ? copy_slot(slot, to, ram_bytes(r)) : clone_slot(slot, "ram", to, ram_bytes(r))) return -1;
    char file[PATH_MAX];
    path(file, slot, "journal");
    int fd = -1, out = -1, rc = -1;
    struct entry *buf = NULL;
    if (r->frames) {
        fd = exact(file, r->entries * sizeof(struct entry));
        if (fd < 0) return -1;
        buf = malloc(WINDOW_ENTRIES * sizeof *buf);
        if (!buf) goto done;
    }
    out = open(to, O_RDWR | O_NOFOLLOW);
    if (out < 0) goto done;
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
                if (full_io(out, previous, PAGE, offset, false)) goto done;
                CC_SHA256(previous, PAGE, digest);
                if (memcmp(digest, buf[k].before, sizeof digest)) { errno = EBADMSG; goto done; }
                if (full_io(out, buf[k].data, PAGE, offset, true)) goto done;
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
    if (out >= 0) close(out);
    return rc;
}

static int flush_file(const char *file) {
    int fd = open(file, O_RDONLY | O_NOFOLLOW);
    if (fd < 0) return -1;
    int rc = durable(fd);
    close(fd);
    return rc;
}
static int materialize(int slot, const struct record *r, const char *to) {
    return replay(slot, r, to, false) || flush_file(to) ? -1 : 0;
}

// Too many changes for the journal: build a new base from the previous
// generation and the packed pages. If that one still shares extents with
// working.ram, as after a clone, write the new base out in full. The guest
// then overwrites its file in place again instead of scattering it. This can
// write all of guest RAM, so wait until the guest is quiet: a busy one soon
// needs another clone, which makes the copy worthless. Also wait until 20 seconds
// have passed without another clone, and a minute since the last time.
static int write_base(int slot, struct record *r, const struct cut *cut, bool *shared) {
    char file[PATH_MAX];
    path(file, slot, "ram");
    const uint64_t now = RAW_NOW();
    bool copy = *shared && store.idle > 4 && now >= store.rewrite;
#ifdef KOTUX_TESTING
    if (getenv("KOTUX_REWRITE")) copy = *shared;
#endif
    copy = copy && room_for_copy(store.slot) && !replay(store.slot, store.last, file, true);
    if (copy) {
        store.rewrite = now + 60 * SECOND;
        store.whole = true;
    } else if (replay(store.slot, store.last, file, false)) return -1;
    int fd = open(file, O_WRONLY | O_NOFOLLOW);
    if (fd < 0) return -1;
    uncached(fd);
    unsigned char *buf = malloc(BLOCK);
    int rc = buf ? 0 : -1;
    const unsigned pages = ram_bytes(r) / PAGE;
    unsigned packed = 0;
    for (unsigned i = 0; !rc && i < pages;) {
        if (!TEST(r->dirty, i)) {
            if (TEST(tracker.candidates, i)) packed++;
            i++;
            continue;
        }
        // Changed pages are always candidates, so a run is contiguous in both.
        unsigned start = i;
        do { i++; } while (i < pages && i - start < BLOCK/PAGE && TEST(r->dirty, i));
        size_t n = (size_t)(i - start) * PAGE;
        if (full_io(cut->fd, buf, n, (off_t)packed * PAGE, false) ||
            full_io(fd, buf, n, (off_t)start * PAGE, true)) rc = -1;
        packed += i - start;
    }
    free(buf);
    if (!rc && (inject("base") || durable(fd))) rc = -1;
    close(fd);
    if (rc) return -1;
    path(file, slot, "journal");
    if (unlink(file) && errno != ENOENT) return -1;
    if (copy) *shared = false;
    return 0;
}

#ifdef KOTUX_TESTING
static int audit_ram(int slot, struct record *r, struct batch *b) {
    if (b->compare) {
        // Compare the replayed bytes with the frozen guest independently
        // of the page digests and the journal.
        char file[PATH_MAX];
        path(file, -1, "audit.ram");
        if (materialize(slot, r, file)) return -1;
        int fd = exact(file, ram_bytes(r));
        if (fd < 0) return -1;
        void *map = mmap(NULL, ram_bytes(r), PROT_READ, MAP_PRIVATE, fd, 0);
        close(fd);
        unlink(file);
        if (map == MAP_FAILED) return -1;
        Digest sum;
        audit_digest(map, ram_bytes(r), sum);
        munmap(map, ram_bytes(r));
        if (memcmp(sum, b->audit, sizeof sum)) return fail(EBADMSG);
        fprintf(stderr, "audit generation=%llu frames=%u candidates=%u changed=%llu\n",
                r->generation, r->frames, b->count, kotux_changed());
    }
    return 0;
}
#endif
