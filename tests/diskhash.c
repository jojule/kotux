// SPDX-License-Identifier: GPL-2.0-only
// Hash a disk image and check it with several threads. Then damage each block, fail
// reads, seeks and threads, and compare the result with that of a single thread.
// The argument is an empty folder on APFS.
#include <CommonCrypto/CommonDigest.h>
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/param.h>
#include <sys/stat.h>

// What checkpoint.c defines before it includes the check
enum { BLOCK = 1 << 20, BLOCKS = 200, DATA = 150 };
typedef unsigned char Digest[CC_SHA256_DIGEST_LENGTH];
struct record { uint64_t disk_bytes; Digest disk[BLOCKS]; };
static struct { struct record *last; unsigned char frozen[BLOCKS]; } store;
static _Atomic double machine_progress;
static int fail(int error) { errno = error; return -1; }

// Which thread read a block, and what goes wrong
static pthread_t reader[BLOCKS], helpers[8];
static unsigned started, start_limit, read_failure, seek_failure, slow;
static bool no_memory;
static ssize_t test_pread(int fd, void *bytes, size_t size, off_t at) {
    const unsigned i = at / BLOCK;
    reader[i] = pthread_self();
    if (i == slow) usleep(2000);
    // A read can end early. The rest of this block then fails.
    if (i == read_failure) return at % BLOCK ? fail(EIO) : pread(fd, bytes, 4096, at);
    return pread(fd, bytes, size, at);
}
static off_t test_lseek(int fd, off_t at, int whence) {
    return at / BLOCK == seek_failure ? fail(EPERM) : lseek(fd, at, whence);
}
static int test_create(pthread_t *id, const pthread_attr_t *a, void *(*run)(void *), void *arg) {
    if (started == start_limit) return EAGAIN;
    int error = pthread_create(id, a, run, arg);
    if (!error) helpers[started++] = *id;
    return error;
}
static void *test_calloc(size_t n, size_t size) { return no_memory ? errno = ENOMEM, NULL : calloc(n, size); }
static unsigned buffers; // for this many threads besides the first
static void *test_malloc(size_t size) { return started < buffers ? malloc(size) : (errno = ENOMEM, NULL); }
static int full_io(int fd, void *bytes, size_t size, off_t offset, bool writing);
#define pthread_create test_create
#define calloc test_calloc
#define malloc test_malloc
#define lseek test_lseek
#include "diskhash.inc"
#undef pthread_create
#undef calloc
#undef malloc
#undef lseek
static int full_io(int fd, void *bytes, size_t size, off_t offset, bool writing) {
    while (size) {
        ssize_t n = writing ? pwrite(fd, bytes, size, offset) : test_pread(fd, bytes, size, offset);
        if (n < 0) return -1;
        if (!n) return fail(EIO);
        size -= n;
        bytes = (char *)bytes + n;
        offset += n;
    }
    return 0;
}

static struct record saved, again;
static int fd;

static void healthy(void) {
    started = 0;
    start_limit = buffers = DISK_THREADS - 1;
    read_failure = seek_failure = slow = BLOCKS;
}
// The error of the check, or 0
static int check(void) {
    started = 0;
    const struct record before = saved;
    errno = 0;
    const int rc = disk_hash(fd, &saved, true);
    assert(!rc || (rc == -1 && errno));
    assert(!memcmp(&before, &saved, sizeof saved) && machine_progress >= 0.5 && machine_progress < 0.9);
    return rc ? errno : 0;
}
// Turn one bit around. The same again repairs it.
static void flip(off_t at, unsigned bit) {
    unsigned char byte;
    assert(pread(fd, &byte, 1, at) == 1);
    byte ^= 1 << bit;
    assert(pwrite(fd, &byte, 1, at) == 1);
}
static bool has_data(unsigned i) {
    const off_t data = lseek(fd, (off_t)i * BLOCK, SEEK_DATA);
    return data >= 0 && data < (off_t)(i + 1) * BLOCK;
}
// 0 for the thread that called the check
static unsigned who(unsigned block) {
    for (unsigned k = 0; k < started; k++) if (pthread_equal(reader[block], helpers[k])) return k + 1;
    assert(pthread_equal(reader[block], pthread_self()));
    return 0;
}

