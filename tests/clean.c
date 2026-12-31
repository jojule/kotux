// SPDX-License-Identifier: GPL-2.0-only
// After a finished suspend, a restore may trust the disk image and the files with guest RAM.
// Change the files and the note in every way that has to end this trust, and let each step
// of writing it fail. The argument is an empty folder.
#include <CommonCrypto/CommonDigest.h>
#include <CommonCrypto/CommonHMAC.h>
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/clonefile.h>
#include <sys/stat.h>

// What checkpoint.c defines before it includes this
#define PAGE 4096u
enum { PART = 256 << 10, RAM = 3 * PART, DIGESTS = RAM / PAGE };
typedef unsigned char Digest[CC_SHA256_DIGEST_LENGTH];
static struct { unsigned char key[32]; } store;
struct part_file { const char *set; size_t bytes, part; };
static const char *slot_set(int slot) { return (const char *[]){"working", "1", "2", "3"}[slot]; }
static struct part_file part_set(const char *set, size_t bytes, int flags) {
    (void)flags;
    return (struct part_file){set, bytes, PART};
}
static const char *fault; // This step of a suspend fails.
static int inject(const char *stage) { return fault && !strcmp(stage, fault) ? (errno = EIO, -1) : 0; }
static void part_name(char *out, const struct part_file *f, unsigned k) {
    if (k) snprintf(out, PATH_MAX, "%s.%u.ram", f->set, k);
    else snprintf(out, PATH_MAX, "%s.ram", f->set);
}
static int unlink_parts(const char *set) {
    char file[PATH_MAX];
    const struct part_file f = {set, RAM, PART};
    for (unsigned k = 0; k < 8; k++) part_name(file, &f, k), unlink(file);
    return 0;
}
static int fail(int error) { errno = error; return -1; }
static void path(char *out, int slot, const char *file) {
    if (slot < 0) strcpy(out, file);
    else snprintf(out, PATH_MAX, "%d.%s", slot, file);
}
static int calls_until_error = INT_MAX; // of reads and writes
static int full_io(int fd, void *bytes, size_t size, off_t at, bool writing) {
    if (calls_until_error != INT_MAX && !calls_until_error--) {
        if (writing) (void)pwrite(fd, bytes, size / 2, at);
        return fail(writing ? ENOSPC : EIO);
    }
    const ssize_t n = writing ? pwrite(fd, bytes, size, at) : pread(fd, bytes, size, at);
    return n == (ssize_t)size ? 0 : fail(EIO);
}
static int read_file(const char *name, void *p, size_t n, bool sign) {
    int fd = open(name, O_RDONLY | O_NOFOLLOW);
    struct stat st;
    Digest tag, actual;
    assert(sign);
    if (fd < 0) return -1;
    int rc = fstat(fd, &st) || !S_ISREG(st.st_mode) || st.st_size != (off_t)(n + sizeof tag) ? fail(EBADMSG) :
        full_io(fd, p, n, 0, false) || full_io(fd, tag, sizeof tag, n, false) ? -1 : 0;
    CCHmac(kCCHmacAlgSHA256, store.key, sizeof store.key, p, n, actual);
    close(fd);
    return rc || memcmp(tag, actual, sizeof tag) ? fail(EBADMSG) : 0;
}
static bool no_barrier;
static int barriers;
static int test_fcntl(int fd, int command) {
    assert(command == F_BARRIERFSYNC || command == F_FULLFSYNC);
    if (no_barrier) return fail(EIO);
    barriers++;
    return fcntl(fd, command);
}
#define fcntl test_fcntl
#include "clean.inc"
#undef fcntl

