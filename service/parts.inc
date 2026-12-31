// SPDX-License-Identifier: GPL-2.0-only
// Included by checkpoint.c. For each mapped file, the OS lists the 256 KiB areas
// that were written to. Once the list is full, a write to another area waits
// until older ones are in storage, which can stop the guest for seconds. On an
// iPad with less than 8 GB 510 MiB fill the list. Live guest RAM and every saved
// base therefore consist of smaller files. Each of them is as long as guest RAM
// but only holds data in its own window, so a page has the same offset everywhere.
#define KOTUX_PART_MIB 256
#define PARTS_MAX KOTUX_RAM_PARTS_MAX
_Static_assert(KOTUX_PART_MIB % 8 == 0 && KOTUX_PART_MIB < 510 &&
               KOTUX_MAX_MIB / KOTUX_PART_MIB <= PARTS_MAX, "guest RAM parts");

// One copy of guest RAM. Only the file for the last offset is open, because an
// app extension has few descriptors.
struct part_file {
    const char *set;    // "working", a slot's number or the path of a single file
    size_t bytes, part; // the length of guest RAM and of a window
    int flags, fd;
    bool path;
    bool cached; // go through the page cache, for small writes and for mappings
    unsigned index;
};
static const char *slot_set(int slot) { return (const char *[]){"working", "1", "2", "3"}[slot]; }
static struct part_file part_set(const char *set, size_t bytes, int flags) {
    return (struct part_file){.set = set, .bytes = bytes, .part = store.part, .flags = flags, .fd = -1};
}
// A backup holds all of RAM in one ordinary file.
static struct part_file part_path(const char *path, size_t bytes, int flags) {
    return (struct part_file){.set = path, .bytes = bytes, .part = bytes, .flags = flags, .fd = -1, .path = true};
}
static void part_name(char *out, const struct part_file *f, unsigned k) {
    if (f->path) strlcpy(out, f->set, PATH_MAX);
    else if (!k) snprintf(out, PATH_MAX, "%s/%s.ram", store.directory, f->set);
    else snprintf(out, PATH_MAX, "%s/%s.%u.ram", store.directory, f->set, k);
}
static void part_close(struct part_file *f) {
    int error = errno;
    if (f->fd >= 0) close(f->fd);
    f->fd = -1;
    errno = error;
}
static int part_fd(struct part_file *f, off_t offset) {
    const unsigned k = offset / f->part;
    if (f->fd >= 0 && f->index == k) return f->fd;
    char file[PATH_MAX];
    part_close(f);
    part_name(file, f, k);
    f->index = k;
    f->fd = exact(file, f->bytes, f->flags);
    if (f->cached && f->fd >= 0) (void)fcntl(f->fd, F_NOCACHE, 0);
    return f->fd;
}
// Never sync here: one replay can cross all the files for each of its frames.
static int part_io(struct part_file *f, void *bytes, size_t size, off_t offset, bool writing) {
    while (size) {
        const size_t n = MIN(size, f->part - offset % f->part);
        int fd = part_fd(f, offset);
        if (fd < 0 || full_io(fd, bytes, n, offset, writing)) return -1;
        size -= n;
        bytes = (char *)bytes + n;
        offset += n;
    }
    return 0;
}

