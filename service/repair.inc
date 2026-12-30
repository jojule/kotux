// SPDX-License-Identifier: GPL-2.0-only
// Included by checkpoint.c and tests/repair.c. APFS keeps cloned files in ever
// smaller pieces. Find those files and write them out again.
#include <copyfile.h>
#include <stdarg.h>
#include <sys/xattr.h>

// Say on the console what the repair found and decided. Nothing else shows why an
// image stays as it is. This calls the vsnprintf of Linux, which can't print
// floating point and crashes on it this early.
__attribute__((format(printf, 1, 2))) static void report(const char *format, ...) {
    char text[160], line[180];
    va_list args;
    va_start(args, format);
    vsnprintf(text, sizeof text, format, args);
    va_end(args);
    int n = snprintf(line, sizeof line, "\r\n[kotux] %s\r\n", text);
    (void)write(kotux_output_fd, line, n);
}

// Keep the file protection. With a stricter one, the guest would lose the file
// while the device is locked. Do it first, as a later change moves the data.
static int same_protection(int in, int out) {
    const int protection = fcntl(in, F_GETPROTECTIONCLASS);
    return fcntl(out, F_GETPROTECTIONCLASS) != protection &&
        (fcntl(out, F_SETPROTECTIONCLASS, protection) || fcntl(out, F_GETPROTECTIONCLASS) != protection) ? -1 : 0;
}

// Where is the next data of a file, and where does it end? To find a hole, APFS looks at
// each piece on the way, which can be all of them. For a file of 1 GiB in pieces of 16 KiB
// that takes 7 ms, several times as long as reading the next megabyte. So keep the last
// answer for all later positions that it covers, as long as nobody changes the file. If only
// a hole is left, both are INT64_MAX.
struct span { off_t data, hole; };
static int find_data(int fd, off_t at, struct span *next) {
    if (at < next->hole) return 0;
    const off_t data = lseek(fd, at, SEEK_DATA);
    if (data < 0 && errno != ENXIO) return -1;
    const off_t hole = data < 0 ? INT64_MAX : lseek(fd, data, SEEK_HOLE);
    if (hole < 0) return -1;
    *next = (struct span){data < 0 ? INT64_MAX : data, hole};
    return 0;
}

// Copy a range of a file through a buffer of BLOCK bytes. Holes stay holes.
static int copy_range(int in, int out, void *buf, off_t at, off_t limit, struct span *next) {
    while (at < limit) {
        if (find_data(in, at, next)) return -1;
        at = MAX(at, next->data);
        for (const off_t end = MIN(next->hole, limit); at < end;) {
            size_t n = end - at < BLOCK ? end - at : BLOCK;
            if (full_io(in, buf, n, at, false) || full_io(out, buf, n, at, true)) return -1;
            at += n;
        }
    }
    return 0;
}

