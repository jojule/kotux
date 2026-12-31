// SPDX-License-Identifier: GPL-2.0-only
// Break a disk image into pieces as saves do. Then repair it in rounds, let each step fail,
// and exchange the live disk for the copy. The argument is an empty folder on APFS.
//
// The files are real, but where their parts lie comes from a model, because that depends on
// the free space of the volume. APFS moves what is written while a clone exists, and keeps the
// borders of its pieces. What is written into a hole lies in one piece, if free space does.
#define KOTUX_TESTING
#include <CommonCrypto/CommonDigest.h>
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/clonefile.h>
#include <sys/file.h>
#include <sys/mount.h>
#include <sys/param.h>
#include <sys/stat.h>
#include <sys/xattr.h>

// What checkpoint.c defines before it includes the repair
#define SECOND 1000000000ULL
static _Atomic uint64_t skipped = 1; // The test's own clock. It only moves when the test says so.
#define RAW_NOW() ((uint64_t)skipped)
#define PAGE 4096u
enum { BLOCK = 1 << 20, PART = 16384, BLOCKS = 64, DATA = 48 * BLOCK, SIZE = BLOCKS * BLOCK };
typedef unsigned char Digest[CC_SHA256_DIGEST_LENGTH];
struct record { uint64_t generation, disk_bytes; Digest disk[BLOCKS]; };
static struct { char disk[PATH_MAX]; int slot, disk_error; struct record *last; bool failed, unwritten; bool frozen[BLOCKS]; size_t disk_bytes; } store = {.disk_bytes = SIZE};
static int kotux_output_fd, kotux_disk_fd = -1, lost;
static void machine_disk_failed(void) { lost++; store.disk_error = EIO; }
static int fail(int error) { errno = error; return -1; }
static bool interrupted;
static int inject(const char *stage) { (void)stage; return interrupted ? fail(EINTR) : 0; }
static void uncached(int fd) { (void)fcntl(fd, F_NOCACHE, 1); }
static int exact(const char *path, size_t size, int flags) { (void)size; return open(path, flags | O_NOFOLLOW); }
static void path(char *out, int slot, const char *file) {
    if (slot < 0) strcpy(out, file);
    else snprintf(out, PATH_MAX, "%d.%s", slot, file);
}

enum { PARTS = SIZE / PART, FILES = 400 };
static struct layout { ino_t inode; int64_t place[PARTS]; } layouts[FILES]; // -1 is a hole
static int known;
static int64_t last_place = 1000;
static long crumbs; // So many parts of free space lie alone, and they are used first.
static struct layout *layout_of(int fd) {
    struct stat st;
    assert(!fstat(fd, &st));
    for (int i = known; i--;) if (layouts[i].inode == st.st_ino) return &layouts[i];
    assert(known < FILES);
    layouts[known].inode = st.st_ino;
    memset(layouts[known].place, -1, sizeof layouts->place);
    return &layouts[known++];
}
static void place(int fd, off_t at, size_t size, bool data) {
    struct layout *file = layout_of(fd);
    int64_t before = -1; // where the part in front was, if this write has moved it
    for (int i = at / PART; i < (int)((at + size + PART - 1) / PART); i++) {
        const int64_t old = file->place[i];
        const bool joined = i > at / PART && (old < 0 ? before < 0 : old == before + 1);
        if (crumbs > 0 && data) crumbs--, last_place++;
        else if (!joined) last_place++;
        file->place[i] = data ? ++last_place : -1;
        before = old;
    }
}
static void same_places(int from, const char *name) {
    int fd = open(name, O_RDONLY);
    struct layout *source = layout_of(from);
    memcpy(layout_of(fd)->place, source->place, sizeof source->place);
    close(fd);
}
static int clone_file(int fd, const char *name) {
    int rc = fclonefileat(fd, AT_FDCWD, name, 0);
    if (!rc) same_places(fd, name);
    return rc;
}