// Another start may have left more files than this one uses. A paused
// predecessor looks at the first one, so that goes first.
static int unlink_parts(const char *set) {
    const struct part_file f = part_set(set, 0, 0);
    const int error = errno;
    char file[PATH_MAX];
    for (unsigned k = 0; k < PARTS_MAX; k++) {
        part_name(file, &f, k);
        if (unlink(file) && errno != ENOENT) return -1;
    }
    errno = error;
    return 0;
}
static int clear_parts(const struct part_file *f) {
    if (!f->path) return unlink_parts(f->set);
    return unlink(f->set) && errno != ENOENT ? -1 : 0;
}
static int create_parts(struct part_file *f) {
    char file[PATH_MAX];
    if (clear_parts(f)) return -1;
    for (unsigned k = 0; k < f->bytes / f->part; k++) {
        part_name(file, f, k);
        int fd = open(file, O_RDWR | O_CREAT | O_EXCL | O_NOFOLLOW, 0600);
        if (fd < 0) return -1;
        int rc = ftruncate(fd, f->bytes);
        close(fd);
        if (rc || (!k && inject("create"))) return -1;
    }
    return 0;
}
// Give the files of one set the names of another, in the place of its old files.
static int move_parts(const char *from, const char *to, size_t bytes) {
    const struct part_file set = part_set(from, bytes, 0), other = part_set(to, bytes, 0);
    char file[PATH_MAX], name[PATH_MAX];
    for (unsigned k = 0; k < PARTS_MAX; k++) {
        part_name(file, &set, k);
        part_name(name, &other, k);
        if (k < bytes / set.part ? rename(file, name) : unlink(name) && errno != ENOENT) return -1;
        if (!k && !strcmp(to, "working") && inject("restore")) return -1;
    }
    return 0;
}
// Free what a clone holds outside its own window. This moves no data.
static int keep_window(const char *file, const struct part_file *f, off_t at) {
    int fd = exact(file, f->bytes, O_RDWR);
    if (fd < 0) return -1;
    const off_t end = at + f->part;
    struct fpunchhole before = {.fp_length = at}, after = {.fp_offset = end, .fp_length = f->bytes - end};
    int rc = (before.fp_length && fcntl(fd, F_PUNCHHOLE, &before)) ||
             (after.fp_length && fcntl(fd, F_PUNCHHOLE, &after)) ? -1 : 0;
    int error = errno;
    close(fd);
    errno = error;
    return rc;
}
// Windows can be the same or smaller than those of the source.
static int clone_parts(struct part_file *from, const struct part_file *to) {
    char file[PATH_MAX];
    int rc = clear_parts(to);
    for (size_t at = 0; !rc && at < from->bytes; at += to->part) {
        int fd = part_fd(from, at);
        part_name(file, to, at / to->part);
        if (fd < 0 || fclonefileat(fd, AT_FDCWD, file, 0) ||
            (to->part < from->part && keep_window(file, to, at)) ||
            (!at && inject(strcmp(to->set, "working") ? "part" : "restore"))) rc = -1;
    }
    part_close(from);
    return rc;
}
// Keep the file protection. With a stricter one, the guest would lose the file
// while the device is locked. Do it first, as a later change moves the data.
static int same_protection(int in, int out) {
    const int protection = fcntl(in, F_GETPROTECTIONCLASS);
    return fcntl(out, F_GETPROTECTIONCLASS) != protection &&
        (fcntl(out, F_SETPROTECTIONCLASS, protection) || fcntl(out, F_GETPROTECTIONCLASS) != protection) ? -1 : 0;
}

// Write the pages out again, so that the copy shares no extents. Both sides can
// have windows of a different size.
static int copy_parts(struct part_file *from, struct part_file *to) {
    unsigned char *buf = malloc(BLOCK);
    int rc = buf && part_fd(from, 0) >= 0 ? create_parts(to) : -1;
    const off_t step = MIN(from->part, to->part);
    for (off_t start = 0; !rc && start < (off_t)from->bytes; start += step) {
        int in = part_fd(from, start), out = part_fd(to, start);
        struct span next = {0};
        // The last writes before a crash may not be in storage yet. Never take them for
        // a hole.
        if (in < 0 || out < 0 || fsync(in) || same_protection(in, out) ||
            copy_range(in, out, buf, start, start + step, &next)) rc = -1;
    }
    int error = errno;
    free(buf);
    errno = error;
    part_close(from);
    part_close(to);
    return rc;
}
// The device's own cache is common to all files, so flush that once.
static int sync_parts(const struct part_file *set) {
    struct part_file f = *set;
    int rc = 0;
    f.fd = -1;
    for (size_t at = 0; !rc && at < f.bytes; at += f.part) {
        int fd = part_fd(&f, at);
        rc = fd < 0 ? -1 : at + f.part < f.bytes ? fsync(fd) : durable(fd);
    }
    part_close(&f);
    return rc;
}
static uint64_t part_blocks(const struct part_file *f) {
    char file[PATH_MAX];
    struct stat st;
    uint64_t blocks = 0;
    for (unsigned k = 0; k < f->bytes / f->part; k++) {
        part_name(file, f, k);
        if (!lstat(file, &st)) blocks += st.st_blocks;
    }
    return blocks;
}