int main(int argc, char **argv) {
    assert(argc == 2 && !chdir(argv[1]));
    fd = open("disk", O_RDWR | O_CREAT | O_EXCL, 0600);
    assert(fd >= 0 && !ftruncate(fd, (off_t)BLOCKS * BLOCK) && !unlink("disk"));
    static unsigned char block[BLOCK];
    Digest expected[BLOCKS];
    saved.disk_bytes = again.disk_bytes = (uint64_t)BLOCKS * BLOCK;
    healthy();
    for (unsigned i = 0; i < BLOCKS; i++) {
        memset(block, 0, BLOCK);
        // Holes of one and of several blocks, a block with little data, and a hole at the end
        const bool hole = i == 7 || (i >= 40 && i < 44) || i >= DATA;
        if (i == 60 || i == DATA + 20) arc4random_buf(block + BLOCK / 2, 16384);
        else if (!hole) arc4random_buf(block, BLOCK);
        CC_SHA256(block, BLOCK, expected[i]);
        if (i == 60 || i == DATA + 20) assert(pwrite(fd, block + BLOCK / 2, 16384, (off_t)i * BLOCK + BLOCK / 2) == 16384);
        else if (!hole) assert(!full_io(fd, block, BLOCK, (off_t)i * BLOCK, true));
    }
    // APFS has filled the small holes with zeros by the end of this.
    assert(!fsync(fd));
    struct fpunchhole hole = {.fp_offset = 7 * BLOCK, .fp_length = BLOCK};
    assert(!fcntl(fd, F_PUNCHHOLE, &hole));
    hole.fp_offset = 40 * BLOCK;
    hole.fp_length = 4 * BLOCK;
    assert(!fcntl(fd, F_PUNCHHOLE, &hole));
    assert(lseek(fd, 7 * BLOCK, SEEK_DATA) == 8 * BLOCK && lseek(fd, 40 * BLOCK, SEEK_DATA) == 44 * BLOCK);

    // A save has a single thread. The first one hashes all, a later one what has changed.
    assert(!disk_hash(fd, &saved, false) && !started && !memcmp(saved.disk, expected, sizeof expected));
    store.last = &saved;
    store.frozen[3] = store.frozen[7] = store.frozen[DATA + 20] = store.frozen[BLOCKS - 1] = 1;
    memset(reader, 0, sizeof reader);
    assert(!disk_hash(fd, &again, false) && !started && !memcmp(again.disk, expected, sizeof expected));
    for (unsigned i = 0; i < BLOCKS; i++) assert(!reader[i] == !(i == 3 || i == DATA + 20));
    store.last = NULL;

    // The threads that start do all the work.
    for (start_limit = 0; start_limit < DISK_THREADS; start_limit++) {
        assert(!check() && started == start_limit);
        flip(100 * BLOCK, 0);
        assert(check() == EBADMSG && started == start_limit);
        flip(100 * BLOCK, 0);
    }
    healthy();
    for (buffers = 0; buffers < DISK_THREADS - 1; buffers++) assert(!check() && started == buffers);
    healthy();

    // One wrong bit in every block, at its start, at its end or in between. Go on
    // until each of the threads has found one.
    unsigned found[DISK_THREADS] = {0}, missing = DISK_THREADS;
    for (unsigned round = 0; !round || missing; round++) {
        assert(round < 100);
        for (unsigned i = 0; i < BLOCKS; i++) {
            if (!has_data(i)) continue;
            const off_t at = (off_t)i * BLOCK + (i % 3 == 0 ? 0 : i % 3 == 1 ? BLOCK - 1 : arc4random_uniform(BLOCK));
            const unsigned bit = arc4random_uniform(8);
            flip(at, bit);
            assert(check() == EBADMSG);
            if (!found[who(i)]++) missing--;
            flip(at, bit);
        }
    }
    assert(!check());

    // With errors in two blocks, either can be found first. The first block still
    // decides, because a restore only goes back to the save before for a wrong digest.
    for (unsigned round = 0; round < 40; round++) {
        const unsigned low = 101 + arc4random_uniform(20), high = low + 1 + arc4random_uniform(3);
        slow = round % 2 ? low : high;
        flip((off_t)low * BLOCK, 0);
        read_failure = high;
        assert(check() == EBADMSG);
        read_failure = BLOCKS;
        seek_failure = high;
        assert(check() == EBADMSG);
        flip((off_t)low * BLOCK, 0);
        seek_failure = BLOCKS;
        read_failure = low;
        flip((off_t)high * BLOCK, 0);
        assert(check() == EIO);
        flip((off_t)high * BLOCK, 0);
        healthy();
    }
    read_failure = 120;
    assert(check() == EIO);
    assert(disk_hash(fd, &again, false) && errno == EIO);
    healthy();
    seek_failure = 120;
    assert(check() == EPERM);
    healthy();
    no_memory = true;
    assert(check() == ENOMEM && !started);
    no_memory = false;

    // Zeros instead of a hole are the same disk. Anything else in a hole is not, and
    // neither is a hole instead of data, or a file that ends too early.
    memset(block, 0, BLOCK);
    assert(!full_io(fd, block, BLOCK, 41 * BLOCK, true) && !fsync(fd) && !check());
    flip(42 * BLOCK + 5, 3);
    assert(check() == EBADMSG);
    flip(42 * BLOCK + 5, 3);
    assert(!check());
    assert(!disk_hash(fd, &again, false) && !memcmp(again.disk, expected, sizeof expected));
    hole.fp_offset = 90 * BLOCK;
    hole.fp_length = BLOCK;
    assert(pread(fd, block, BLOCK, hole.fp_offset) == BLOCK && !fcntl(fd, F_PUNCHHOLE, &hole));
    assert(check() == EBADMSG);
    assert(!full_io(fd, block, BLOCK, hole.fp_offset, true) && !fsync(fd) && !check());
    assert(!ftruncate(fd, 140 * (off_t)BLOCK + 4096) && check() == EIO);
    assert(!ftruncate(fd, 140 * (off_t)BLOCK) && check() == EBADMSG);

    // A small image needs no other threads.
    saved.disk_bytes = 100 * BLOCK;
    assert(!ftruncate(fd, saved.disk_bytes) && !check() && !started);
    close(fd);
    puts("PASS check of a disk image by several threads");
}