enum { SIZE = 3 << 20, STATE = 5000 };
static unsigned char bytes[SIZE];
static void create(const char *name, size_t size) {
    unlink(name);
    int fd = open(name, O_RDWR | O_CREAT | O_EXCL, 0600);
    arc4random_buf(bytes, size);
    assert(fd >= 0 && pwrite(fd, bytes, size, 0) == (ssize_t)size && !close(fd));
}
static void change(const char *name, off_t at, int bit) {
    unsigned char byte;
    int fd = open(name, O_RDWR | O_NOFOLLOW);
    assert(fd >= 0 && pread(fd, &byte, 1, at) == 1);
    byte ^= bit;
    assert(pwrite(fd, &byte, 1, at) == 1 && !close(fd));
}
static Digest digests[DIGESTS];
// The question may not change errno, because the caller may still have to report an error.
static unsigned trusted(int slot, uint64_t generation) {
    struct clean noted;
    errno = ENOTTY;
    const unsigned trust = is_clean(slot, generation, SIZE, RAM, &noted);
    assert(errno == ENOTTY);
    return trust;
}
enum { ALL = TRUST_DISK | TRUST_RAM | TRUST_SAVE, RESUME = TRUST_DISK | TRUST_RAM };
static void create_parts(const char *set) {
    char file[PATH_MAX];
    const struct part_file f = {set, RAM, PART};
    for (unsigned k = 0; k < RAM / PART; k++) part_name(file, &f, k), create(file, PART);
}
// Either the clone of RAM is there, or the save is a base, with a journal or without.
static enum { CLONE, JOURNAL, BASE } kind = CLONE;
static void suspend(void) {
    create("2.state", STATE);
    create("2.ext4", SIZE);
    create_parts("2");
    unlink("2.journal");
    forget_clean();
    if (kind != BASE) create("2.journal", 5000);
    if (kind == CLONE) create_parts(CLEAN);
    note_clean(2, 7, RAM, digests, kind == CLONE, kind == CLONE);
    assert(trusted(2, 7) == ALL && trusted(2, 7) == ALL);
}
static bool forgotten(void) {
    return access(CLEAN, F_OK) && access(CLEAN_DIGESTS, F_OK) && access("clean.ram", F_OK) && access("clean.2.ram", F_OK);
}