// The mappings need no descriptors. Reach the files by name when it is time to
// flush them. Only fsync empties the OS's list, msync doesn't.
static int same_part(unsigned k, const struct stat *st) {
    return st->st_dev == store.live[k].device && st->st_ino == store.live[k].inode ? 0 : fail(ESTALE);
}
static bool split_ram(void) { return store.part < kotux_ram_bytes(); }
static int flush_live(void) {
    struct part_file f = part_set("working", kotux_ram_bytes(), O_RDONLY);
    struct stat st;
    int rc = 0;
    for (size_t at = 0; !rc && at < f.bytes; at += f.part) {
        int fd = part_fd(&f, at);
        rc = fd < 0 || fstat(fd, &st) || same_part(f.index, &st) || fsync(fd) ? -1 : 0;
    }
    part_close(&f);
    return rc;
}

// Set before each START, not by the disk. An older client maps a single file.
static bool client_parts;
void machine_client_parts(bool supported) { client_parts = supported; }

static int choose_part(void) {
    const size_t bytes = kotux_ram_bytes();
    unsigned mib = KOTUX_PART_MIB;
#if TARGET_OS_OSX
    const char *choice = getenv("KOTUX_PART_MIB"); // 0 keeps one file
    if (choice) mib = atoi(choice);
    if (mib % 8 || (mib && mib < KOTUX_MAX_MIB / PARTS_MAX)) return fail(EINVAL);
#endif
    // All windows have the same size. Other amounts of RAM get a single file.
    const bool even = mib && bytes / BLOCK % mib == 0;
    store.part = client_parts && even ? (size_t)mib * BLOCK : bytes;
    return 0;
}

// Map the files side by side, at the address that a single one would get.
static int map_ram(void) {
    void *hint = store.last ? (void *)store.last->ram : RAM_HINT;
    struct part_file f = part_set("working", kotux_ram_bytes(), O_RDWR);
    f.cached = true;
    for (size_t at = 0; at < f.bytes; at += f.part) {
        struct stat st;
        int fd = part_fd(&f, at);
        void *map = fd < 0 || fstat(fd, &st) ? MAP_FAILED :
            mmap(at ? (char *)kotux_ram + at : hint, at ? f.part : f.bytes, PROT_READ | PROT_WRITE,
                 MAP_SHARED | (at ? MAP_FIXED : 0), fd, at);
        part_close(&f);
        if (map == MAP_FAILED) return -1;
        if (!at) kotux_ram = map;
        if (!at && store.last && map != hint) return fail(EADDRINUSE);
        store.live[f.index].device = st.st_dev;
        store.live[f.index].inode = st.st_ino;
    }
    return 0;
}

// Open the files for the client. The caller closes them once they are sent.
unsigned machine_ram_files(int fds[KOTUX_RAM_PARTS_MAX], uint64_t *part) {
    struct part_file f = part_set("working", kotux_ram_bytes(), O_RDWR);
    unsigned n = 0;
    f.cached = true;
    *part = f.part < f.bytes ? f.part : 0;
    for (size_t at = 0; at < f.bytes; at += f.part, f.fd = -1) {
        int fd = part_fd(&f, at);
        if (fd < 0) {
            while (n) close(fds[--n]);
            return 0;
        }
        fds[n++] = fd;
    }
    return n;
}
