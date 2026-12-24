// SPDX-License-Identifier: GPL-2.0-only
// Included by checkpoint.c and tests/repair.c. APFS keeps cloned files in ever
// smaller pieces. Find those files and write them out again.
#include <copyfile.h>
#include <sys/xattr.h>

// Write the file out again, so that the copy shares no extents with it.
static int copy_file(const char *from, const char *to, size_t size) {
    int in = exact(from, size), out = -1, rc = -1;
    if (in < 0) return -1;
    unsigned char *buf = malloc(BLOCK);
    if (!buf || (unlink(to) && errno != ENOENT)) goto done;
    // The last writes before a crash may not be in storage yet. Never take them for
    // a hole.
    if (fsync(in)) goto done;
    out = open(to, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW, 0600);
    if (out < 0) goto done;
    // Keep the file protection. With a stricter one, the guest would lose its disk
    // while the device is locked. Do it first, as a later change moves the data.
    const int protection = fcntl(in, F_GETPROTECTIONCLASS);
    if (fcntl(out, F_GETPROTECTIONCLASS) != protection &&
        (fcntl(out, F_SETPROTECTIONCLASS, protection) || fcntl(out, F_GETPROTECTIONCLASS) != protection)) goto done;
    if (ftruncate(out, size)) goto done;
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

// Into how many pieces is the file broken? Don't count breaks at holes, since a
// copy would still have them. Stop at the limit.
static long file_pieces(int fd, size_t size, long limit) {
    long count = 0;
    off_t at = 0, next = -1;
    while (count < limit && at < (off_t)size) {
        struct log2phys map = {.l2p_contigbytes = size - at, .l2p_devoffset = at};
        if (fcntl(fd, F_LOG2PHYS_EXT, &map) || map.l2p_contigbytes <= 0) {
            at = lseek(fd, at, SEEK_DATA); // a hole, or not supported here
            struct log2phys retry = {.l2p_contigbytes = size - at, .l2p_devoffset = at};
            if (at < 0 || fcntl(fd, F_LOG2PHYS_EXT, &retry) || retry.l2p_contigbytes <= 0) break;
            map = retry;
            next = map.l2p_devoffset;
        }
        if (map.l2p_devoffset != next) count++;
        next = map.l2p_devoffset + map.l2p_contigbytes;
        at += map.l2p_contigbytes;
    }
    return count;
}

// Each save clones the live disk. APFS then moves every block that the guest
// writes, so the image breaks into ever more pieces, for good. After a clone
// it also copies the list of them all before the next write, and reads wait
// too. That took 0.2 s with 5000 pieces and 2 s with 130000. So write such an
// image out again when a machine starts.
//
// Free space can be fragmented too, and the system may end a process that takes
// long to start. So note the number of pieces on the image, before each attempt
// and after a successful one. After that, or after three failures, only try
// again when it has doubled.
#define PIECES "org.kotux.pieces"
enum { WORN_DISK = 20000 };
struct pieces { uint32_t count, failed; };
static int repair_disk(const char *from, const char *to) {
    static const char done[] = "\r\n[kotux] rewrote a fragmented disk image\r\n";
    struct stat st;
    struct statfs fs;
    int in = open(from, O_RDONLY | O_NOFOLLOW), out = -1, rc = -1;
    if (in < 0) return -1;
    struct pieces noted;
    if (fgetxattr(in, PIECES, &noted, sizeof noted, 0, 0) != sizeof noted) noted = (struct pieces){0};
    long limit = WORN_DISK;
#ifdef KOTUX_TESTING
    if (getenv("KOTUX_WORN_DISK")) limit = atol(getenv("KOTUX_WORN_DISK"));
#endif
    if (!noted.failed || noted.failed >= 3) {
        limit = MAX(limit, 2L * noted.count);
        noted.failed = 0;
    }
    if (fstat(in, &st) || fstatfs(in, &fs) || file_pieces(in, st.st_size, limit) < limit ||
        (uint64_t)fs.f_bavail * fs.f_bsize / 4 < (uint64_t)st.st_blocks * 512) goto done;
    noted.count = (uint32_t)file_pieces(in, st.st_size, UINT32_MAX);
    noted.failed++;
    if (setxattr(from, PIECES, &noted, sizeof noted, 0, XATTR_NOFOLLOW) || copy_file(from, to, st.st_size) ||
        (out = open(to, O_RDWR | O_NOFOLLOW)) < 0) goto done;
    // Some attributes of the system can't be copied. They don't matter.
    (void)fcopyfile(in, out, NULL, COPYFILE_METADATA);
    noted = (struct pieces){(uint32_t)file_pieces(out, st.st_size, UINT32_MAX), 0};
    if (fsetxattr(out, PIECES, &noted, sizeof noted, 0, 0) || inject("repair") || durable(out)) goto done;
    (void)write(kotux_output_fd, done, sizeof done - 1);
    rc = 0;
done:
    if (out >= 0) close(out);
    close(in);
    return rc;
}
