// SPDX-License-Identifier: GPL-2.0-only
// Break a disk image into pieces as saves do, then check its repair.
// The argument is an empty folder on APFS.
#define KOTUX_TESTING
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
#include <sys/mount.h>
#include <sys/param.h>
#include <sys/stat.h>

// What checkpoint.c defines before it includes the repair
enum { BLOCK = 1 << 20, PART = 16384, DATA = 48 * BLOCK, SIZE = 64 * BLOCK };
static int kotux_output_fd = -1;
static bool interrupted;
static int inject(const char *stage) { (void)stage; return interrupted ? -1 : 0; }
static int durable(int fd) { return fsync(fd); }
static void uncached(int fd) { (void)fd; }
static int exact(const char *path, size_t size) { (void)size; return open(path, O_RDONLY | O_NOFOLLOW); }
static int full_io(int fd, void *bytes, size_t size, off_t at, bool writing) {
    return (writing ? pwrite(fd, bytes, size, at) : pread(fd, bytes, size, at)) != (ssize_t)size;
}
#include "repair.inc"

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
    arc4random_buf(data, DATA);
    int fd = open("disk", O_RDWR | O_CREAT | O_EXCL, 0600);
    assert(fd >= 0);
    (void)fcntl(fd, F_SETPROTECTIONCLASS, 1); // not the default. Not every disk has classes
    const int protection = fcntl(fd, F_GETPROTECTIONCLASS);
    assert(!fchmod(fd, 0640) && !ftruncate(fd, SIZE) && !full_io(fd, data, DATA, 0, true));
    assert(!fsetxattr(fd, "org.kotux.test", "mark", 4, 0, 0));
    assert(!fsync(fd) && !close(fd));

    assert(repair_disk("disk", "copy") && access("copy", F_OK)); // not worn
    wear("disk");
    const long worn = pieces("disk");
    assert(worn >= DATA / PART / 2);

    // An interrupted repair leaves the original alone. Give up after three.
    interrupted = true;
    for (int i = 0; i < 3; i++) assert(repair_disk("disk", "copy") && !access("copy", F_OK));
    assert(!unlink("copy"));
    interrupted = false;
    assert(repair_disk("disk", "copy") && access("copy", F_OK));
    check("disk", protection);
    assert(pieces("disk") == worn);

    // The last write is not in storage yet, and it goes into the hole.
    const off_t late = DATA + BLOCK;
    fd = opened("disk");
    arc4random_buf(data + late, PART);
    assert(!full_io(fd, data + late, PART, late, true) && !close(fd));
    assert(!removexattr("disk", PIECES, 0) && !repair_disk("disk", "copy"));
    const struct stat from = check("disk", protection), to = check("copy", protection);
    assert(pieces("copy") < worn / 10 && to.st_blocks <= from.st_blocks);
    assert(!rename("copy", "disk") && repair_disk("disk", "copy") && access("copy", F_OK));
    assert(!unlink("disk"));
    puts("PASS repair of a disk image in many pieces");
}
