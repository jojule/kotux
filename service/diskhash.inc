// SPDX-License-Identifier: GPL-2.0-only
// Included by checkpoint.c and tests/diskhash.c. Hash a disk image in blocks of
// 1 MiB, or compare it with the digests of a saved state.
//
// A restore reads all data of the image while nothing else can run, so several
// threads share that work. A save has one thread: it mostly runs beside the guest
// and only hashes the blocks that have changed.
#ifndef DISK_THREADS
#define DISK_THREADS 4
#endif

struct disk_work {
    int fd;
    struct record *record;
    bool checking;
    Digest zero;
    pthread_mutex_t lock;
    off_t data;            // the first data after the blocks up to next
    unsigned next, failed; // the first block that failed, or the number of blocks
    int error;             // why it did
};
struct disk_thread {
    struct disk_work *work;
    unsigned char *buf;
    pthread_t id;
};

// The caller falls back to an older save for some errors only. So the first block
// decides, as if a single thread had read them in order. All blocks before one that
// was handed out are done or in work, and their threads finish them.
static void disk_failed(struct disk_work *work, unsigned i, int error) {
    if (i >= work->failed) return;
    work->failed = i;
    work->error = error;
}

static int disk_digest(const struct disk_work *work, unsigned i, const Digest sum) {
    if (!work->checking) memcpy(work->record->disk[i], sum, sizeof(Digest));
    else if (memcmp(work->record->disk[i], sum, sizeof(Digest))) return fail(EBADMSG);
    return 0;
}

// Pass over holes and unchanged blocks. Everything here is under the lock, as a seek
// moves the position of a descriptor that all threads use.
static bool next_block(struct disk_work *work, unsigned *block) {
    struct record *r = work->record;
    const unsigned blocks = r->disk_bytes / BLOCK;
    while (work->next < work->failed) {
        const unsigned i = work->next++;
        if (i % 8 == 0) machine_progress = 0.5 + 0.4 * i / blocks;
        if (!work->checking && store.last && !store.frozen[i]) {
            memcpy(r->disk[i], store.last->disk[i], sizeof(Digest));
            continue;
        }
        // Holes have the digest of a zero block, even if an exported
        // image subsequently materializes the zeros on another volume.
        const off_t offset = (off_t)i * BLOCK;
        if (work->data <= offset) {
            work->data = lseek(work->fd, offset, SEEK_DATA);
            if (work->data < 0) {
                if (errno == ENXIO) work->data = r->disk_bytes;
                else { disk_failed(work, i, errno); break; }
            }
        }
        if (work->data < offset + BLOCK) { *block = i; return true; }
        if (disk_digest(work, i, work->zero)) disk_failed(work, i, errno);
    }
    return false;
}

static int hash_block(const struct disk_work *work, unsigned char *buf, unsigned i) {
    if (full_io(work->fd, buf, BLOCK, (off_t)i * BLOCK, false)) return -1;
    Digest sum;
    CC_SHA256(buf, BLOCK, sum);
    return disk_digest(work, i, sum);
}

static void *hash_blocks(void *arg) {
    const struct disk_thread *thread = arg;
    struct disk_work *work = thread->work;
    unsigned i;
    pthread_mutex_lock(&work->lock);
    while (next_block(work, &i)) {
        pthread_mutex_unlock(&work->lock);
        const int rc = hash_block(work, thread->buf, i), error = errno;
        pthread_mutex_lock(&work->lock);
        if (rc) disk_failed(work, i, error);
    }
    pthread_mutex_unlock(&work->lock);
    return NULL;
}

static int disk_hash(int fd, struct record *r, bool checking) {
    struct stat st;
    // Not worth it for a small image, as in scan_hash
    const bool parallel = checking && !fstat(fd, &st) && st.st_blocks >= 128 * BLOCK / 512;
    const unsigned limit = parallel ? DISK_THREADS : 1, blocks = r->disk_bytes / BLOCK;
    struct disk_work work = {.fd = fd, .record = r, .checking = checking,
        .lock = PTHREAD_MUTEX_INITIALIZER, .failed = blocks};
    struct disk_thread threads[DISK_THREADS] = {{.work = &work, .buf = calloc(1, BLOCK)}};
    if (!threads[0].buf) return -1;
    CC_SHA256(threads[0].buf, BLOCK, work.zero);
    // The threads that start do all the work, if need be this one alone. Whole blocks
    // are read much faster than parts of them, so each thread gets a buffer for one.
    unsigned count = 1;
    for (; count < limit; count++) {
        struct disk_thread *next = &threads[count];
        *next = (struct disk_thread){.work = &work, .buf = malloc(BLOCK)};
        if (next->buf && !pthread_create(&next->id, NULL, hash_blocks, next)) continue;
        free(next->buf);
        break;
    }
    hash_blocks(&threads[0]);
    while (--count) {
        pthread_join(threads[count].id, NULL);
        free(threads[count].buf);
    }
    free(threads[0].buf);
    return work.failed < blocks ? fail(work.error) : 0;
}
