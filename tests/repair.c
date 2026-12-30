// SPDX-License-Identifier: GPL-2.0-only
// Break a disk image into pieces as saves do, then check its repair.
// The argument is an empty folder on APFS.
#define KOTUX_TESTING
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/clonefile.h>
#include <sys/mount.h>
#include <sys/param.h>
#include <sys/stat.h>

// What checkpoint.c defines before it includes the repair
enum { BLOCK = 1 << 20, PART = 16384, DATA = 48 * BLOCK, SIZE = 64 * BLOCK };
static int kotux_output_fd;
static bool interrupted;
static int inject(const char *stage) { (void)stage; errno = EINTR; return interrupted ? -1 : 0; }
static int durable(int fd) { return fsync(fd); }
static void uncached(int fd) { (void)fd; }
static int exact(const char *path, size_t size, int flags) { (void)size; return open(path, flags | O_NOFOLLOW); }
static int full_io(int fd, void *bytes, size_t size, off_t at, bool writing) {
    return (writing ? pwrite(fd, bytes, size, at) : pread(fd, bytes, size, at)) != (ssize_t)size;
}

// A system with little free space, or one that doesn't tell where a file is
static bool crowded, blind;
static int test_fstatfs(int fd, struct statfs *fs) {
    int rc = fstatfs(fd, fs);
    if (crowded) fs->f_bavail = 150000000 / fs->f_bsize;
    return rc;
}
static int test_fcntl(int fd, int command, ...) {
    va_list args;
    va_start(args, command);
    long argument = va_arg(args, long);
    va_end(args);
    if (blind && command == F_LOG2PHYS_EXT) return errno = EPERM, -1;
    return fcntl(fd, command, argument);
}
static int searches; // for a hole, which take long
static off_t test_lseek(int fd, off_t at, int whence) {
    searches += whence == SEEK_HOLE;
    return lseek(fd, at, whence);
}
#define lseek test_lseek
#define fstatfs test_fstatfs
#define fcntl test_fcntl
#include "repair.inc"
#undef lseek
#undef fstatfs
#undef fcntl

static char data[SIZE], read_back[SIZE]; // the end stays a hole

static int opened(const char *file) {
    int fd = open(file, O_RDWR);
    assert(fd >= 0);
    return fd;
}

// While a clone exists, APFS moves each block that is written.
static void wear(const char *file) {
    assert(!clonefile(file, "clone", 0));
    int fd = opened(file);
    for (off_t at = 0; at < DATA; at += 2 * PART) assert(!full_io(fd, data + at, PART, at, true));
    assert(!fsync(fd) && !close(fd) && !unlink("clone"));
}

static long pieces(const char *file) {
    int fd = opened(file);
    long count = file_pieces(fd, SIZE, LONG_MAX);
    close(fd);
    return count;
}

// Has the repair written this to the console since the last look?
static bool said(const char *text) {
    char all[600] = {0};
    assert(pread(kotux_output_fd, all, sizeof all - 1, 0) >= 0 && !ftruncate(kotux_output_fd, 0));
    return strstr(all, text);
}

static struct stat check(const char *file, int protection) {
    struct stat st;
    int fd = opened(file);
    char mark[4];
    assert(!fstat(fd, &st) && st.st_size == SIZE && (st.st_mode & 0777) == 0640);
    assert(!full_io(fd, read_back, SIZE, 0, false) && !memcmp(data, read_back, SIZE));
    assert(fgetxattr(fd, "org.kotux.test", mark, sizeof mark, 0, 0) == 4 && !memcmp(mark, "mark", 4));
    assert(fcntl(fd, F_GETPROTECTIONCLASS) == protection);
    close(fd);
    return st;
}

int main(int argc, char **argv) {
    assert(argc == 2 && !chdir(argv[1]) && !setenv("KOTUX_WORN_DISK", "1000", 1));
    kotux_output_fd = open("console", O_RDWR | O_CREAT | O_EXCL | O_APPEND, 0600);
    assert(kotux_output_fd >= 0);
    arc4random_buf(data, DATA);
    int fd = open("disk", O_RDWR | O_CREAT | O_EXCL, 0600);
    assert(fd >= 0);
    (void)fcntl(fd, F_SETPROTECTIONCLASS, 1); // not the default. Not every disk has classes
    const int protection = fcntl(fd, F_GETPROTECTIONCLASS);
    assert(!fchmod(fd, 0640) && !ftruncate(fd, SIZE) && !full_io(fd, data, DATA, 0, true));
    assert(!fsetxattr(fd, "org.kotux.test", "mark", 4, 0, 0));
    assert(!fsync(fd) && !close(fd));

    // Data and holes, asked for block by block. The system searches for a hole only once.
    fd = opened("disk");
    struct fpunchhole hole = {.fp_offset = 6 * BLOCK, .fp_length = 2 * BLOCK};
    assert(!fcntl(fd, F_PUNCHHOLE, &hole) && !fsync(fd));
    struct span next = {0};
    searches = 0;
    for (off_t at = 0; at < SIZE; at += PART) {
        assert(!find_data(fd, at, &next));
        const off_t start = lseek(fd, at, SEEK_DATA), end = start < 0 ? -1 : lseek(fd, start, SEEK_HOLE);
        if (start < 0) assert(next.data == INT64_MAX && next.hole == INT64_MAX);
        else assert(next.hole == end && (next.data == start || (next.data < at && start == at)));
    }
    assert(searches == 2 && !full_io(fd, data + hole.fp_offset, hole.fp_length, hole.fp_offset, true) && !fsync(fd));
    close(fd);

    assert(repair_disk("disk", "copy") && access("copy", F_OK) && said("[kotux] disk image in ")); // not worn
    wear("disk");
    const long worn = pieces("disk");
    assert(worn >= DATA / PART / 2);

    // Neither of these counts as a failed attempt.
    crowded = true;
    assert(repair_disk("disk", "copy") && access("copy", F_OK));
    assert(said("not rewritten, that needs 0.2 GB of free space and there are 0.1 GB"));
    crowded = false;
    blind = true;
    assert(repair_disk("disk", "copy") && access("copy", F_OK));
    assert(said("could not count the pieces of the disk image, 0 so far - Operation not permitted"));
    blind = false;

    // An interrupted repair leaves the original alone. Give up after three.
    interrupted = true;
    for (int i = 0; i < 3; i++) {
        assert(repair_disk("disk", "copy") && !access("copy", F_OK));
        assert(said("could not rewrite the disk image - Interrupted system call"));
    }
    assert(!unlink("copy"));
    interrupted = false;
    assert(repair_disk("disk", "copy") && access("copy", F_OK));
    assert(said("not rewritten before it has "));
    check("disk", protection);
    assert(pieces("disk") == worn);

    // The last write is not in storage yet, and it goes into the hole.
    const off_t late = DATA + BLOCK;
    fd = opened("disk");
    arc4random_buf(data + late, PART);
    assert(!full_io(fd, data + late, PART, late, true) && !close(fd));
    assert(!removexattr("disk", PIECES_NOTE, 0) && !repair_disk("disk", "copy"));
    assert(said("rewrote a fragmented disk image, "));
    const struct stat from = check("disk", protection), to = check("copy", protection);
    assert(pieces("copy") < worn / 10 && to.st_blocks <= from.st_blocks);
    assert(!rename("copy", "disk") && repair_disk("disk", "copy") && access("copy", F_OK));
    assert(!unlink("disk") && !close(kotux_output_fd) && !unlink("console"));
    puts("PASS repair of a disk image in many pieces");
}