// What goes wrong, and when the guest wants something again
static int intruder; // where another process puts a file of its own in place of the copy
static atomic_bool crowded;
static bool blind, no_map_of_holes, no_holes, no_clone, no_exchange, no_descriptor, no_flush;
static int no_return; // The exchange can be made, but not undone.
static int reads_until_error = INT_MAX, writes_until_error = INT_MAX, bad_write, idle_for = INT_MAX;
static atomic_int asked;
static uint64_t pace = SECOND / 1000; // The repair asks once per block, which takes this long.
static int cut_after = INT_MAX;
static bool guest_idle(void);
static atomic_int kotux_state = 1; // 3 is a cut
static bool in_round(void);
static uint64_t slow_write; // Each block that a round writes takes so long.
static void repair_stop(void);
static int full_io(int fd, void *bytes, size_t size, off_t at, bool writing) {
    int *left = writing ? &writes_until_error : &reads_until_error;
    if (*left != INT_MAX && !(*left)--) return fail(writing ? ENOSPC : EIO);
    if (writing && bad_write && !--bad_write) at ^= PART; // It ends up in the wrong place.
    if (writing && in_round()) skipped += slow_write;
    if (writing) place(fd, at, size, true);
    return (writing ? pwrite(fd, bytes, size, at) : pread(fd, bytes, size, at)) != (ssize_t)size;
}
static int test_fstatfs(int fd, struct statfs *fs) {
    int rc = fstatfs(fd, fs);
    if (crowded) fs->f_bavail = 150000000 / fs->f_bsize;
    return rc;
}
static int test_statfs(const char *file, struct statfs *fs) {
    int rc = statfs(file, fs);
    fs->f_bavail = (crowded ? 7ULL : 9ULL) * 1024 * BLOCK / fs->f_bsize;
    return rc;
}
static int map_calls, all_map_calls;
static bool stop_in_scan, no_memory;
static uint64_t slow_scan;  // The first look at an image takes so long.
static int test_fcntl(int fd, int command, ...) {
    va_list args;
    va_start(args, command);
    long argument = va_arg(args, long);
    va_end(args);
    if (blind && command == F_LOG2PHYS_EXT) return fail(EPERM);
    if (no_holes && command == F_PUNCHHOLE) return fail(ENOTSUP);
    if (command == F_PUNCHHOLE) {
        const struct fpunchhole *hole = (void *)argument;
        place(fd, hole->fp_offset, hole->fp_length, false);
    }
    if (command == F_LOG2PHYS_EXT) {
        struct log2phys *map = (void *)argument;
        all_map_calls++;
        if (in_round()) { // not when the test itself counts pieces
            map_calls++;
            if (stop_in_scan) stop_in_scan = false, repair_stop();
            skipped += slow_scan;
            slow_scan = 0;
        }
        const int64_t *file = layout_of(fd)->place;
        const off_t at = map->l2p_devoffset, end = at + map->l2p_contigbytes;
        int i = at / PART;
        const int64_t first = file[i];
        while ((off_t)(i + 1) * PART < end && file[i + 1] == (first < 0 ? -1 : file[i] + 1)) i++;
        if (first < 0 && no_map_of_holes) return fail(ERANGE);
        map->l2p_contigbytes = MIN((off_t)(i + 1) * PART, end) - at;
        map->l2p_devoffset = first < 0 ? -1 : first * PART + at % PART;
        return 0;
    }
    return fcntl(fd, command, argument);
}
static uint64_t slow_clone; // The next one takes so long.
static int test_clone(int fd, int folder, const char *name, uint32_t flags) {
    if (in_round()) {
        skipped += slow_clone;
        slow_clone = 0;
    }
    int rc = no_clone ? fail(ENOSPC) : fclonefileat(fd, folder, name, flags);
    if (!rc) same_places(fd, name);
    return rc;
}
static int test_rename(const char *from, const char *to, unsigned flags) {
    if (intruder == 2) {
        intruder = 0;
        assert(!rename(from, "stolen") && !clonefile("stolen", from, 0));
    }
    if (no_return && !--no_return) return fail(EIO);
    return no_exchange ? fail(EIO) : renamex_np(from, to, flags);
}
static int searches; // for a hole, which take long
static off_t test_lseek(int fd, off_t at, int whence) {
    searches += whence == SEEK_HOLE;
    return lseek(fd, at, whence);
}
static bool no_map; // of its own for a clone
static bool copy_map(int fd) {
    char sector[512];
    assert(fd != kotux_disk_fd); // The live disk never needs one for this.
    return no_map ? fail(EIO), false : pread(fd, sector, sizeof sector, 0) == sizeof sector &&
        pwrite(fd, sector, sizeof sector, 0) == sizeof sector;
}
static int test_dup2(int from, int to) { return no_descriptor ? fail(EINTR) : dup2(from, to); }
static int test_fsync(int fd) { return no_flush ? fail(EIO) : fsync(fd); }
static void *test_malloc(size_t size) { return no_memory && size == BLOCK ? (errno = ENOMEM, NULL) : malloc(size); }
#define fstatfs test_fstatfs
#define statfs(file, fs) test_statfs(file, fs)
#define fcntl test_fcntl
#define fclonefileat test_clone
#define renamex_np test_rename
#define dup2 test_dup2
#define fsync test_fsync
#define lseek test_lseek
#define malloc test_malloc
#include "repair.inc"
#undef malloc
#undef lseek
static bool in_round(void) { return repair.state == BUSY; }
static void repair_stop(void) { repair.stop = true; }
static bool guest_idle(void) {
    skipped += pace;
    if (cut_after != INT_MAX && !--cut_after) cut_after = INT_MAX, repair.stop = true;
    return asked++ < idle_for;
}
#undef fstatfs
#undef statfs
#undef fcntl
#undef fclonefileat
#undef renamex_np
#undef dup2
#undef fsync

