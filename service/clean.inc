// SPDX-License-Identifier: GPL-2.0-only
// Included by checkpoint.c and tests/clean.c. A restore reads the whole disk image and
// compares it with the digests in the saved state, which takes most of its time. After a
// suspend that has finished there is nothing to find: all files of the save were in
// storage before the marker named them, and nobody writes to them after that. So a
// suspend leaves a signed note, and a restore that finds it doesn't read the image.
//
// The note is good for one start. It goes away before the guest does, also if the process
// has survived the suspend. So a restore after a crash, or after a start that went wrong,
// checks everything, and so does one that has to go back to the save before.
#define CLEAN "clean"
#define CLEAN_FORMAT 1
struct clean {
    uint64_t format, slot, generation;
    Digest state;                 // the signature of the state, which covers the digests of the disk
    uint64_t inode, bytes;        // The image is still the same file,
    int64_t seconds, nanoseconds; // and nobody has written to it since.
};
_Static_assert(sizeof(struct clean) == 88, "no padding, it is compared as a whole");

static int describe_save(int slot, uint64_t generation, struct clean *c) {
    char file[PATH_MAX];
    struct stat st;
    *c = (struct clean){.format = CLEAN_FORMAT, .slot = slot, .generation = generation};
    path(file, slot, "state");
    int fd = open(file, O_RDONLY | O_NOFOLLOW);
    if (fd < 0) return -1;
    int rc = fstat(fd, &st) || st.st_size < (off_t)sizeof c->state ||
        full_io(fd, c->state, sizeof c->state, st.st_size - sizeof c->state, false) ? -1 : 0;
    close(fd);
    path(file, slot, "ext4");
    if (rc || lstat(file, &st) || !S_ISREG(st.st_mode)) return -1;
    c->inode = st.st_ino;
    c->bytes = st.st_size;
    c->seconds = st.st_mtimespec.tv_sec;
    c->nanoseconds = st.st_mtimespec.tv_nsec;
    return 0;
}

static void forget_clean(void) {
    const int error = errno;
    char file[PATH_MAX];
    path(file, -1, CLEAN);
    unlink(file);
    errno = error;
}

// Call this once a suspend is published. The guest waits for it, so don't wait for storage.
// A note that a power failure has cut short has no valid signature, and one that is missing
// only makes the next restore slower.
static void note_clean(int slot, uint64_t generation) {
    struct clean c;
    Digest tag;
    char file[PATH_MAX];
    forget_clean();
    if (describe_save(slot, generation, &c)) return;
    path(file, -1, CLEAN);
    int fd = open(file, O_CREAT | O_WRONLY | O_EXCL | O_NOFOLLOW, 0600);
    if (fd < 0) return;
    CCHmac(kCCHmacAlgSHA256, store.key, sizeof store.key, &c, sizeof c, tag);
    const bool ok = !full_io(fd, &c, sizeof c, 0, true) && !full_io(fd, tag, sizeof tag, sizeof c, true);
    close(fd);
    if (!ok) forget_clean();
}

// The caller has checked the signature of the state in this slot.
static bool is_clean(int slot, uint64_t generation, uint64_t disk_bytes) {
    const int error = errno;
    struct clean noted, found;
    char file[PATH_MAX];
    path(file, -1, CLEAN);
    const bool same = !read_file(file, &noted, sizeof noted, true) &&
        !describe_save(slot, generation, &found) &&
        !memcmp(&noted, &found, sizeof noted) && found.bytes == disk_bytes;
    errno = error;
    return same;
}
