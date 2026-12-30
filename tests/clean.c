// SPDX-License-Identifier: GPL-2.0-only
// After a finished suspend, a restore may trust the disk image. Change the files and the
// note in every way that has to end this trust, and let each step of writing it fail.
// The argument is an empty folder.
#include <CommonCrypto/CommonDigest.h>
#include <CommonCrypto/CommonHMAC.h>
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/clonefile.h>
#include <sys/stat.h>

// What checkpoint.c defines before it includes this
typedef unsigned char Digest[CC_SHA256_DIGEST_LENGTH];
static struct { unsigned char key[32]; } store;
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
#include "clean.inc"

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
// Neither question may change errno, because the caller may still have to report an error.
static bool trusted(int slot, uint64_t generation) {
    errno = ENOTTY;
    const bool clean = is_clean(slot, generation, SIZE);
    assert(errno == ENOTTY);
    return clean;
}
static void suspend(void) {
    create("2.state", STATE);
    create("2.ext4", SIZE);
    note_clean(2, 7);
    assert(trusted(2, 7) && trusted(2, 7));
}

int main(int argc, char **argv) {
    assert(argc == 2 && !chdir(argv[1]));
    arc4random_buf(store.key, sizeof store.key);
    create("1.state", STATE);
    create("1.ext4", SIZE);
    assert(!trusted(1, 7) && !trusted(2, 7));

    // It holds for this save only, and for this size.
    suspend();
    assert(!trusted(2, 6) && !trusted(2, 8) && !trusted(1, 7) && !trusted(3, 7) && !is_clean(2, 7, SIZE + 1));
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
        assert(trusted(2, 7));
    }
    assert(!truncate(CLEAN, sizeof(struct clean)) && !trusted(2, 7) && !truncate(CLEAN, 0) && !trusted(2, 7));
    suspend();
    store.key[5] ^= 1;
    assert(!trusted(2, 7));

    // The guest goes on.
    suspend();
    errno = ENOTTY;
    forget_clean();
    assert(!trusted(2, 7) && errno == ENOTTY);
    forget_clean();
    assert(errno == ENOTTY && access(CLEAN, F_OK));

    // An error leaves no note, and none of an earlier suspend.
    for (int n = 0; n < 3; n++) {
        suspend();
        calls_until_error = n; // the signature of the state, the note, its own signature
        note_clean(2, 7);
        assert(calls_until_error == -1);
        calls_until_error = INT_MAX;
        assert(access(CLEAN, F_OK) && !trusted(2, 7));
    }
    // It can't be read.
    for (int n = 0; n < 3; n++) {
        suspend();
        calls_until_error = n;
        assert(!trusted(2, 7));
        calls_until_error = INT_MAX;
        assert(trusted(2, 7));
    }
    suspend();
    assert(!unlink("2.ext4"));
    note_clean(2, 7);
    assert(access(CLEAN, F_OK));
    // Something else has this name.
    suspend();
    assert(!rename(CLEAN, "x") && !symlink("x", CLEAN) && !trusted(2, 7) && !unlink(CLEAN) && !mkdir(CLEAN, 0700));
    note_clean(2, 7);
    assert(!trusted(2, 7) && !rmdir(CLEAN));

    const char *left[] = {"x", "1.state", "1.ext4", "2.state", "2.ext4"};
    for (unsigned i = 0; i < sizeof left / sizeof *left; i++) assert(!unlink(left[i]));
    puts("PASS note of a finished suspend");
}