// The caller of the exchange in a cut
static struct { pthread_mutex_t file; } flushes = {PTHREAD_MUTEX_INITIALIZER};
static atomic_uint disk_state;
static int disk_hash(int fd, const struct record *r, bool compare) { (void)fd, (void)r, (void)compare; return 0; }
static int clone_fd(int from, const char *to) { unlink(to); return clone_file(from, to); }
static int clone_slot(int from, const char *suffix, const char *to, size_t size) {
    char source[PATH_MAX];
    path(source, from, suffix);
    int fd = exact(source, size, O_RDONLY), rc = clone_fd(fd, to);
    return close(fd) || rc ? -1 : 0;
}
#include "clonedisk.inc"

static char data[SIZE], read_back[SIZE]; // the end stays a hole
static struct record saved;

static int opened(const char *file) {
    int fd = open(file, O_RDWR);
    assert(fd >= 0);
    return fd;
}
static bool exists(const char *file) { return !access(file, F_OK); }
static ino_t inode(const char *file) {
    struct stat st;
    assert(!stat(file, &st));
    return st.st_ino;
}
static long pieces(const char *file) {
    const bool was = blind;
    int fd = opened(file);
    blind = false;
    long count = file_pieces(fd, 0, SIZE, NULL, NULL);
    assert(!errno && !close(fd));
    blind = was;
    return count;
}
// Has the repair written this to the console since the last look?
static bool said(const char *text) {
    char all[600] = {0};
    assert(pread(kotux_output_fd, all, sizeof all - 1, 0) >= 0 && !ftruncate(kotux_output_fd, 0));
    return *text ? strstr(all, text) != NULL : !*all;
}
static void check(const char *file) {
    int fd = opened(file);
    assert(!full_io(fd, read_back, SIZE, 0, false) && !memcmp(data, read_back, SIZE) && !close(fd));
}
// While a clone exists, APFS moves each block that is written.
static void wear(int fd, off_t from, off_t to, int stride) {
    assert(!clone_file(fd, "clone"));
    for (off_t at = from; at < to; at += stride) assert(!full_io(fd, data + at, PART, at, true));
    assert(!fsync(fd) && !unlink("clone"));
}
// A save clones the live disk and notes the digest of each block.
static void save(void) {
    char image[PATH_MAX];
    store.slot = store.slot % 3 + 1;
    path(image, store.slot, "ext4");
    unlink(image);
    assert(!fsync(kotux_disk_fd) && !clone_file(kotux_disk_fd, image));
    for (int i = 0; i < BLOCKS; i++) CC_SHA256(data + i * (size_t)BLOCK, BLOCK, saved.disk[i]);
    saved.generation++;
}
static const char *image(void) {
    static char name[PATH_MAX];
    path(name, store.slot, "ext4");
    return name;
}
// Without what its thread does after that
static void only_round(struct round *r) {
    make_round(r);
    repair.working = false;
}
// What the thread of an automatic save does. Never touch the live disk or the saved image.
static bool left_over; // what the round has left before the deletion
static bool round_after_save(void) {
    struct round r;
    asked = 0;
    const ino_t live = inode("disk"), slot = inode(image());
    const long before = pieces("disk"), kept = pieces(image());
    left_over = false;
    if (!plan_round(&r)) return false;
    assert(repair.state == BUSY);
    only_round(&r);
    assert(repair.state == COPIED || repair.state == NO_COPY || repair.state == LEFT_OVER);
    if (repair.state == COPIED) assert(inode(COPY) == repair.copy && inode(COPY_IMAGE) == repair.image);
    if (repair.state == NO_COPY) assert(!exists(COPY) && !exists(COPY_IMAGE));
    left_over = repair.state == LEFT_OVER && exists(COPY);
    delete_copy(); // what is of no use, as the first quiet save does
    assert(exists(COPY) == (repair.state == COPIED) && exists(COPY_IMAGE) == exists(COPY) && !exists(OLD));
    assert(live == inode("disk") && slot == inode(image()) && before == pieces("disk") && kept == pieces(image()));
    check("disk");
    check(image());
    return true;
}
static void *round_thread(void *round) {
    run_round(round);
    return NULL;
}
static void next_hour(void) { skipped += 3601 * SECOND; }

// One round with something that goes wrong. It may leave nothing behind and not start again soon.
static void failing(const char *message) {
    assert(round_after_save() && repair.state == NO_COPY && said(message));
    assert(!round_after_save() && said(""));
    next_hour();
}