// Write the file out again, so that the copy shares no extents with it.
static int copy_file(const char *from, const char *to, size_t size) {
    int in = exact(from, size, O_RDONLY), out = -1, rc = -1;
    if (in < 0) return -1;
    unsigned char *buf = malloc(BLOCK);
    struct span next = {0};
    if (!buf || (unlink(to) && errno != ENOENT)) goto done;
    // The last writes before a crash may not be in storage yet. Never take them for
    // a hole.
    if (fsync(in)) goto done;
    out = open(to, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW, 0600);
    if (out < 0) goto done;
    if (same_protection(in, out) || ftruncate(out, size)) goto done;
    uncached(out);
    rc = copy_range(in, out, buf, 0, size, &next);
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
// copy would still have them. Stop at the limit. errno is 0 unless counting fails.
static long file_pieces(int fd, size_t size, long limit) {
    long count = 0;
    int error = 0;
    off_t at = 0, next = -1;
    while (count < limit && at < (off_t)size) {
        struct log2phys map = {.l2p_contigbytes = size - at, .l2p_devoffset = at};
        if (fcntl(fd, F_LOG2PHYS_EXT, &map) || map.l2p_contigbytes <= 0) {
            at = lseek(fd, at, SEEK_DATA); // a hole, or not supported here
            if (at < 0) {
                if (errno != ENXIO) error = errno; // else the rest is a hole
                break;
            }
            struct log2phys retry = {.l2p_contigbytes = size - at, .l2p_devoffset = at};
            errno = 0;
            if (fcntl(fd, F_LOG2PHYS_EXT, &retry) || retry.l2p_contigbytes <= 0) {
                error = errno ? errno : EIO;
                break;
            }
            map = retry;
            next = map.l2p_devoffset;
        }
        if (map.l2p_devoffset != next) count++;
        next = map.l2p_devoffset + map.l2p_contigbytes;
        at += map.l2p_contigbytes;
    }
    errno = error;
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
#define PIECES_NOTE "org.kotux.pieces"
enum { WORN_DISK = 20000 };
struct pieces { uint32_t count, failed; };
static int repair_disk(const char *from, const char *to) {
    struct stat st;
    struct statfs fs;
    int in = open(from, O_RDONLY | O_NOFOLLOW), out = -1, rc = -1;
    if (in < 0) return -1;
    struct pieces noted;
    if (fgetxattr(in, PIECES_NOTE, &noted, sizeof noted, 0, 0) != sizeof noted) noted = (struct pieces){0};
    long worn = WORN_DISK;
#ifdef KOTUX_TESTING
    if (getenv("KOTUX_WORN_DISK")) worn = atol(getenv("KOTUX_WORN_DISK"));
#endif
    long limit = worn;
    const bool gave_up = noted.failed >= 3;
    if (!noted.failed || gave_up) {
        limit = MAX(limit, 2L * noted.count);
        noted.failed = 0;
    }
    if (fstat(in, &st) || fstatfs(in, &fs)) goto done;
    const long count = file_pieces(in, st.st_size, limit);
    if (errno) report("could not count the pieces of the disk image, %ld so far - %s", count, strerror(errno));
    else report("disk image in %ld pieces%s", count, count < limit ? "" : " or more");
    if (count < limit) {
        if (count >= worn) report("disk image not rewritten before it has %ld pieces, %s", limit,
                                  gave_up ? "since three attempts failed" : "since the last copy had half as many");
        goto done;
    }
    const uint64_t size = (uint64_t)st.st_blocks * 512, room = (uint64_t)fs.f_bavail * fs.f_bsize;
    if (room / 4 < size) {
        const unsigned need = (unsigned)(size * 4 / 100000000), have = (unsigned)(room / 100000000); // 0.1 GB
        report("disk image not rewritten, that needs %u.%u GB of free space and there are %u.%u GB",
               need / 10, need % 10, have / 10, have % 10);
        goto done;
    }
    const uint32_t before = noted.count = (uint32_t)file_pieces(in, st.st_size, UINT32_MAX);
    noted.failed++;
    if (setxattr(from, PIECES_NOTE, &noted, sizeof noted, 0, XATTR_NOFOLLOW) || copy_file(from, to, st.st_size) ||
        (out = open(to, O_RDWR | O_NOFOLLOW)) < 0) goto failed;
    // Some attributes of the system can't be copied. They don't matter.
    (void)fcopyfile(in, out, NULL, COPYFILE_METADATA);
    noted = (struct pieces){(uint32_t)file_pieces(out, st.st_size, UINT32_MAX), 0};
    if (fsetxattr(out, PIECES_NOTE, &noted, sizeof noted, 0, 0) || inject("repair") || durable(out)) goto failed;
    report("rewrote a fragmented disk image, %u instead of %u pieces", noted.count, before);
    rc = 0;
failed:
    if (rc) report("could not rewrite the disk image - %s", strerror(errno));
done:
    if (out >= 0) close(out);
    close(in);
    return rc;
}
