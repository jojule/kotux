// SPDX-License-Identifier: GPL-2.0-only
// Included by checkpoint.c and tests/repair.c. APFS keeps cloned files in ever
// smaller pieces. Put the disk image together again while the guest is idle.
#include <stdarg.h>
#include <sys/qos.h>

// Say on the console what a restore or the repair found and decided. Nothing else
// shows it. This calls the vsnprintf of Linux, which can't print floating point and
// crashes on it this early.
__attribute__((format(printf, 1, 2))) static void report(const char *format, ...) {
    char text[160], line[180];
    va_list args;
    va_start(args, format);
    vsnprintf(text, sizeof text, format, args);
    va_end(args);
    int n = snprintf(line, sizeof line, "\r\n[kotux] %s\r\n", text);
    (void)write(kotux_output_fd, line, n);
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

// Into how many pieces is this part of the file broken? Don't count breaks at holes,
// since a copy would still have them. If there is a list, also count how many begin in
// each block. errno is 0 unless counting fails. For a whole image this can take long, so ask
// go_on() now and then, and end with ECANCELED if it says no.
static long file_pieces(int fd, off_t at, const off_t end, uint16_t *blocks, bool (*go_on)(void)) {
    long count = 0;
    unsigned calls = 0;
    int error = 0;
    off_t next = -1;
    bool hole = false;
    while (at < end && !error) {
        if (go_on && ++calls % 256 == 0 && !go_on()) { error = ECANCELED; break; }
        struct log2phys map = {.l2p_contigbytes = end - at, .l2p_devoffset = at};
        errno = 0;
        if (fcntl(fd, F_LOG2PHYS_EXT, &map) || map.l2p_contigbytes <= 0) {
            // This can be a hole as well, depending on the system.
            const int why = errno ? errno : EIO;
            const off_t data = lseek(fd, at, SEEK_DATA);
            if (data == at || (data < 0 && errno != ENXIO)) error = why;
            hole = true;
            at = data < 0 ? end : data;
            continue;
        }
        if (map.l2p_devoffset < 0) hole = true;
        else {
            if (!hole && map.l2p_devoffset != next) {
                count++;
                if (blocks) blocks[at / BLOCK]++;
            }
            hole = false;
            next = map.l2p_devoffset + map.l2p_contigbytes;
        }
        at += map.l2p_contigbytes;
    }
    errno = error;
    return count;
}

// Each save clones the live disk. APFS then moves every block that the guest writes, so
// the image breaks into ever more pieces, for good. After a clone it also copies the list
// of them all before the next write, and the guest's writes wait for that: 0.1 s on a
// phone with 30000 pieces, 0.4 s with 116000. Reading such an image takes longer as well.
//
// Nobody can wait until the whole image is written out again. So work in short rounds
// while the guest is idle, each after an automatic save. A round clones the image of that
// save and replaces the blocks in the most pieces. It frees such a block first, because
// APFS keeps the borders of pieces that are only written again, and then compares what it
// wrote with the saved digest. The next cut puts this copy in the place of the live disk,
// if the guest has not written to that since the save. Otherwise the copy goes away, and
// little is lost. The live disk and the images of saves never change here.
//
// Nobody waits for a round, and nothing depends on it. It ends after each step if the guest
// or a save wants something. But while it copies a list of pieces or deletes an old file, APFS
// can hold up others that flush a file. So only an idle guest gets a round, and the round
// also prepares the image for the save that makes the exchange.
#define COPY "repair.tmp"       // for the live disk. After the exchange this is the old one.
#define COPY_IMAGE "repair.new" // a clone of it, for the save that makes the exchange
#define OLD "repair.old"        // whatever else is only waiting to be deleted
#define PREVIOUS "previous.ext4"
enum { WORN_DISK = 20000, WORN_BLOCK = 4, ROUND_BLOCKS = 512, POOR_BLOCKS = 32 };
#define ROUND_TIME (2 * SECOND)
enum { NO_COPY, BUSY, COPIED, LEFT_OVER };
static struct {
    atomic_int state;    // While it is BUSY, the rest belongs to one thread.
    atomic_bool stop;
    atomic_bool settled; // Nothing is worn, and the guest has not written since.
    atomic_bool waiting; // A thread will delete what is left over.
    atomic_bool working; // The thread of a round has not ended yet. It asks whether the guest is idle,
                         // also after the state is no longer BUSY. There is only one at a time.
    atomic_bool ending;  // The guest has stopped for good.
    uint64_t generation; // of the save that the copy was made from
    ino_t copy, image;   // the files that the round has made
    bool begun;          // An earlier round has left worn blocks.
    uint64_t next;       // no round before this
    uint64_t limit;      // This one has no more time after that.
    uint64_t scan;       // how long it may look at the image, if ROUND_TIME is not enough
    unsigned failures;   // rounds in a row that were of little or no use
    bool poor;           // The last one was, because free space is in small pieces too.
} repair;
struct round {
    int from; // the image of the save
    unsigned blocks;
    uint64_t generation;
    Digest *digests;
};
static bool guest_idle(void);
static bool copy_map(int fd);
// Ask this after each step that takes long.
static bool may_go_on(void) { return !repair.stop && guest_idle(); }
static bool in_time(void) { return may_go_on() && RAW_NOW() < repair.limit; }

static void rest_repair(unsigned minutes) { repair.next = RAW_NOW() + minutes * 60 * SECOND; }
// Wait longer after each round that was of no use, up to an hour.
static void back_off(void) {
    rest_repair(repair.failures < 6 ? 1u << repair.failures : 60);
    repair.failures++;
}

static void end_plan(struct round *r) {
    if (r->from >= 0) close(r->from);
    free(r->digests);
}
// Call this after an automatic save, before another one can begin or the guest can end.
static bool plan_round(struct round *r) {
    int state = repair.state;
    if (repair.working || (state != NO_COPY && state != LEFT_OVER) || repair.settled || RAW_NOW() < repair.next ||
        !guest_idle()) return false;
    char image[PATH_MAX];
    path(image, store.slot, "ext4");
    *r = (struct round){.blocks = store.last->disk_bytes / BLOCK, .generation = store.last->generation, .from = -1};
    r->digests = malloc(r->blocks * sizeof(Digest));
    if (r->digests) {
        memcpy(r->digests, store.last->disk, r->blocks * sizeof(Digest));
        r->from = exact(image, store.last->disk_bytes, O_RDONLY);
    }
    repair.stop = false;
    if (r->from >= 0 && atomic_compare_exchange_strong(&repair.state, &state, BUSY)) return repair.working = true;
    end_plan(r);
    return false;
}

static int mend_block(const struct round *r, int to, unsigned i, unsigned char *buf, struct span *next) {
    const off_t at = (off_t)i * BLOCK;
    struct fpunchhole pieces = {.fp_offset = at, .fp_length = BLOCK};
    if (fcntl(to, F_PUNCHHOLE, &pieces) || copy_range(r->from, to, buf, at, at + BLOCK, next) ||
        full_io(to, buf, BLOCK, at, false)) return -1;
    Digest sum;
    CC_SHA256(buf, BLOCK, sum);
    return memcmp(sum, r->digests[i], sizeof sum) ? fail(EBADMSG) : 0;
}

// Choose the blocks in the most pieces, about as many as a round may write. Return the
// lowest number of pieces among them, or 0 if there is little to gain.
static unsigned worst_blocks(const uint16_t *pieces, unsigned blocks, long total) {
    enum { MOST = BLOCK / PAGE };
    unsigned many[MOST + 1] = {0}, least = MOST;
    long gain = 0;
    for (unsigned i = 0; i < blocks; i++) {
        if (pieces[i] < WORN_BLOCK) continue;
        many[MIN(pieces[i], MOST)]++;
        gain += pieces[i] - 1;
    }
    if (gain < total / 8) return 0;
    for (unsigned chosen = many[least]; least > WORN_BLOCK && chosen < ROUND_BLOCKS;) chosen += many[--least];
    return least;
}

// Clone a file and give the clone a block map of its own at once. Return its descriptor.
static int clone_unshared(int from, const char *name, ino_t *inode) {
    char file[PATH_MAX];
    struct stat st;
    path(file, -1, name);
    if (fclonefileat(from, AT_FDCWD, file, 0)) return -1;
    int fd = open(file, O_RDWR | O_NOFOLLOW);
    if (fd >= 0 && !fstat(fd, &st) && copy_map(fd)) {
        *inode = st.st_ino;
        return fd;
    }
    const int error = errno;
    if (fd >= 0) close(fd);
    errno = error;
    return -1;
}

static const char *const copies[] = {COPY, COPY_IMAGE};
static void unlink_copies(void) {
    const int error = errno;
    for (int i = 0; i < 2; i++) {
        char file[PATH_MAX];
        path(file, -1, copies[i]);
        unlink(file);
    }
    errno = error;
}

static void make_round(struct round *r) {
    long worn = WORN_DISK, total, was = 0, is = 0;
#ifdef KOTUX_TESTING
    if (getenv("KOTUX_WORN_DISK")) worn = atol(getenv("KOTUX_WORN_DISK"));
#endif
    pthread_set_qos_class_self_np(QOS_CLASS_UTILITY, 0);
    int to = -1, image = -1, rc = -1;
    unsigned done = 0, least = 0;
    bool good = false, late = false;
    const uint64_t begun = RAW_NOW(), scan = repair.scan ? repair.scan : ROUND_TIME;
    repair.limit = begun + scan;
    repair.poor = false;
    struct span next = {0};
    struct statfs fs;
    // These can be the files of an earlier round or of a restore, and nobody else deletes them now.
    // So this comes first, whatever goes wrong after it.
    unlink_copies();
    uint16_t *pieces = calloc(r->blocks, sizeof *pieces);
    unsigned char *buf = malloc(BLOCK);
    if (!pieces || !buf) goto done;
    if (!in_time()) goto interrupted;
    total = file_pieces(r->from, 0, (off_t)r->blocks * BLOCK, pieces, in_time);
    if (errno == ECANCELED) goto interrupted;
    if (errno) goto done;
    if (!in_time()) goto interrupted;
    if (RAW_NOW() - begun < ROUND_TIME) repair.scan = 0; // It is fast enough again.
    // Go on for some time once it has begun, or the next few saves would start it again.
    if (total >= (repair.begun ? worn / 4 : worn)) least = worst_blocks(pieces, r->blocks, total);
    repair.begun = least;
    if (!least) { // Look again when the guest has written more, but not at every save.
        repair.settled = true;
        rest_repair(1);
        rc = 0;
        goto done;
    }
    if (fstatfs(r->from, &fs)) goto done;
    if ((uint64_t)fs.f_bavail * fs.f_bsize < 4ULL * ROUND_BLOCKS * BLOCK) { errno = ENOSPC; goto done; }
    if ((to = clone_unshared(r->from, COPY, &repair.copy)) < 0) goto done;
    uncached(to);
    // The repair gets what is left of the two seconds. On slow storage, and with a very large image,
    // that can be nothing, and then all of this was in vain. So it gets a second at least.
    repair.limit = MAX(begun + ROUND_TIME, RAW_NOW() + ROUND_TIME / 2);
    for (unsigned i = 0; i < r->blocks && done < ROUND_BLOCKS && !(repair.poor && done >= POOR_BLOCKS); i++) {
        if (pieces[i] < least) continue;
        if (!in_time()) break;
        const off_t at = (off_t)i * BLOCK;
        if (mend_block(r, to, i, buf, &next)) goto done;
        was += pieces[i];
        is += file_pieces(to, at, at + BLOCK, NULL, NULL);
        repair.poor = is > was / 2;
        done++;
    }
    if (inject("repair") || fsync(to)) goto done;
    // An exchange has its price, and an active guest shouldn't notice any of this.
    // For a large image a few hundred pieces have to do, or it would never be repaired in short rounds.
    good = was - is >= MIN(total, worn) / 50 && may_go_on();
    if (good && (image = clone_unshared(to, COPY_IMAGE, &repair.image)) < 0) goto done;
    good = good && !repair.stop;
    rc = 0;
    goto done;
interrupted: // while it looked at the image
    rc = 0;
    late = RAW_NOW() >= repair.limit;
done:
    if (rc) {
        good = false;
        report("could not repair the disk image - %s", strerror(errno));
        rest_repair(60);
    } else if (done) {
        report("disk image in %ld instead of %ld pieces, wrote %u MiB%s%s", total - was + is, total, done,
               repair.poor ? ", free space is in small pieces too" : "", good ? "" : ", not used");
        if (repair.poor || !good) back_off();
    } else if (late) {
        // The time was too short to look at this image. So the next round gets more for that. It only
        // reads, and ends as soon as anybody wants anything.
        repair.scan = MIN(2 * scan, 8 * ROUND_TIME);
        back_off();
    } else if (least) back_off(); // It has made a copy, but repaired nothing in it.
    if (image >= 0) close(image);
    if (to >= 0) close(to);
    end_plan(r);
    free(pieces);
    free(buf);
    repair.generation = r->generation;
    repair.state = good ? COPIED : least ? LEFT_OVER : NO_COPY;
}

// In a cut, when nothing uses the live disk. If the guest has not written to it since the
// save that the copy was made from, both hold the same data. Then exchange them.
static bool use_copy(bool unchanged) {
    if (!unchanged) repair.settled = false;
    if (repair.state != COPIED) return false;
    char copy[PATH_MAX];
    struct stat st;
    path(copy, -1, COPY);
    const bool same = unchanged && repair.generation == store.last->generation;
    int fd = same ? open(copy, O_RDWR | O_NOFOLLOW) : -1;
    // A process that iOS has stopped in a round, and that has lost this machine since, may
    // still use the names of the copies when it goes on. So look what they stand for, before
    // the exchange and after it.
    bool used = fd >= 0 && !fstat(fd, &st) && st.st_ino == repair.copy && !flock(fd, LOCK_EX | LOCK_NB) &&
        !renamex_np(copy, store.disk, RENAME_SWAP);
    // All host threads and Linux go on with the same descriptor.
    if (used && (lstat(store.disk, &st) || st.st_ino != repair.copy || inject("exchange") || dup2(fd, kotux_disk_fd) < 0)) {
        used = false;
        if (inject("exchange") || renamex_np(copy, store.disk, RENAME_SWAP)) machine_disk_failed();
    }
    if (fd >= 0) close(fd);
    if (!used) back_off();
    else if (!repair.poor) repair.failures = 0;
    repair.state = LEFT_OVER;
    return used;
}
// The image for the save that has made the exchange
static int use_image(const char *file) {
    char image[PATH_MAX];
    struct stat st;
    path(image, -1, COPY_IMAGE);
    return lstat(image, &st) || st.st_ino != repair.image || rename(image, file) ? -1 : 0;
}

// Deleting a file in many pieces can take half a second. So give it this name, and let a
// thread do it that nobody waits for. If there is none, or if the process ends first, the
// next start does it.
static void *unlink_file(void *file) {
    pthread_set_qos_class_self_np(QOS_CLASS_UTILITY, 0);
    unlink(file);
    free(file);
    return NULL;
}
static void delete_old(void) {
    pthread_t thread;
    char *file = malloc(PATH_MAX);
    if (!file) return;
    path(file, -1, OLD);
    if (!access(file, F_OK) && !pthread_create(&thread, NULL, unlink_file, file)) pthread_detach(thread);
    else free(file);
}

// The same for the copies. If there is no thread for them, a later save deletes them.
static void delete_copy(void) {
    int state = LEFT_OVER;
    if (!atomic_compare_exchange_strong(&repair.state, &state, BUSY)) return;
    unlink_copies();
    repair.state = NO_COPY;
}
static void *delete_thread(void *unused) {
    (void)unused;
    pthread_set_qos_class_self_np(QOS_CLASS_UTILITY, 0);
    delete_copy();
    return NULL;
}
static void delete_copy_later(void) {
    pthread_t thread;
    if (repair.state == LEFT_OVER && !pthread_create(&thread, NULL, delete_thread, NULL)) pthread_detach(thread);
}

// The first save while the guest is quiet deletes what is left over. But a guest may never be
// quiet, or have no automatic saves, and it may need the space: the file holds on to every
// block that the guest has overwritten since. So don't keep it for more than a minute, or
// once space gets short.
static bool has_room(void) {
    struct statfs fs;
    return !statfs(store.disk, &fs) && (uint64_t)fs.f_bavail * fs.f_bsize >= 16ULL * ROUND_BLOCKS * BLOCK;
}
static void *delete_in_time(void *unused) {
    (void)unused;
    pthread_set_qos_class_self_np(QOS_CLASS_UTILITY, 0);
    const uint64_t limit = RAW_NOW() + 60 * SECOND;
    while (repair.state == LEFT_OVER && RAW_NOW() < limit && has_room()) usleep(100000);
    repair.waiting = false; // before this looks again, so that no file is missed
    delete_copy();
    return NULL;
}
static void delete_soon(void) {
    pthread_t thread;
    if (repair.state != LEFT_OVER) return;
    if (has_room()) {
        if (atomic_exchange(&repair.waiting, true)) return; // One thread is enough.
        if (!pthread_create(&thread, NULL, delete_in_time, NULL)) {
            pthread_detach(thread);
            return;
        }
        repair.waiting = false;
    }
    delete_copy();
}

// A save has failed, perhaps for lack of space. Then a copy that waits for its exchange is in
// the way of the next one.
static void drop_copy(void) {
    int state = COPIED;
    atomic_compare_exchange_strong(&repair.state, &state, LEFT_OVER);
}

// A restore keeps the live disk that it replaces for file recovery, until the next one. After
// a complete repair the old one shares little with the saves, and deleting it keeps storage
// busy for a second. So a restore only renames it, as if a round had left it, unless a process
// that has ended early has left files with both names.
static void set_previous_aside(void) {
    char file[PATH_MAX], copy[PATH_MAX];
    path(file, -1, PREVIOUS);
    for (int i = 0, rc = -1; i < 2 && rc; i++) {
        path(copy, -1, copies[i]);
        rc = renamex_np(file, copy, RENAME_EXCL);
    }
    repair.state = LEFT_OVER;
    delete_soon();
}

// The thread of a save goes on with this when nobody waits for it any more, if plan_round() has said so.
static void run_round(struct round *r) {
    make_round(r);
    while (kotux_state == 3 && !repair.ending) usleep(10000);
    if (!repair.ending) { // Otherwise end_repair() deletes it, and the counters of the guest go away.
        if (guest_idle()) delete_copy();
        else delete_soon();
    }
    repair.working = false;
}

// The guest has stopped for good, and no save runs any more.
static void end_repair(void) {
    repair.stop = repair.ending = true;
    while (repair.state == BUSY || repair.working) usleep(1000);
    repair.ending = false;
    if (repair.state == COPIED) repair.state = LEFT_OVER;
    delete_copy();
    repair.next = repair.scan = repair.failures = repair.begun = repair.settled = 0;
}