int main(int argc, char **argv) {
    assert(argc == 2 && !chdir(argv[1]) && !setenv("KOTUX_WORN_DISK", "1000", 1));
    kotux_output_fd = open("console", O_RDWR | O_CREAT | O_EXCL | O_APPEND, 0600);
    assert(kotux_output_fd >= 0);
    int descriptors = 0;
    for (int i = 0; i < 256; i++) descriptors += fcntl(i, F_GETFD) >= 0;
    strcpy(store.disk, "disk");
    store.last = &saved;
    saved.disk_bytes = SIZE;
    arc4random_buf(data, DATA);
    int fd = open("disk", O_RDWR | O_CREAT | O_EXCL, 0600);
    assert(fd >= 0);
    (void)fcntl(fd, F_SETPROTECTIONCLASS, 1); // not the default. Not every disk has classes
    const int protection = fcntl(fd, F_GETPROTECTIONCLASS);
    // A block with little data, one that is all hole, and one with holes between data. APFS
    // fills small holes with zeros, so make them at the end.
    memset(data + 5 * BLOCK, 0, 3 * BLOCK);
    arc4random_buf(data + 5 * BLOCK + PART, PART);
    for (int k = 0; k < 8; k++) arc4random_buf(data + 7 * BLOCK + 8 * k * PART, 4 * PART);
    assert(!fchmod(fd, 0640) && !ftruncate(fd, SIZE) && !full_io(fd, data, DATA, 0, true) && !fsync(fd));
    for (int k = -1; k < 8; k++) {
        struct fpunchhole hole = {.fp_offset = 7 * BLOCK + (8 * k + 4) * PART, .fp_length = 4 * PART};
        if (k < 0) hole = (struct fpunchhole){.fp_offset = 6 * BLOCK, .fp_length = BLOCK};
        assert(!test_fcntl(fd, F_PUNCHHOLE, &hole));
    }
    assert(!fsetxattr(fd, "org.kotux.test", "mark", 4, 0, 0) && !fsync(fd));
    kotux_disk_fd = fd;
    assert(!flock(fd, LOCK_EX | LOCK_NB));
    save();

    // Holes are no pieces, whether the system describes them or not. The first piece of a
    // range counts, the ones after holes don't.
    fd = opened("disk");
    assert(file_pieces(fd, 6 * BLOCK, 7 * BLOCK, NULL, NULL) == 0 && !errno);
    assert(file_pieces(fd, 7 * BLOCK, 8 * BLOCK, NULL, NULL) <= 3 && !errno); // instead of 8
    assert(file_pieces(fd, DATA, SIZE, NULL, NULL) == 0 && !errno);
    no_map_of_holes = true;
    assert(file_pieces(fd, 6 * BLOCK, 7 * BLOCK, NULL, NULL) == 0 && !errno);
    assert(file_pieces(fd, 7 * BLOCK, 8 * BLOCK, NULL, NULL) <= 3 && !errno); // instead of 8
    assert(file_pieces(fd, DATA, SIZE, NULL, NULL) == 0 && !errno);
    no_map_of_holes = false;

    // Data and holes, asked for piece by piece. One search per stretch of data is enough:
    // one before block 6, eight in block 7 and one after it.
    struct span next = {0};
    searches = 0;
    for (off_t at = 0; at < SIZE; at += PART) {
        assert(!find_data(fd, at, &next));
        const off_t start = lseek(fd, at, SEEK_DATA), end = start < 0 ? -1 : lseek(fd, start, SEEK_HOLE);
        if (start < 0) assert(next.data == INT64_MAX && next.hole == INT64_MAX);
        else assert(next.hole == end && (next.data == start || (next.data < at && start == at)));
    }
    assert(searches == 10);
    close(fd);
    fd = kotux_disk_fd;

    // An image in few pieces stays as it is, and nobody counts them again at every save, or
    // at all while the guest doesn't write.
    assert(round_after_save() && repair.state == NO_COPY && said(""));
    assert(!round_after_save());
    next_hour();
    assert(!round_after_save() && !use_copy(true) && !round_after_save() && !use_copy(false));

    // The worst blocks come first. Blocks in one or two pieces are not written again.
    wear(fd, 8 * BLOCK, 24 * BLOCK, 2 * PART);
    wear(fd, 24 * BLOCK, 40 * BLOCK, 8 * PART);
    save();
    const long worn = pieces("disk");
    assert(worn >= 16 * 32 + 16 * 8);

    // Nothing of this counts as a repair, and nothing of it is left.
    idle_for = 0;
    assert(!round_after_save() && said(""));
    idle_for = INT_MAX;
    setenv("KOTUX_WORN_DISK", "100000", 1);
    assert(round_after_save() && repair.state == NO_COPY && said("") && !use_copy(false));
    next_hour();
    setenv("KOTUX_WORN_DISK", "500", 1);
    crowded = true; failing("could not repair the disk image - No space left on device"); crowded = false;
    blind = true; failing("could not repair the disk image - Operation not permitted"); blind = false;
    no_clone = true; failing("could not repair the disk image - No space left on device"); no_clone = false;
    no_map = true; failing("could not repair the disk image - Input/output error"); no_map = false;
    no_holes = true; failing("could not repair the disk image - Operation not supported"); no_holes = false;
    no_flush = true; failing("could not repair the disk image - Input/output error"); no_flush = false;
    interrupted = true; failing("could not repair the disk image - Interrupted system call"); interrupted = false;
    for (int n = 0; n < 9; n += 4) {
        reads_until_error = n; failing("could not repair the disk image - Input/output error"); reads_until_error = INT_MAX;
        writes_until_error = n; failing("could not repair the disk image - No space left on device"); writes_until_error = INT_MAX;
        bad_write = n + 1; failing("could not repair the disk image - Bad message"); bad_write = 0;
    }
    // A saved block that doesn't fit its digest is not repaired, wherever the fault is.
    saved.disk[20][3] ^= 1; failing("could not repair the disk image - Bad message"); saved.disk[20][3] ^= 1;
    // Free space is in small pieces: stop after a few blocks. If they are no better now, there
    // is nothing to use.
    crumbs = LONG_MAX;
    assert(repair.state == NO_COPY);
    {
        struct round r;
        asked = 0;
        assert(plan_round(&r));
        only_round(&r);
        assert(repair.state == LEFT_OVER && said("wrote 32 MiB, free space is in small pieces too, not used"));
        delete_copy();
        assert(!plan_round(&r));
    }
    next_hour();
    // If some of them are better, use them. But wait longer after each such round.
    for (int n = 0; n < 2; n++) {
        struct round r;
        crumbs = 14 * 64;
        repair.failures = n;
        assert(round_after_save() && repair.state == COPIED && said("wrote 32 MiB, free space is in small pieces too"));
        skipped += (60ULL << n) * SECOND - SECOND;
        repair.state = LEFT_OVER;
        delete_copy();
        assert(!plan_round(&r) && repair.failures == (unsigned)n + 1);
        next_hour();
    }
    crumbs = repair.failures = 0;

    // Somebody wants something while the round still looks at the image. It ends soon after that.
    map_calls = 0;
    stop_in_scan = true;
    assert(round_after_save() && repair.state == NO_COPY && !exists(COPY) && said("") && !stop_in_scan);
    assert(map_calls <= 256 && !repair.scan && !repair.failures);
    assert(round_after_save() && repair.state == COPIED && said("instead of ")); // It counts for nothing.
    assert(map_calls > 1000);
    assert(!use_copy(false));
    delete_copy();
    next_hour();
    repair.failures = 0;
    // Looking at it takes longer than a round may. Then nothing is copied, and the next rounds get
    // more time, until it is enough.
    for (int n = 0; n < 2; n++) {
        slow_scan = 5 * SECOND;
        assert(round_after_save() && repair.state == NO_COPY && !exists(COPY) && said("") && !left_over);
        assert(repair.scan == (4ULL << n) * SECOND && repair.failures == (unsigned)n + 1 && !round_after_save());
        next_hour();
    }
    slow_scan = 5 * SECOND;
    assert(round_after_save() && repair.state == COPIED && said("instead of ") && repair.scan == 8 * SECOND);
    assert(!use_copy(false));
    delete_copy();
    next_hour();
    for (int n = 0; n < 4; n++) {
        slow_scan = 60 * SECOND;
        assert(round_after_save() && repair.state == NO_COPY && repair.scan == 16 * SECOND);
        next_hour();
    }
    repair.scan = repair.failures = 0;
    // The clone takes more than all of the time, as on a busy Mac. A second is left for the repair in
    // any case, so the round is not for nothing.
    slow_clone = 3 * SECOND;
    assert(round_after_save() && repair.state == COPIED && said("instead of ") && !repair.scan);
    assert(!use_copy(false));
    delete_copy();
    next_hour();
    // Such rounds have changed nothing for the next ones. Only looking at the image may take longer. As
    // soon as that is fast again, a round has two seconds in all, and so has the one after its exchange.
    slow_scan = 5 * SECOND;
    assert(round_after_save() && repair.state == NO_COPY && repair.scan == 4 * SECOND);
    next_hour();
    slow_write = SECOND / 2;
    for (int n = 0; n < 2; n++) {
        const uint64_t before = skipped;
        assert(round_after_save() && repair.state == COPIED && said("instead of ") && !repair.scan);
        assert(skipped - before >= 2 * SECOND && skipped - before < 3 * SECOND);
        assert(use_copy(true));
        delete_copy();
        save();
        next_hour();
    }
    // Also while looking at it takes long, and storage is slow, no more than a second is for writing.
    repair.scan = 16 * SECOND;
    slow_scan = 9 * SECOND;
    const uint64_t before = skipped;
    assert(round_after_save() && repair.state == COPIED && said("instead of ") && repair.scan == 16 * SECOND);
    assert(skipped - before >= 10 * SECOND && skipped - before < 11 * SECOND);
    assert(!use_copy(false));
    delete_copy();
    next_hour();
    slow_write = repair.scan = repair.failures = 0;
    // A round repairs little of a large image. That is used all the same, or it would never get better.
    wear(fd, 0, 5 * BLOCK, 32 * PART); // The first blocks are in four pieces each.
    assert(!use_copy(false));
    save();
    slow_write = SECOND / 2;
    assert(round_after_save() && repair.state == COPIED && said("wrote 4 MiB"));
    slow_write = 0;
    assert(!use_copy(false));
    delete_copy();
    next_hour();
    repair.failures = 0;

    // A round that finds no memory still deletes what a restore has left. Nobody else would.
    assert(!clonefile("disk", COPY, 0) && !clonefile("disk", COPY_IMAGE, 0));
    repair.state = LEFT_OVER;
    no_memory = true;
    failing("could not repair the disk image - Cannot allocate memory");
    no_memory = false;
    assert(!exists(COPY) && !exists(COPY_IMAGE));

    // Time is up two seconds after the round has begun. That counts as a good round.
    pace = SECOND / 10;
    const uint64_t begun = skipped;
    assert(round_after_save() && repair.state == COPIED && !repair.scan);
    assert(skipped - begun >= 2 * SECOND && skipped - begun < 2 * SECOND + SECOND / 2);
    assert(said("instead of ") && use_copy(true) && repair.state == LEFT_OVER);
    delete_copy();
    pace = SECOND / 1000;
    save();

    // A round ends when the guest wants something. It doesn't delete its copy at once, because
    // the guest could notice that.
    // plan_round() has asked once before that.
    // Then it asks after each step that takes long, now and then while it looks at the image, and
    // once before each block.
    all_map_calls = 0;
    (void)pieces(image());
    const int first = 3 + all_map_calls / 256;
    for (int n = 1; n < first + 5; n++) {
        idle_for = n % 2 ? n : INT_MAX;
        cut_after = n % 2 ? INT_MAX : n; // The same if a cut comes, which ends the round as well.
        assert(round_after_save() && repair.state == NO_COPY && !exists(COPY));
        assert(left_over == (n >= first));
        char blocks[40];
        snprintf(blocks, sizeof blocks, "wrote %d MiB, not used", n - first);
        assert(said(n <= first ? "" : blocks));
        next_hour();
    }
    idle_for = INT_MAX;
    cut_after = INT_MAX;
    repair.failures = 0;
    // The copy and the image for the save hold the same data in fewer pieces. No other round
    // begins while they wait.
    assert(round_after_save() && repair.state == COPIED && said("wrote "));
    check(COPY);
    check(COPY_IMAGE);
    assert(pieces(COPY) < worn / 2 && pieces(COPY_IMAGE) == pieces(COPY));
    assert(!round_after_save());

    // The guest has written since that save. The copy goes, and the next round waits, longer
    // each time.
    for (int n = 0; n < 3; n++) {
        assert(!use_copy(false) && repair.state == LEFT_OVER && inode("disk") != inode(COPY) && repair.failures == (unsigned)n + 1);
        delete_copy();
        assert(repair.state == NO_COPY && !exists(COPY) && !round_after_save());
        skipped += (60ULL << n) * SECOND - SECOND;
        assert(!round_after_save());
        skipped += SECOND;
        assert(round_after_save() && repair.state == COPIED && said("disk image in "));
    }
    // A copy of an older save is just as useless, also if the guest has not written.
    saved.generation++;
    assert(!use_copy(true) && repair.state == LEFT_OVER);
    saved.generation--;
    delete_copy_later();
    while (repair.state != NO_COPY) usleep(1000);
    assert(!exists(COPY));
    next_hour();

    // The exchange fails: the live disk stays, by its name and by its descriptor.
    const ino_t live = inode("disk");
    struct stat st;
    // Another file with the name of the copy is never used, even if it is a clone of it.
    for (int n = 0; n < 4; n++) {
        assert(round_after_save() && repair.state == COPIED && said("disk image in "));
        no_exchange = n == 0;
        no_descriptor = n == 1;
        intruder = n == 2 ? 2 : 0;
        if (n == 3) assert(!rename(COPY, "stolen") && !clonefile("stolen", COPY, 0));
        assert(!use_copy(true) && repair.state == LEFT_OVER && !lost && !intruder);
        no_exchange = no_descriptor = false;
        if (n >= 2) assert(!unlink("stolen"));
        assert(!fstat(kotux_disk_fd, &st) && st.st_ino == live && inode("disk") == live);
        delete_copy();
        next_hour();
    }
    // It can't be undone either. From now on no save may be published.
    assert(round_after_save() && repair.state == COPIED && said("disk image in "));
    no_descriptor = true;
    no_return = 2;
    // The save that has tried it fails, although the image of the one before is still in reach.
    bool is_live = true;
    assert(clone_disk("8.ext4", &is_live) == -1 && errno == EIO && lost == 1 && !no_return && !exists("8.ext4"));
    assert(repair.state == LEFT_OVER);
    no_descriptor = false;
    lost = store.disk_error = 0;
    assert(!fstat(kotux_disk_fd, &st) && st.st_ino == live && !renamex_np(COPY, "disk", RENAME_SWAP) && inode("disk") == live);
    delete_copy();
    next_hour();

    // The exchange: everybody goes on with the same descriptor and name, but with the copy.
    assert(round_after_save() && repair.state == COPIED);
    assert(said("instead of "));
    const ino_t copy = inode(COPY);
    const int number = kotux_disk_fd;
    const ino_t prepared = inode(COPY_IMAGE);
    assert(use_copy(true) && repair.state == LEFT_OVER && kotux_disk_fd == number && !repair.failures);
    assert(!fstat(kotux_disk_fd, &st) && st.st_ino == copy && inode("disk") == copy && inode(COPY) == live);
    assert((st.st_mode & 0777) == 0640 && st.st_size == SIZE && fcntl(kotux_disk_fd, F_GETPROTECTIONCLASS) == protection);
    char mark[4];
    assert(fgetxattr(kotux_disk_fd, "org.kotux.test", mark, sizeof mark, 0, 0) == 4 && !memcmp(mark, "mark", 4));
    // It is locked, and goes through the page cache as before.
    int other = opened("disk");
    assert(flock(other, LOCK_EX | LOCK_NB) && errno == EWOULDBLOCK && !close(other));
    // The save gets the image that the round has prepared, but no other file.
    assert(!rename(COPY_IMAGE, "x") && !clonefile("x", COPY_IMAGE, 0) && use_image("9.ext4") && !exists("9.ext4"));
    assert(!unlink(COPY_IMAGE) && use_image("9.ext4") && !rename("x", COPY_IMAGE) && !use_image("9.ext4"));
    assert(inode("9.ext4") == prepared && !exists(COPY_IMAGE) && pieces("9.ext4") == pieces("disk"));
    check("9.ext4");
    assert(!unlink("9.ext4"));
    delete_copy();
    check("disk");
    fd = kotux_disk_fd;
    save();
    const long now = pieces("disk");
    assert(now < worn / 3 && pieces(image()) == now);
    // Holes stay holes, so the image takes no more space.
    struct stat old;
    assert(!stat("1.ext4", &old) && !fstat(fd, &st) && st.st_blocks <= old.st_blocks);
    assert(lseek(fd, 6 * BLOCK, SEEK_DATA) == 7 * BLOCK);

    // The guest goes on with it. Repair what it wears out, round by round, until little is
    // left. Then stop, and don't begin again before the image is worn.
    for (int n = 0; n < 2; n++) {
        for (int i = 0; i < 40; i++) {
            const off_t at = arc4random_uniform(DATA / PART) * (off_t)PART;
            if (at / BLOCK >= 5 && at / BLOCK < 8) continue;
            arc4random_buf(data + at, PART);
            assert(!full_io(fd, data + at, PART, at, true));
        }
        wear(fd, 8 * BLOCK, DATA, 2 * PART);
        assert(!use_copy(false));
        save();
        int rounds = 0;
        cut_after = INT_MAX;
        pace = 2 * SECOND / 26; // for about 14 blocks, after looking at the image
        // In the second pass, the first blocks fall into small pieces of free space. That
        // round is of little use and the next one waits, but there is an end to it.
        crumbs = n == 1 ? 8 * 64 : 0;
        next_hour();
        while (round_after_save() && repair.state == COPIED) {
            struct round r;
            assert(++rounds < 10);
            assert(repair.poor == (n == 1 && rounds == 1) && use_copy(true));
            delete_copy();
            asked = 0;
            assert(plan_round(&r) == !repair.poor);
            if (repair.state == BUSY) {
                end_plan(&r);
                repair.state = NO_COPY;
                repair.working = false;
            } else next_hour();
            check("disk");
            save();
        }
        assert(rounds >= 3 && !repair.begun && said("instead of "));
        assert(pieces("disk") < 500);
        next_hour();
        assert(!round_after_save() && !use_copy(false) && round_after_save() && repair.state == NO_COPY && said(""));
    }

    // An old image goes on a thread of its own.
    delete_old();
    assert(!clonefile("disk", OLD, 0));
    delete_old();
    while (exists(OLD)) usleep(1000);

    // A restore renames the live disk that the one before has replaced, if there is one. It
    // only deletes it at once if space is short. Files that another process has left wait too.
    set_previous_aside();
    delete_copy();
    for (int n = 0; n < 8; n++) {
        const int left = n % 4; // the files that another process has left
        assert(!clonefile("disk", PREVIOUS, 0));
        for (int i = 0; i < 2; i++) assert(!(left >> i & 1) || !clonefile("disk", copies[i], 0));
        const ino_t previous = inode(PREVIOUS);
        crowded = n >= 4;
        set_previous_aside();
        crowded = false;
        assert(exists(PREVIOUS) == (left == 3) && repair.state == (n >= 4 ? NO_COPY : LEFT_OVER));
        if (left < 3 && n < 4) assert(inode(copies[left & 1]) == previous);
        unlink(PREVIOUS); // as the restore does, which needs the name
        if (n < 4) {
            // They stay for a while. Then a quiet save deletes them, or a thread does because
            // a minute is over or space gets short.
            usleep(250000);
            assert(repair.state == LEFT_OVER && (exists(COPY) || exists(COPY_IMAGE)));
            if (n == 1) delete_copy();
            else if (n == 2) crowded = true;
            else skipped += 61 * SECOND;
            while (repair.state != NO_COPY) usleep(1000);
            crowded = false;
        }
        assert(!exists(COPY) && !exists(COPY_IMAGE));
    }
    usleep(250000); // Then the last thread is gone.
    check("disk");

    // The same for what a round has left, if the guest has no quiet moment. One thread is enough
    // for it, and also takes care of a file that comes later.
    for (int n = 0; n < 3; n++) {
        assert(!clonefile("disk", COPY, 0));
        repair.state = LEFT_OVER;
        delete_soon();
        delete_soon();
        usleep(150000);
        assert(repair.state == LEFT_OVER && exists(COPY) && repair.waiting);
        if (n) crowded = true;
        else skipped += 61 * SECOND;
        while (repair.state != NO_COPY || repair.waiting) usleep(1000);
        assert(!exists(COPY));
        if (n == 1) { // Without room it doesn't wait at all.
            assert(!clonefile("disk", COPY, 0));
            repair.state = LEFT_OVER;
            delete_soon();
            assert(repair.state == NO_COPY && !exists(COPY) && !repair.waiting);
        }
        crowded = false;
    }
    delete_soon();
    assert(repair.state == NO_COPY && !repair.waiting);

    // At the end of a guest nothing is left, whether a copy is finished or in work.
    wear(fd, 8 * BLOCK, DATA, 2 * PART);
    assert(!use_copy(false));
    save();
    pace = SECOND / 1000;
    next_hour();
    assert(round_after_save() && repair.state == COPIED);
    // A save fails before it gets to the exchange. Then the finished copy goes as well.
    drop_copy();
    assert(repair.state == LEFT_OVER && exists(COPY));
    drop_copy();
    delete_copy();
    assert(repair.state == NO_COPY && !exists(COPY) && !exists(COPY_IMAGE));
    drop_copy();
    assert(repair.state == NO_COPY);
    next_hour();
    assert(round_after_save() && repair.state == COPIED);
    end_repair();
    assert(repair.state == NO_COPY && !exists(COPY) && !lost);
    // The next save stops a round while it looks at the image. The thread of that round then waits for the
    // cut and asks for the guest once more. Until it has ended, that save may not begin another round. They
    // would share the flag that the end of the guest waits for.
    for (int i = 0; i < 2; i++) {
        struct round first, second;
        pthread_t thread;
        asked = 0;
        assert(plan_round(&first));
        repair.stop = true;
        kotux_state = 3;
        assert(!pthread_create(&thread, NULL, round_thread, &first));
        while (repair.state == BUSY) usleep(1000);
        usleep(30000);
        assert(repair.state == NO_COPY && repair.working && !plan_round(&second) && repair.working);
        if (i) end_repair();
        else kotux_state = 1;
        const int last = asked;
        assert(!i || !repair.working);
        pthread_join(thread, NULL);
        assert(!repair.working && repair.state == NO_COPY && (!i || asked == last));
        kotux_state = 1;
        // Only that thread was in the way.
        assert(plan_round(&second));
        run_round(&second);
        assert(!repair.working && ftruncate(kotux_output_fd, 0) == 0);
        if (repair.state == COPIED) assert(!use_copy(false));
        delete_copy();
        next_hour();
    }
    for (int i = 0; i < 8; i++) {
        struct round r;
        pthread_t thread;
        asked = 0;
        assert(plan_round(&r) && !pthread_create(&thread, NULL, round_thread, &r));
        usleep(arc4random_uniform(60000));
        end_repair();
        assert(repair.state == NO_COPY && !exists(COPY) && !exists(COPY_IMAGE));
        pthread_join(thread, NULL);
        check("disk");
        check(image());
        assert(ftruncate(kotux_output_fd, 0) == 0);
    }
    close(kotux_disk_fd);
    // Every descriptor is closed but those of the standard streams and the console.
    int open_files = 0;
    for (int i = 0; i < 256; i++) open_files += fcntl(i, F_GETFD) >= 0;
    assert(open_files == descriptors);
    for (int i = 1; i <= 3; i++) {
        char name[PATH_MAX];
        path(name, i, "ext4");
        unlink(name);
    }
    assert(!unlink("disk") && !close(kotux_output_fd) && !unlink("console"));
    puts("PASS repair of a disk image in many pieces");
}
