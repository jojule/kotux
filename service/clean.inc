// SPDX-License-Identifier: GPL-2.0-only
// Included by checkpoint.c and tests/clean.c. A restore reads all of guest RAM and the whole
// disk image and compares them with the digests in the saved state, which takes most of its
// time. After a suspend that has finished there is nothing to find: all files of the save
// were in storage before the marker named them, and nobody writes to them after that. So a
// suspend leaves a signed note that says which files these are, and a restore that finds
// them as they were doesn't read them.
//
// The saves after a restore need the digests of all pages. So the suspend leaves these too.
// They need no signature of their own, because the signed state holds the digest of them
// all. And it leaves the clone of RAM that it makes in any case: the save itself can be a
// base with a journal, which has to be applied page by page. The clone just takes the place
// of live RAM.
//
// All of this is good for one start. It goes away before the guest does, also if the process
// has survived the suspend. So a restore after a crash, or after a start that went wrong,
// checks everything, and so does one that has to go back to the save before.
#define CLEAN "clean" // the note, and the set of files with the clone of RAM
#define CLEAN_DIGESTS "clean.digests"
#define CLEAN_FORMAT 3
enum ram_files { NO_RAM, SAVED_RAM, CLONED_RAM };
// The clone can be as it was although the files of the save itself have changed. Then the guest can
// go on with it, but no save may build on those files.
enum { TRUST_DISK = 1, TRUST_RAM = 2, TRUST_SAVE = 4 };
struct clean {
    uint64_t format, slot, generation, disk_bytes;
    Digest state;          // the signature of the state, which covers the digests of disk and RAM
    Digest disk;           // These are still the same files, and nobody has written to them since.
    uint64_t kind, shared; // of RAM, and whether it shares extents with the newest base
    Digest ram;  // the files that the restore uses
    Digest save; // the base and the journal of the save, which the next one builds on
};
_Static_assert(sizeof(struct clean) == 176, "no padding, it is compared as a whole");

static int identify(CC_SHA256_CTX *files, const char *file, uint64_t *bytes) {
    struct stat st;
    if (lstat(file, &st)) return -1;
    if (!S_ISREG(st.st_mode)) return fail(EBADMSG);
    const uint64_t id[] = {st.st_ino, st.st_size, st.st_mtimespec.tv_sec, st.st_mtimespec.tv_nsec};
    CC_SHA256_Update(files, id, sizeof id);
    if (bytes) *bytes = st.st_size;
    return 0;
}

static int describe_disk(int slot, uint64_t generation, struct clean *c) {
    char file[PATH_MAX];
    struct stat st;
    CC_SHA256_CTX files;
    *c = (struct clean){.format = CLEAN_FORMAT, .slot = slot, .generation = generation};
    path(file, slot, "state");
    int fd = open(file, O_RDONLY | O_NOFOLLOW);
    if (fd < 0) return -1;
    int rc = fstat(fd, &st) || st.st_size < (off_t)sizeof c->state ||
        full_io(fd, c->state, sizeof c->state, st.st_size - sizeof c->state, false) ? -1 : 0;
    close(fd);
    CC_SHA256_Init(&files);
    path(file, slot, "ext4");
    if (rc || identify(&files, file, &c->disk_bytes)) return -1;
    CC_SHA256_Final(c->disk, &files);
    return 0;
}

// All files with RAM in one of these sets. The journal belongs to the save.
static int describe_set(const char *name, int journal, size_t bytes, Digest digest) {
    const struct part_file set = part_set(name, bytes, 0);
    char file[PATH_MAX];
    CC_SHA256_CTX files;
    CC_SHA256_Init(&files);
    for (unsigned k = 0; k < bytes / set.part; k++) {
        part_name(file, &set, k);
        if (identify(&files, file, NULL)) return -1;
    }
    path(file, journal, "journal");
    if (journal && identify(&files, file, NULL) && errno != ENOENT) return -1;
    CC_SHA256_Final(digest, &files);
    return 0;
}
// A restore uses the clone, or the base and the journal of the save.
static int describe_ram(size_t bytes, struct clean *c) {
    if (c->kind == CLONED_RAM) return describe_set(CLEAN, 0, bytes, c->ram);
    memcpy(c->ram, c->save, sizeof c->ram);
    return 0;
}