int main(int argc, char **argv) {
    assert(argc == 2 && !chdir(argv[1]));
    arc4random_buf(store.key, sizeof store.key);
    arc4random_buf(digests, sizeof digests);
    create("1.state", STATE);
    create("1.ext4", SIZE);
    assert(!trusted(1, 7) && !trusted(2, 7));

    // It holds for this save only, and for this size.
    suspend();
    struct clean noted;
    assert(!trusted(2, 6) && !trusted(2, 8) && !trusted(1, 7) && !trusted(3, 7) && !is_clean(2, 7, SIZE + 1, RAM, &noted));
    // Reading or cloning the image, and moving it back and forth, leaves it as it was.
    assert(!clonefile("2.ext4", "clone", 0) && !unlink("clone") && !rename("2.ext4", "x") && !rename("x", "2.ext4"));
    assert(trusted(2, 7));

    // Any write to the image ends it, also of the same bytes, and so does another file with
    // the same contents and times.
    change("2.ext4", SIZE - 1, 1);
    assert(!trusted(2, 7));
    suspend();
    change("2.ext4", 100, 0);
    assert(!trusted(2, 7));
    suspend();
    assert(!truncate("2.ext4", SIZE - 4096) && !trusted(2, 7) && !truncate("2.ext4", SIZE) && !trusted(2, 7));
    suspend();
    struct stat st, copy;
    assert(!stat("2.ext4", &st) && !clonefile("2.ext4", "copy", 0) && !rename("copy", "2.ext4") && !stat("2.ext4", &copy));
    assert(!memcmp(&st.st_mtimespec, &copy.st_mtimespec, sizeof st.st_mtimespec) && st.st_ino != copy.st_ino);
    assert(!trusted(2, 7));
    suspend();
    assert(!rename("2.ext4", "x") && !trusted(2, 7) && !symlink("x", "2.ext4") && !trusted(2, 7));
    assert(!unlink("2.ext4") && !rename("x", "2.ext4") && trusted(2, 7));

    // The same for the files with RAM that a restore would use, but that leaves the trust in
    // the disk. The digests don't count here, because the state has a digest of them.
    for (kind = CLONE; kind <= BASE; kind++) {
        const char *used = kind == CLONE ? "clean.1.ram" : "2.1.ram";
        create("1.ram", PART);
        suspend();
        assert(is_clean(2, 7, SIZE, RAM, &noted) == ALL && noted.shared == (kind == CLONE));
        assert(noted.kind == (kind == CLONE ? CLONED_RAM : SAVED_RAM));
        assert(is_clean(2, 7, SIZE, RAM - PART, &noted) == TRUST_DISK);
        // Without the clone, the restore reads the save itself. With it, the save can be fine or not.
        const unsigned no_ram = kind == CLONE ? TRUST_DISK | TRUST_SAVE : TRUST_DISK;
        change(used, 5000, 0);
        assert(trusted(2, 7) == no_ram);
        suspend();
        assert(!clonefile(used, "copy", 0) && !rename("copy", used) && trusted(2, 7) == no_ram);
        suspend();
        assert(!unlink(used) && trusted(2, 7) == no_ram);
        // The clone is as it was, but the save is not: its base, its journal, or both. The guest can go
        // on with the clone, and no save may build on these files.
        const unsigned changed = kind == CLONE ? RESUME : TRUST_DISK;
        for (int n = 0; n < 5; n++) {
            suspend();
            if (n == 0) change("2.1.ram", 5000, 1);
            else if (n == 1) change("2.ram", 0, 0); // the same bytes again
            else if (n == 2) assert(!clonefile("2.2.ram", "copy", 0) && !rename("copy", "2.2.ram"));
            else if (n == 3) create("2.journal", 5000); // another one, or one that wasn't there
            else if (kind != BASE) change("2.journal", 4999, 1);
            else create("2.journal", 1);
            assert(is_clean(2, 7, SIZE, RAM, &noted) == changed);
        }
        suspend();
        assert((unlink("2.journal") != 0) == (kind == BASE) && trusted(2, 7) == (kind == BASE ? ALL : changed));
        suspend();
        if (kind == CLONE) assert(!unlink("2.1.ram") && trusted(2, 7) == RESUME);
        else change("1.ram", 5000, 1); // of another slot
        assert(trusted(2, 7) == (kind == CLONE ? RESUME : ALL));
        suspend();
        int fd = open(CLEAN_DIGESTS, O_RDONLY);
        assert(fd >= 0 && read(fd, bytes, sizeof digests) == sizeof digests && !memcmp(bytes, digests, sizeof digests) && !close(fd));
    }
    // The process that has suspended the machine goes on with it. It has RAM and the disk, so only the
    // files that the next save builds on count. It doesn't need the note, which goes away at the first
    // try to go on, and which doesn't cover RAM if there was no space for the digests.
    for (kind = CLONE; kind <= BASE; kind++) {
        const char *files[] = {"2.ram", "2.2.ram", "2.ext4", "2.state"};
        for (unsigned i = 0; i < sizeof files / sizeof *files; i++) {
            suspend();
            assert(!save_changed(RAM));
            change(files[i], i == 3 ? STATE - 1 : 60, 1); // The signature is at the end of the state.
            assert(save_changed(RAM));
        }
        suspend();
        create("2.journal", 5000);
        assert(save_changed(RAM));
        suspend();
        if (kind == CLONE) change("clean.1.ram", 5000, 1);
        assert(!save_changed(RAM));
        change("2.ram", 60, 1);
        assert(save_changed(RAM) && !forget_clean() && save_changed(RAM));
        suspend();
        assert(!forget_clean() && !save_changed(RAM));
    }
    // It could not record the files of the save. Then nobody can say whether they have changed since, so
    // the next save must not build on them. A failure that is over by then makes no difference.
    for (kind = CLONE; kind <= BASE; kind++) {
        const char *faults[] = {"note disk", "note save"}, *files[] = {"2.state", "2.ext4", "2.ram", "2.2.ram"};
        for (unsigned i = 0; i < 2; i++) {
            suspend();
            assert(!forget_clean());
            fault = faults[i];
            note_clean(2, 7, RAM, digests, kind == CLONE, kind == CLONE);
            fault = NULL;
            assert(trusted(2, 7) == (i ? TRUST_DISK : 0) && save_changed(RAM));
        }
        for (unsigned i = 0; i < sizeof files / sizeof *files; i++) {
            suspend();
            assert(!forget_clean() && !rename(files[i], "x"));
            note_clean(2, 7, RAM, digests, false, false);
            assert(save_changed(RAM) && !rename("x", files[i]) && save_changed(RAM));
        }
        suspend();
        assert(!save_changed(RAM));
    }
    // The clone is not complete.
    kind = CLONE;
    suspend();
    assert(!unlink("clean.2.ram"));
    note_clean(2, 7, RAM, digests, true, false);
    assert(trusted(2, 7) == TRUST_DISK && !save_changed(RAM));
    change("2.ram", 60, 1);
    assert(trusted(2, 7) == TRUST_DISK && save_changed(RAM));
    // One of an earlier suspend is still there.
    note_clean(2, 7, RAM, digests, false, false);
    assert(is_clean(2, 7, SIZE, RAM, &noted) == ALL && noted.kind == SAVED_RAM);

    // Another state, even with the same generation. The signature is at its end.
    change("2.state", STATE - 1, 1);
    assert(!trusted(2, 7));
    suspend();
    assert(!truncate("2.state", 20) && !trusted(2, 7) && !unlink("2.state") && !trusted(2, 7));

    // A damaged note, one that was cut short and one with the signature of another key
    for (int at = 0; at < (int)(sizeof(struct clean) + sizeof(Digest)); at++) {
        suspend();
        change(CLEAN, at, 1 << at % 8);
        assert(!trusted(2, 7));
        change(CLEAN, at, 1 << at % 8);
        assert(trusted(2, 7) == ALL);
    }
    assert(!truncate(CLEAN, sizeof(struct clean)) && !trusted(2, 7) && !truncate(CLEAN, 0) && !trusted(2, 7));
    suspend();
    store.key[5] ^= 1;
    assert(!trusted(2, 7));

    // The guest goes on.
    suspend();
    errno = ENOTTY;
    forget_clean();
    assert(errno == ENOTTY && !trusted(2, 7) && forgotten());
    errno = ENOTTY;
    barriers = 0;
    assert(!forget_clean() && errno == ENOTTY && !barriers);
    // The deletion has to reach storage before the guest writes to RAM. Until it has, the clone
    // stays, and another try doesn't pass either. If the note can't be deleted, nothing changes.
    suspend();
    no_barrier = true;
    for (int n = 0; n < 2; n++) assert(forget_clean() == -1 && errno == EIO && access(CLEAN, F_OK) && !access("clean.ram", F_OK));
    no_barrier = false;
    barriers = 0;
    assert(!forget_clean() && barriers == 1 && forgotten() && !forget_clean() && barriers == 1);
    suspend();
    assert(!unlink(CLEAN) && !mkdir(CLEAN, 0700) && forget_clean() == -1 && !access("clean.ram", F_OK) && !rmdir(CLEAN));

    // An error leaves nothing, also nothing of an earlier suspend. Without the digests, there is
    // still the disk.
    for (int n = 0; n < 4; n++) {
        suspend();
        calls_until_error = n; // the signature of the state, the digests, the note, its own signature
        note_clean(2, 7, RAM, digests, true, false);
        assert(calls_until_error < 0);
        calls_until_error = INT_MAX;
        if (n == 1) assert(trusted(2, 7) == TRUST_DISK);
        else assert(!trusted(2, 7) && forgotten());
    }
    // It can't be read.
    for (int n = 0; n < 3; n++) {
        suspend();
        calls_until_error = n;
        assert(!trusted(2, 7));
        calls_until_error = INT_MAX;
        assert(trusted(2, 7) == ALL);
    }
    suspend();
    assert(!unlink("2.ext4"));
    note_clean(2, 7, RAM, digests, true, false);
    assert(forgotten());
    // Something else has this name.
    suspend();
    assert(!rename(CLEAN, "x") && !symlink("x", CLEAN) && !trusted(2, 7) && !unlink(CLEAN) && !mkdir(CLEAN, 0700));
    note_clean(2, 7, RAM, digests, true, false);
    assert(!trusted(2, 7) && !rmdir(CLEAN));

    const char *left[] = {"x", "1.state", "1.ext4", "2.state", "2.ext4", "2.journal"};
    for (unsigned i = 0; i < sizeof left / sizeof *left; i++) assert(!unlink(left[i]));
    unlink_parts("2");
    unlink_parts(CLEAN);
    unlink(CLEAN_DIGESTS);
    puts("PASS note of a finished suspend");
}