// Call this before anybody writes to live RAM again. That shares its extents with the clone,
// or was the clone. Once the clone is gone, APFS writes to them in place. If the power fails
// before the note is gone from storage as well, the next start finds it again, with a clone
// that looks as it did and holds other data. So nothing written later may reach storage first,
// and the clone stays until then. If this fails, the guest must not go on.
static bool barrier_owed;
static int forget_clean(void) {
    const int error = errno;
    char file[PATH_MAX];
    path(file, -1, ".");
    int fd = open(file, O_RDONLY | O_DIRECTORY);
    if (fd < 0) return -1;
    path(file, -1, CLEAN);
    int rc = 0;
    if (!unlink(file)) barrier_owed = true;
    else if (errno != ENOENT) rc = -1;
    if (!rc && barrier_owed) {
        rc = fcntl(fd, F_BARRIERFSYNC) && fcntl(fd, F_FULLFSYNC) ? -1 : 0;
        if (!rc) barrier_owed = false;
    }
    const int why = errno;
    close(fd);
    if (rc) return fail(why);
    path(file, -1, CLEAN_DIGESTS);
    unlink(file);
    (void)unlink_parts(CLEAN);
    errno = error;
    return 0;
}

// The save of the last suspend, for the process that goes on with the machine. It doesn't rely on the
// note, which can be incomplete, and which the first try to go on deletes.
static struct clean suspended;

// Call this once a suspend is published. The guest waits for it, so don't wait for storage.
// If a power failure has cut short the note or the digests, their signatures don't fit, and
// if one is missing, the next restore is only slower.
static void note_clean(int slot, uint64_t generation, size_t bytes, const Digest *digests, bool cloned, bool shared) {
    struct clean c;
    Digest tag;
    char note[PATH_MAX], file[PATH_MAX];
    path(note, -1, CLEAN);
    unlink(note);
    suspended = (struct clean){0};
    if (inject("note disk") || describe_disk(slot, generation, &c)) goto forget;
    const bool described = !inject("note save") && !describe_set(slot_set(slot), slot, bytes, c.save);
    if (described) suspended = c;
    c.kind = cloned ? CLONED_RAM : SAVED_RAM;
    c.shared = shared;
    path(file, -1, CLEAN_DIGESTS);
    unlink(file);
    int fd = open(file, O_CREAT | O_WRONLY | O_EXCL | O_NOFOLLOW, 0600);
    const size_t size = bytes / PAGE * sizeof(Digest);
    if (fd < 0 || full_io(fd, (void *)digests, size, 0, true) ||
        !described || describe_ram(bytes, &c)) c.kind = NO_RAM;
    if (fd >= 0) close(fd);
    fd = open(note, O_CREAT | O_WRONLY | O_EXCL | O_NOFOLLOW, 0600);
    if (fd < 0) goto forget;
    CCHmac(kCCHmacAlgSHA256, store.key, sizeof store.key, &c, sizeof c, tag);
    const bool ok = !full_io(fd, &c, sizeof c, 0, true) && !full_io(fd, tag, sizeof tag, sizeof c, true);
    close(fd);
    if (ok) return;
forget:
    (void)forget_clean();
}

// What needn't a restore read? The caller has checked the signature of the state in this slot.
static unsigned is_clean(int slot, uint64_t generation, uint64_t disk_bytes, size_t bytes, struct clean *noted) {
    const int error = errno;
    struct clean found;
    unsigned trust = 0;
    char file[PATH_MAX];
    path(file, -1, CLEAN);
    if (!read_file(file, noted, sizeof *noted, true) && !describe_disk(slot, generation, &found) &&
        !memcmp(noted, &found, offsetof(struct clean, kind)) && found.disk_bytes == disk_bytes) {
        trust = TRUST_DISK;
        const bool cloned = noted->kind == CLONED_RAM;
        if (noted->kind != NO_RAM && !describe_set(slot_set(slot), slot, bytes, found.save) &&
            !memcmp(noted->save, found.save, sizeof found.save)) trust |= TRUST_SAVE;
        if (cloned ? !describe_set(CLEAN, 0, bytes, found.ram) && !memcmp(noted->ram, found.ram, sizeof found.ram)
                   : trust & TRUST_SAVE) trust |= TRUST_RAM;
    }
    errno = error;
    return trust;
}
// Can the files of the save have changed since this process has suspended the machine? If it could not
// remember what they were then, nobody can say, so they count as changed.
static bool save_changed(size_t bytes) {
    const int error = errno, slot = suspended.slot;
    struct clean found;
    const bool same = suspended.format &&
        !describe_disk(slot, suspended.generation, &found) && !describe_set(slot_set(slot), slot, bytes, found.save) &&
        !memcmp(&found, &suspended, offsetof(struct clean, kind)) && !memcmp(found.save, suspended.save, sizeof found.save);
    errno = error;
    return !same;
}
