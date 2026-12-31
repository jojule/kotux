// SPDX-License-Identifier: GPL-2.0-only
// Local, same-build Darwin checkpoint store. Native execution state is never
// loaded until its local authentication tag and all data hashes validate.
#include "Operations.h"
#include "checkpoint.h"
#include "image.h"
#include "Safe.h"
#include <CommonCrypto/CommonDigest.h>
#include <CommonCrypto/CommonHMAC.h>
#include <TargetConditionals.h>
#include <mach/mach.h>
#include <mach-o/ldsyms.h>
#include <mach-o/loader.h>
#include <sys/clonefile.h>
#include <sys/file.h>
#include <sys/sysctl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/mount.h>
#include <sys/uio.h>
#include <fcntl.h>
#include <limits.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <time.h>
#include <errno.h>

#define PAGE 4096u
#define BLOCK (1u << 20)
#define MAX_PAGES (KOTUX_MAX_MIB * (BLOCK / PAGE))
_Static_assert((uint64_t)MAX_PAGES * PAGE == (uint64_t)KOTUX_MAX_MIB * BLOCK, "RAM bitmap overflow");
#define BLOCKS (DISK_MAX / BLOCK)
#define RAM_HINT ((void *)0x1800000000ULL)
#define MARKER_FORMAT 3  // Preserve halted disks and offline raw disk recovery.
#define RECORD_FORMAT 8  // Guest RAM in several files.
#define MAX_FRAMES 60
#define MAX_BATCH (16 * BLOCK / PAGE)
#define MAX_ENTRIES (32 * BLOCK / PAGE)
#define REGION_MAX 32
#define CURRENT "current"
#define RAW_NOW() clock_gettime_nsec_np(CLOCK_UPTIME_RAW)

extern void kotux_kernel_pages(unsigned char *bits);
extern void kotux_wake_timers(void);
extern void kotux_safe_resume_epoch(void);
typedef unsigned char Digest[CC_SHA256_DIGEST_LENGTH];
struct frame {
    uint32_t count;
    Digest hash;
};
struct entry {
    uint32_t page;
    Digest before;
    unsigned char data[PAGE];
};
struct record {
    uint64_t format, generation, base, extent, ram, bytes, created, disk_bytes;
    unsigned char uuid[16];
    Digest identity;
    struct machine_profile profile;
    unsigned char kernel[MAX_PAGES/8], relocated[MAX_PAGES/8], dirty[MAX_PAGES/8];
    Digest disk[BLOCKS];
    Digest ram_hash;
    uint32_t frames, entries;
    struct frame journal[MAX_FRAMES];
    uint32_t part_mib; // the size of the files that hold guest RAM
    uint32_t safe;     // KOTUX_SAFE_V3 if the guest has protected files, otherwise 0
    // Signed kernel globals follow. Restore regenerates the page hashes
    // from the snapshot and verifies their signed root.
    unsigned char globals[];
};
struct marker {
    uint64_t format, current, fallback;
};
static struct {
    char directory[PATH_MAX], disk[PATH_MAX];
    int lock, slot;
    size_t part; // of guest RAM in each file, all of it if there is only one
    struct { dev_t device; ino_t inode; } live[KOTUX_RAM_PARTS_MAX]; // files behind it
    uint64_t disk_bytes;
    atomic_int disk_error;
    unsigned char key[32], uuid[16];
    Digest identity;
    uintptr_t base, start, extent; // the first section follows the Mach-O header
    struct { void *ptr; size_t length; } regions[REGION_MAX];
    unsigned count;
    size_t fixed_size;
    struct record *last;
    atomic_uchar blocks[BLOCKS];
    unsigned char frozen[BLOCKS];
    bool force_full, shared; // the newest base shares extents with live RAM
    bool unwritten;          // The guest had not written to its disk since the last save.
    bool cloned;             // The last suspend has kept its clone of RAM. See clean.inc.
    bool failed;             // the last save did, so don't build on the one before
    _Atomic bool changed;    // Somebody has changed that one while the machine was suspended.
    uint64_t rewrite;        // when a base may next be written out in full
    int sync_error; // from flushing files before the pause
    uint64_t last_cut, saved_cut, deadline;
    _Atomic uint64_t activity; // A round reads it while the next cut sets it.
    unsigned idle;
    uint64_t rest, due; // when the rest ends, and when a save was first due after the cut
    size_t written;     // by the last save
} store = { .lock = -1 };
static pthread_mutex_t irq = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t transaction = PTHREAD_MUTEX_INITIALIZER;
// Higher priority requests take precedence over a concurrent periodic save.
enum { SAVE = 1, SUSPEND, QUIESCE };
// A single exchange claims both the highest priority and the original
// enqueue time. Uptime is in ns, so reserve its low two bits for priority.
#define REQUEST_OP(value) ((int)((value) & 3))
#define REQUEST_TIME(value) ((value) & ~UINT64_C(3))
static atomic_uint_fast64_t request, suspend_requested, capture_wait_ms;
static atomic_int lastError;
static bool duplex_since_cut;

static void queue_request(int op) {
    uint_fast64_t old = atomic_load(&request);
    while (op > REQUEST_OP(old)) {
        if (op >= SUSPEND && REQUEST_OP(old) < SUSPEND) atomic_store(&suspend_requested, RAW_NOW());
        uint_fast64_t next = REQUEST_TIME(old ? old : RAW_NOW()) | op;
        if (atomic_compare_exchange_weak(&request, &old, next)) break;
    }
}
static pthread_cond_t resumed = PTHREAD_COND_INITIALIZER;
static pthread_mutex_t sleeping = PTHREAD_MUTEX_INITIALIZER;
static atomic_uint_fast64_t committed, saved_at, changed, duration, pause_ms, clock_offset;
static atomic_uint_fast64_t last_poll, last_wake;
static uint64_t decided; // when Linux found that a save is due
static atomic_bool pressure, ready, input_pending;
#define SECOND 1000000000ULL

#include "interactive.h"
extern struct machine *server_machine;
static atomic_uint_fast64_t desktop_input, published_cut;
// Only the checkpoint loop starts attempts. A writer cannot outlive state 3.
static uint64_t attempt;
static bool can_recheck, skipped_sync;

static void record_phase(unsigned event, unsigned detail) {
    if (server_machine && atomic_load_explicit(&server_machine->interaction.tracing, memory_order_relaxed))
        kotux_record(&server_machine->interaction, RAW_NOW(), attempt, event, detail);
}

static unsigned interaction_wait(uint64_t now) {
    if (!server_machine || pressure || request) return 0;
    struct kotux_interaction *s = &server_machine->interaction;
    // A save can still avoid input when it becomes due long after the last cut.
    // A retry can't be put off.
    const uint64_t due = !lastError && store.due > store.last_cut ? store.due - SECOND : 0;
    if (!interaction_enabled(s))
        return desktop_save_deferred(now, store.last_cut, MAX(store.last_cut, due), atomic_load(&desktop_input))
            ? KOTUX_NAVIGATION : 0;
    const uint64_t cut = atomic_load(&published_cut);
    return lastError ? 0 : interaction_delay(s, now, cut, MAX(cut, due));
}

void machine_desktop_input(void) {
    atomic_store(&desktop_input, RAW_NOW());
    machine_input();
}

void machine_input(void) { atomic_store(&input_pending, true); }

// Use instructions as well as terminal / network input, so that a build counts
// as activity. Ignore small amounts of housekeeping.
static bool cpu_active(void) {
    return machine_instructions() - store.activity >= BURST_WORK;
}

// Nothing has happened since the last cut, and nobody wants anything. Work that nobody
// waits for ends as soon as this changes.
static atomic_bool disk_written;
static bool guest_idle(void) {
    return ready && !request && !pressure && !input_pending && !disk_written && !cpu_active() &&
        !machine_audio_duplex(RAW_NOW()) && machine_spare_power();
}
static struct burst burst;
static void reset_schedule(void) {
    atomic_store(&desktop_input, 0);
    skipped_sync = can_recheck = false;
    store.activity = machine_instructions();
    burst = (struct burst){.work = store.activity, .cut = true};
    duplex_since_cut = false;
    store.last_cut = RAW_NOW();
    store.deadline = store.last_cut + SECOND;
    store.rest = store.due = 0;
    store.idle = 4;
}
static void schedule_after(uint64_t start, uint64_t finish, int error) {
    if (!error) store.saved_cut = start;
    // A slow save must never start a backlog of automatic checkpoints.
    uint64_t quiet = finish - start >= SECOND ? 2 * SECOND : SECOND / 10;
    store.deadline = finish + (error ? 15 * SECOND : quiet);
    store.rest = error ? 0 : finish + save_rest(store.written);
#ifdef KOTUX_TESTING
    if (getenv("KOTUX_NO_REST")) store.rest = 0;
#endif
}

void kotux_irq_lock(void) { pthread_mutex_lock(&irq); }
void kotux_irq_unlock(void) { pthread_mutex_unlock(&irq); }
uint64_t kotux_clock_bias(void) { return atomic_load(&clock_offset); }
uint64_t kotux_monotonic(void) { return RAW_NOW() + kotux_clock_bias(); }
void kotux_clock_resume(unsigned long then) { atomic_store(&clock_offset, then - RAW_NOW()); }

static int fail(int error) { errno = error; return -1; }
static void note(const char *message, uint64_t generation, int error) {
    char line[280], checkpoint[48] = "checkpoint";
    if (!isatty(kotux_output_fd))
        snprintf(checkpoint, sizeof checkpoint, "generation %llu", (unsigned long long)generation);
    int n = snprintf(line, sizeof line, "\r\n[kotux] %s %s%s%s\r\n",
                     message, checkpoint, error ? " - " : "", error ? strerror(error) : "");
    if (n > 0 && (size_t)n < sizeof line) (void)write(kotux_output_fd, line, n);
}

// Limit rebasing to the loaded executable. The section splitter explicitly
// excludes native POSIX adapters and everything linked by the app.
static int layout(void) {
#if TARGET_OS_VISION
    extern const struct mach_header_64 __dso_handle;
    const struct mach_header_64 *h = &__dso_handle;
#else
    const struct mach_header_64 *h = &_mh_execute_header;
#endif
    const struct load_command *cmd = (const void *)(h + 1);
    const char *save[] = {"__kotux_data", "__kotux_bss", "__kotux_common", "__once", "__init",
        "__percpu", "__percpu_first", "__percpu_shr_aln", "__cache_aligned",
        "__ro_after_init", "__meminit", "__ref"};
    store.base = (uintptr_t)h;
    store.count = 0;
    store.fixed_size = sizeof(struct record);
    uint64_t link = 0;
    for (uint32_t i = 0; i < h->ncmds; i++) {
        if (cmd->cmd == LC_UUID)
            memcpy(store.uuid, ((const struct uuid_command *)cmd)->uuid, 16);
        if (cmd->cmd == LC_SEGMENT_64) {
            const struct segment_command_64 *seg = (const void *)cmd;
            if (!strcmp(seg->segname, "__TEXT")) {
                link = seg->vmaddr;
                store.start = ((const struct section_64 *)(seg + 1))->addr - link;
            }
            if (!strcmp(seg->segname, "__DATA")) {
                store.extent = seg->vmaddr + seg->vmsize - link;
                const struct section_64 *section = (const void *)(seg + 1);
                for (uint32_t j = 0; j < seg->nsects; j++, section++) {
                    for (unsigned k = 0; k < sizeof save / sizeof save[0]; k++) {
                        if (!section->size || strncmp(section->sectname, save[k], 16)) continue;
                        if (store.count == REGION_MAX) return fail(EOVERFLOW);
                        store.regions[store.count].ptr = (void *)(store.base + section->addr - link);
                        store.regions[store.count++].length = section->size;
                        store.fixed_size += (section->size + 7) & ~7ULL;
                    }
                }
            }
        }
        cmd = (const void *)((const char *)cmd + cmd->cmdsize);
    }
    return store.count >= 6 && store.start < store.extent && store.extent < (128ULL << 20) ? 0 : fail(ENOEXEC);
}

static uint32_t safe_version(void) { return kotux_safe_roots() ? KOTUX_SAFE_V3 : 0; }
static size_t record_size(unsigned mib) {
    return store.fixed_size + (size_t)mib * (BLOCK / PAGE) * sizeof(Digest);
}
static size_t ram_bytes(const struct record *r) {
    return (size_t)r->profile.ram_mib * BLOCK;
}

// Nothing points to the Mach-O header, but it can be at 0x100000000. Then a
// small number in front of a one, such as a reference count, looks like it.
static bool within(uint64_t value, const struct record *r) {
    return value - r->base - store.start < r->extent - store.start;
}
static void adjust(void *bytes, size_t n, const struct record *r) {
    uint64_t *v = bytes;
    for (size_t i = 0; i < n / 8; i++) {
        if (within(v[i], r)) v[i] += store.base - r->base;
    }
}
static void globals(struct record *r, bool restore) {
    unsigned char *data = r->globals;
    size_t offset = 0;
    for (unsigned i = 0; i < store.count; i++) {
        void *p = store.regions[i].ptr;
        size_t length = store.regions[i].length;
        if (restore) {
            adjust(data + offset, length, r);
            memcpy(p, data + offset, length);
        } else memcpy(data + offset, p, length);
        offset += (length + 7) & ~7ULL;
    }
}

static int durable(int fd) {
    if (fsync(fd)) return -1;
    if (!fcntl(fd, F_FULLFSYNC) || errno == ENOTSUP || errno == EINVAL) return 0;
    return -1;
}
static int full_io(int fd, void *bytes, size_t size, off_t offset, bool writing) {
    while (size) {
        ssize_t n = writing ? pwrite(fd, bytes, size, offset) : pread(fd, bytes, size, offset);
        if (n < 0 && errno == EINTR) continue;
        if (n < 0) return -1;
        if (!n) return fail(EIO);
        size -= n;
        bytes = (char *)bytes + n;
        offset += n;
    }
    return 0;
}
// Each save reads and writes hundreds of MB of its files once. In the page cache
// they would push out guest RAM, which the guest then has to read back.
static void uncached(int fd) { (void)fcntl(fd, F_NOCACHE, 1); }
static int exact(const char *path, size_t length, int flags) {
    int fd = open(path, flags | O_NOFOLLOW | O_NONBLOCK);
    if (fd < 0) return -1;
    struct stat st;
    if (fstat(fd, &st) || !S_ISREG(st.st_mode) || st.st_size != (off_t)length) {
        close(fd);
        return fail(EBADMSG);
    }
    uncached(fd);
    return fd;
}
static int write_file(const char *path, void *p, size_t n, bool sign) {
    int fd = open(path, O_CREAT | O_WRONLY | O_EXCL | O_NOFOLLOW, 0600);
    if (fd < 0) return -1;
    int rc = full_io(fd, p, n, 0, true);
    if (sign && !rc) {
        Digest tag;
        CCHmac(kCCHmacAlgSHA256, store.key, 32, p, n, tag);
        rc = full_io(fd, tag, sizeof tag, n, true);
    }
    if (!rc) rc = durable(fd);
    close(fd);
    return rc;
}
static int read_file(const char *path, void *p, size_t n, bool sign) {
    int fd = exact(path, n + (sign ? sizeof(Digest) : 0), O_RDONLY);
    if (fd < 0) return -1;
    int rc = full_io(fd, p, n, 0, false);
    if (sign && !rc) {
        Digest tag, actual;
        rc = full_io(fd, tag, sizeof tag, n, false);
        CCHmac(kCCHmacAlgSHA256, store.key, 32, p, n, actual);
        if (!rc && memcmp(tag, actual, sizeof tag)) rc = fail(EBADMSG);
    }
    close(fd);
    return rc;
}
static int sync_dir(const char *dir) {
    int fd = open(dir, O_RDONLY | O_DIRECTORY | O_NOFOLLOW);
    if (fd < 0) return -1;
    int rc = fsync(fd);
    close(fd);
    return rc;
}
static void path(char *out, int slot, const char *file) {
    if (slot < 0) snprintf(out, PATH_MAX, "%s/%s", store.directory, file);
    else snprintf(out, PATH_MAX, "%s/%d.%s", store.directory, slot, file);
}

// A 4 GiB guest has 32 MiB of page digests per generation. Even two
// anonymous copies exceed the iOS extension's memory budget. Keep the
// tables in unlinked, reclaimable files. Only a suspend leaves one for the
// next start, which compares it with the signed digest before it uses it.
// Use checked writes, not writable mappings that can fault on ENOSPC.
struct digest_table {
    int fd;
    const Digest *pages;
};
static struct digest_table previous_hashes, pending_hashes, audit_hashes;
#define TABLE_BYTES (MAX_PAGES * sizeof(Digest))

static int map_table(struct digest_table *table, int fd) {
    void *pages = ftruncate(fd, TABLE_BYTES) ? MAP_FAILED : mmap(NULL, TABLE_BYTES, PROT_READ, MAP_SHARED, fd, 0);
    if (pages == MAP_FAILED) {
        const int error = errno;
        close(fd);
        return fail(error);
    }
    *table = (struct digest_table){fd, pages};
    return 0;
}

static int open_table(struct digest_table *table) {
    if (table->pages) return 0;
    char file[PATH_MAX];
    path(file, -1, "digests.XXXXXX");
    int fd = mkstemp(file);
    if (fd < 0) return -1;
    (void)unlink(file);
    return map_table(table, fd);
}

static void close_table(struct digest_table *table) {
    if (!table->pages) return;
    munmap((void *)table->pages, TABLE_BYTES);
    close(table->fd);
    table->pages = NULL;
}

// A failed save can leave arbitrary contents in the pending table. Always
// compare the complete output range, including pages absent from this cut.
static int put_hashes(struct digest_table *table, unsigned start, const Digest *data, unsigned n) {
    size_t bytes = n * sizeof(Digest);
    if (!memcmp(table->pages + start, data, bytes)) return 0;
    return full_io(table->fd, (void *)data, bytes, start * sizeof(Digest), true);
}

static void publish_hashes(void) {
    struct digest_table spare = previous_hashes;
    previous_hashes = pending_hashes;
    pending_hashes = spare;
}
static int clone_fd(int src, const char *dest) {
    if (unlink(dest) && errno != ENOENT) return -1;
    return fclonefileat(src, AT_FDCWD, dest, 0);
}

static int inject(const char *stage) {
    (void)stage;
#ifdef KOTUX_TESTING
    const char *where = getenv("KOTUX_FAULT");
    if (where && !strcmp(stage, where)) {
        if (!strcmp(stage, "full") || !strcmp(stage, "space")) return fail(ENOSPC);
        if (!strcmp(stage, "exchange") || !strncmp(stage, "note", 4)) return fail(EIO);
        _exit(77);
    }
#endif
    return 0;
}

#include "repair.inc"
#include "parts.inc"
#include "clean.inc"

// Only upgrade a cold 768 MiB Kotux image. Preserve the original before
// Linux replays its journal and runs ext4 online resize. If interrupted,
// retry without replacing any existing pre-upgrade copy.
static int grow_disk(int fd) {
    uint32_t sb[15];
    if (full_io(fd, sb, sizeof sb, 1024, false)) return -1;
    if ((sb[14] & 0xffff) != 0xef53 || sb[6] != 2 || sb[1] != TEMPLATE_SIZE / PAGE)
        return fail(EINVAL);
    if (durable(fd)) return -1;
    char original[PATH_MAX];
    path(original, -1, "before-growth.ext4");
    for (unsigned retry = 1; fclonefileat(fd, AT_FDCWD, original, 0); retry++) {
        if (errno != EEXIST) return -1;
        char name[48];
        snprintf(name, sizeof name, "before-growth-%u.ext4", retry);
        path(original, -1, name);
    }
    if (sync_dir(store.directory) || ftruncate(fd, DISK_SIZE)) return -1;
    return durable(fd);
}

static int marker(struct marker *m, bool publish) {
    char name[PATH_MAX], temp[PATH_MAX];
    path(name, -1, CURRENT);
    if (!publish) {
        if (read_file(name, m, sizeof *m, true)) return -1;
        if (m->format != MARKER_FORMAT || m->current > 3 || m->fallback > 3) return fail(EBADMSG);
        return 0;
    }
    path(temp, -1, "current.new");
    unlink(temp);
    m->format = MARKER_FORMAT;
    if (write_file(temp, m, sizeof *m, true) || rename(temp, name)) return -1;
    // Once rename succeeds a subsequent transaction must use the *new* slot
    // even if flushing the directory fails. Never reuse the live generation.
    if (sync_dir(store.directory)) return 1;
    return 0;
}

// Called on any Linux CPU, and by the threads that use the disk for it. Do not
// publish a generation after a failed read, write, short transfer or barrier.
void machine_disk_failed(void) { store.disk_error = EIO; }
void machine_disk_write(uint64_t offset, size_t size) {
    if (offset >= store.disk_bytes || !size || size > store.disk_bytes - offset) return;
    disk_written = true;
    for (size_t i = offset / BLOCK; i <= (offset + size - 1) / BLOCK; i++)
        store.blocks[i] = 1;
}

#include "diskhash.inc"

#define TEST(bits,i) ((bits)[(i) >> 3] & (1 << ((i) & 7)))
#define SET(bits,i) ((bits)[(i) >> 3] |= (1 << ((i) & 7)))

static void relocation(struct record *r, unsigned i, const unsigned char *page) {
    if (!TEST(r->kernel, i)) return;
    for (unsigned k = 0; k < PAGE; k += 8) {
        uint64_t word;
        memcpy(&word, page + k, sizeof word);
        if (within(word, r)) { SET(r->relocated, i); break; }
    }
}

static int ram_root(struct record *r, const struct digest_table *table, bool checking) {
    Digest sum;
    CC_SHA256(table->pages, (CC_LONG)(ram_bytes(r) / PAGE * sizeof(Digest)), sum);
    if (!checking) memcpy(r->ram_hash, sum, sizeof sum);
    else if (memcmp(r->ram_hash, sum, sizeof sum)) return fail(EBADMSG);
    return 0;
}

// Take over the table that a finished suspend has left, if it is the one of this save.
// forget_clean() removes its name before the guest goes on.
static int load_table(struct record *r) {
    char file[PATH_MAX];
    struct digest_table left = {0};
    struct stat st;
    path(file, -1, CLEAN_DIGESTS);
    int fd = open(file, O_RDWR | O_NOFOLLOW);
    if (fd < 0) return -1;
    if (fstat(fd, &st) || !S_ISREG(st.st_mode) || st.st_size < (off_t)(ram_bytes(r) / PAGE * sizeof(Digest))) {
        close(fd);
        return fail(EBADMSG);
    }
    if (map_table(&left, fd)) return -1;
    if (ram_root(r, &left, true)) {
        close_table(&left);
        return -1;
    }
    close_table(&pending_hashes);
    pending_hashes = left;
    return 0;
}

// Hash even kernel writes that bypass the CPU client. Each range owns
// whole bitmap bytes. All seeks are absolute and reads use pread.
#define RANGE_PAGES (8 * BLOCK / PAGE)
_Static_assert(RANGE_PAGES % 8 == 0 && (256 * BLOCK / PAGE) % RANGE_PAGES == 0, "hash ranges");
struct hash_work {
    const char *set;
    struct record *record;
    struct digest_table *table;
    bool checking;
    atomic_uint next, dirty;
    atomic_int error;
};
static void *hash_ranges(void *arg) {
    struct hash_work *work = arg;
    struct record *r = work->record;
    struct part_file files = part_set(work->set, ram_bytes(r), O_RDONLY);
    unsigned char *buf = calloc(1, BLOCK);
    if (!buf) { work->error = ENOMEM; return NULL; }
    Digest zero;
    CC_SHA256(buf, PAGE, zero);
    const size_t bytes_total = ram_bytes(r);
    struct span next = {0};
    unsigned dirty = 0, i = 0, stop = 0, part = UINT_MAX;
    while (!work->error) {
        if (i == stop) {
            i = atomic_fetch_add(&work->next, RANGE_PAGES);
            if (i >= bytes_total / PAGE) break;
            stop = i + RANGE_PAGES;
        }
        // A range lies in one file. There is a hole on both sides of its window.
        off_t offset = (off_t)i * PAGE;
        int fd = part_fd(&files, offset);
        if (files.index != part) next = (struct span){0};
        part = files.index;
        if (fd < 0 || find_data(fd, offset, &next)) { work->error = errno; break; }
        bool hole = next.data > offset;
        off_t end = hole ? next.data : next.hole;
        if (end == INT64_MAX) end = bytes_total;
        if (end <= offset || (uint64_t)end > bytes_total || end % PAGE) { work->error = EIO; break; }
        size_t bytes = end - offset;
        if (bytes > BLOCK) bytes = BLOCK;
        if (bytes > (stop - i) * PAGE) bytes = (stop - i) * PAGE;
        if (!hole && full_io(fd, buf, bytes, offset, false)) { work->error = errno; break; }
        Digest sums[BLOCK/PAGE];
        unsigned start = i;
        for (size_t j = 0; j < bytes; j += PAGE, i++) {
            unsigned char *sum = sums[i-start];
            // APFS can allocate a full extent of zeros after even a small
            // shared write. A full byte comparison also covers explicit zero
            // fills. The authenticated digest is identical to a sparse hole.
            static const unsigned char empty[PAGE];
            bool blank = hole || !memcmp(buf+j, empty, PAGE);
            if (blank) memcpy(sum, zero, sizeof(Digest));
            else CC_SHA256(buf+j, PAGE, sum);
            if (work->checking) continue;
            if (memcmp(store.last ? previous_hashes.pages[i] : zero, sum, sizeof(Digest))) {
                SET(r->dirty, i);
                dirty++;
            }
            if (!blank) relocation(r, i, buf+j);
        }
        if (put_hashes(work->table, start, sums, i-start)) { work->error = errno; break; }
        if (i == stop)
            atomic_fetch_add_explicit(&machine_progress, 0.4 * RANGE_PAGES * PAGE / bytes_total, memory_order_relaxed);
    }
    atomic_fetch_add(&work->dirty, dirty);
    part_close(&files);
    free(buf);
    return NULL;
}

static int scan_hash(const char *set, struct record *r, struct digest_table *table, bool checking) {
    if (open_table(table)) return -1;
    struct hash_work work = {.set = set, .record = r, .table = table, .checking = checking};
    // Bound concurrency on the phone. The writer can process all ranges
    // itself for a small image or if a helper cannot be started.
    const struct part_file files = part_set(set, ram_bytes(r), O_RDONLY);
    pthread_t helper;
    bool parallel = part_blocks(&files) >= 128 * BLOCK / 512 &&
                    !pthread_create(&helper, NULL, hash_ranges, &work);
    hash_ranges(&work);
    if (parallel) pthread_join(helper, NULL);
    if (work.error) return fail(work.error);
    if (!checking) atomic_store(&changed, work.dirty);
    return ram_root(r, table, checking);
}

#include "dirty.inc"

static bool tracked_cut(void) { return store.last && tracker.mode != SCAN; }

static int file_hash(int slot, struct record *r, bool ram, bool check) {
    if (ram) {
        const struct part_file files = part_set(slot_set(check ? 0 : slot), ram_bytes(r), O_RDONLY);
        return scan_hash(files.set, r, &pending_hashes, check) || (!check && sync_parts(&files)) ? -1 : 0;
    }
    char file[PATH_MAX];
    path(file, slot, "ext4");
    int fd = exact(file, r->disk_bytes, O_RDONLY);
    if (fd < 0) return -1;
    int rc = disk_hash(fd, r, check);
    if (!rc && !check) rc = durable(fd);
    close(fd);
    return rc;
}

// Split verification evenly between RAM and disk. Leave room for staging
// and final publication or resume. Only the machine state signals success.
static int verify_pair(int slot, struct record *r, bool check, struct cut *cut) {
    machine_progress = 0.1;
    if (cut && cut->tracked ? tracked_hash(cut, r) : file_hash(slot, r, true, check)) return -1;
    if (file_hash(slot, r, false, check)) return -1;
    machine_progress = 0.9;
    return 0;
}

// Without its digests from the suspend, all of RAM has to be read, because the saves need them.
static int check_save(int slot, struct record *r, unsigned trust) {
    if (!trust) return verify_pair(slot, r, true, NULL);
    machine_progress = 0.1;
    if (!(trust & TRUST_RAM) && file_hash(slot, r, true, true)) return -1;
#ifdef KOTUX_TESTING
    if (trust & TRUST_RAM && getenv("KOTUX_AUDIT")) {
        if (file_hash(slot, r, true, true)) _exit(79);
        fprintf(stderr, "audit trusted RAM\n");
    }
#endif
    machine_progress = 0.9;
    return 0;
}

// There is one checkpoint thread in Linux and at most one host writer, not counting
// one that has published its save and goes on with a repair.
// A regular save keeps state 3 until publication, but lets all CPUs
// continue as soon as the writer stops reading the live machine.
static pthread_mutex_t staging = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t staged = PTHREAD_COND_INITIALIZER;
static bool released;
static uint64_t release_time;

static void unfreeze(void) {
    pthread_mutex_lock(&staging);
    record_phase(KOTUX_RELEASE, 0);
    release_time = RAW_NOW();
    released = true;
    pthread_cond_signal(&staged);
    pthread_mutex_unlock(&staging);
}

static void finish_ram_flush(void);
static bool storage_busy(void);
#include "disk.inc"
#include "journal.inc"

// Neither published recovery point uses this slot.
static int spare_slot(const struct marker *m) {
    int slot = 1;
    while (slot == (int)m->current || slot == (int)m->fallback) slot++;
    return slot;
}

// Best effort. The next save replaces anything that remains.
static void discard_slot(int slot) {
    static const char *files[] = {"state", "journal", "ext4"};
    char file[PATH_MAX];
    for (unsigned i = 0; i < sizeof files / sizeof *files; i++) {
        path(file, slot, files[i]);
        unlink(file);
    }
    (void)unlink_parts(slot_set(slot));
}
// A suspend doesn't wait until the disk image is deleted. See delete_old().
static void set_image_aside(int slot) {
    char file[PATH_MAX], old[PATH_MAX];
    path(file, slot, "ext4");
    path(old, -1, OLD);
    (void)rename(file, old);
}

// A failed save shares its extents with live RAM and the live disk. As long as its
// files exist, everything that the guest writes takes new space, and on a full
// volume no later save would get far enough to replace them. Delete them, unless
// the marker names them after all.
static void discard_failed(int slot) {
    const int error = errno;
    struct marker m;
    if (marker(&m, false) ? errno == ENOENT : slot != (int)m.current && slot != (int)m.fallback)
        discard_slot(slot);
    errno = error;
}

#include "clonedisk.inc"

static int commit(bool background) {
    repair.stop = true; // A round that goes on from here is of no use.
    store.cloned = false;
    finish_requests();
    if (store.disk_error) return fail(store.disk_error);
    // A flush in the pause may not report this again.
    if (store.sync_error) return fail(store.sync_error);
    if (inject("space")) return -1;
    struct statfs stats;
    if (fstatfs(store.lock, &stats)) return -1;
    if ((uint64_t)stats.f_bavail * stats.f_bsize < store.fixed_size + MAX_BATCH * sizeof(struct entry))
        return fail(ENOSPC);
    struct marker m = {0};
    if (store.last && marker(&m, false)) return -1;
    int slot = spare_slot(&m);
    struct record *r = calloc(1, store.fixed_size);
    if (!r) return -1;
    r->format = RECORD_FORMAT;
    r->disk_bytes = store.disk_bytes;
    r->profile = machine_profile;
    r->generation = atomic_load(&committed) + 1;
    r->base = store.base;
    r->extent = store.extent;
    r->ram = (uintptr_t)kotux_ram;
    r->created = time(NULL);
    r->bytes = store.fixed_size;
    r->part_mib = store.part / BLOCK;
    r->safe = safe_version();
    memcpy(r->uuid, store.uuid, 16);
    memcpy(r->identity, store.identity, 32);
    kotux_kernel_pages(r->kernel);
    globals(r, false);
    char file[PATH_MAX];
    struct batch batch = {.background = background, .cut = {.ram.fd = -1}};
    batch.cut.tracked = tracked_cut();
    record_phase(KOTUX_ROTATE, 0);
    if (tracker_cut()) goto done;
    // No guest writes are possible before unfreeze. After that the writer
    // uses only frozen pages, immutable files, globals and these maps.
    for (unsigned i = 0; i < BLOCKS; ++i)
        store.frozen[i] = atomic_exchange_explicit(&store.blocks[i], 0, memory_order_relaxed);
    disk_written = false;
    if (batch.cut.tracked) choose_candidates(r);
    // This slot's files change one by one now. They must not look like a save.
    path(file, slot, "state");
    if (unlink(file) && errno != ENOENT) goto retry;
    if (capture_ram(slot, r, &batch) || inject("ram")) goto retry;
    record_phase(KOTUX_DISK_SYNC, 0);
    finish_unsharing();
    if (sync_disk()) goto retry;
    finish_flush();
    if (store.disk_error) { errno = store.disk_error; goto retry; }
    path(file, slot, "ext4");
    record_phase(KOTUX_DISK_CLONE, 0);
    bool live;
    if (clone_disk(file, &live) || inject("disk")) goto retry;
    if (background) {
        if (live) disk_state |= READ_ONLY;
        unfreeze();
        if (live) unshare_clone(file);
    } else if (live) disk_state |= SHARED;
#ifdef KOTUX_TESTING
    // Hold the writer of an ordinary save or, with the vCPUs stopped, of a suspend.
    path(file, -1, background ? "test-hold" : "test-hold-suspend");
    if (!access(file, F_OK)) {
        note("test staged", r->generation, 0);
        while (!access(file, F_OK)) usleep(10000);
        path(file, -1, "test-full");
        if (!unlink(file)) { errno = ENOSPC; goto retry; }
    }
#endif
    if (inject("full")) goto retry;
    if (verify_pair(slot, r, false, &batch.cut)) goto retry;
    batch.count = atomic_load(&changed);
    bool shared = store.shared;
    if (batch.incremental && batch.count <= MAX_BATCH &&
        batch.count <= MAX_ENTRIES - store.last->entries) {
        if (append_frame(slot, r, &batch.cut, batch.count, !background)) goto retry;
    } else if (!batch.cut.cloned) {
        if (write_base(slot, r, &batch.cut, &shared)) goto retry;
    } else {
        // Its pages are in storage, but the new files themselves needn't be.
        if (batch.cut.tracked && sync_parts(&batch.cut.ram)) goto retry;
        path(file, slot, "journal");
        if (unlink(file) && errno != ENOENT) goto retry;
        shared = true;
        const uint64_t settled = RAW_NOW() + 20 * SECOND;
        if (store.rewrite < settled) store.rewrite = settled;
    }
#ifdef KOTUX_TESTING
    if (audit_ram(slot, r, &batch)) goto retry;
#endif
    path(file, slot, "state");
    if (write_file(file, r, r->bytes, true) || sync_dir(store.directory) ||
        inject("state")) goto retry;
    m.current = slot;
    // The save before stays as the fallback, unless it is one that nobody can restore any more. Then
    // the one before that stays, if there is one.
    if (!store.changed || !m.fallback) m.fallback = store.slot;
    int published = marker(&m, true);
    if (published < 0) goto retry;
    publish_hashes();
    free(store.last);
    store.last = r;
    store.slot = slot;
    store.force_full = store.failed = store.changed = false;
    store.shared = shared;
    store.written = r->bytes + batch.count * (size_t)PAGE;
    close_cut(&batch);
    if (published > 0) return fail(EIO);
    // Keep two generations: this one and its fallback. The older one goes
    // now, while the CPUs run. clone_fd would do it inside the next pause.
    if (!background) set_image_aside(spare_slot(&m));
    discard_slot(spare_slot(&m));
    return 0;
retry:
    store.failed = true;
    tracker_retry();
    // Carry unpublished writes into the retry, including writes made by
    // the guest after the cut. Never clear a live bit on failure.
    for (unsigned i = 0; i < BLOCKS; ++i)
        if (store.frozen[i]) store.blocks[i] = 1;
    discard_failed(slot);
done:
    close_cut(&batch);
    free(r);
    return -1;
}

// Bound allocation independently of the unauthenticated header. read_file
// rechecks the exact length and HMAC before we use any saved dimensions.
static int read_record(const char *file, struct record **out) {
    struct stat st;
    if (lstat(file, &st)) return -1;
    // Older builds used smaller bitmaps or stored the page table here.
    // Authenticate the common header before reporting a build mismatch.
    if (!S_ISREG(st.st_mode) || st.st_size < (off_t)(offsetof(struct record, kernel) + sizeof(Digest)) ||
        st.st_size > (off_t)(record_size(KOTUX_MAX_MIB) + sizeof(Digest))) return fail(EBADMSG);
    size_t size = st.st_size - sizeof(Digest);
    struct record *r = malloc(size);
    if (!r) return -1;
    if (read_file(file, r, size, true)) goto bad;
    if (r->format != RECORD_FORMAT || r->extent != store.extent ||
        memcmp(r->uuid, store.uuid, 16)) { errno = ENOEXEC; goto bad; }
    if (size != store.fixed_size || r->bytes != size || !machine_valid(r->profile) ||
        r->disk_bytes < DISK_MIN || r->disk_bytes > DISK_MAX || r->disk_bytes % BLOCK ||
        r->frames > MAX_FRAMES || r->entries > MAX_ENTRIES || !r->part_mib || r->part_mib % 8 ||
        r->profile.ram_mib % r->part_mib || r->profile.ram_mib / r->part_mib > PARTS_MAX) {
        errno = EBADMSG;
        goto bad;
    }
    *out = r;
    return 0;
bad:
    free(r);
    return -1;
}

// An archive operation checks everything. So does a start, unless it may trust the note
// that the last suspend has left.
enum { ARCHIVED, CHECKED, TRUSTED };
static int load(int slot, struct record **out, int how) {
    const bool check_key = how != ARCHIVED;
    char file[PATH_MAX];
    struct record *r;
    path(file, slot, "state");
    if (read_record(file, &r)) return -1;
    // Neither without its protected files nor with those of another policy.
    if (check_key && (r->safe != safe_version() ||
                      memcmp(r->identity, store.identity, sizeof(Digest)))) { errno = EACCES; goto bad; }
    store.part = (size_t)r->part_mib * BLOCK;
    // An archive operation needs no client. Don't touch any file otherwise.
    if (check_key && !client_parts && store.part < ram_bytes(r)) { errno = EPROTONOSUPPORT; goto bad; }
    struct clean noted;
    unsigned trust = how == TRUSTED ? is_clean(slot, r->generation, r->disk_bytes, ram_bytes(r), &noted) : 0;
    struct part_file live = part_set("working", ram_bytes(r), O_RDWR);
    if (trust & TRUST_RAM && (load_table(r) || (noted.kind == CLONED_RAM && move_parts(CLEAN, live.set, live.bytes))))
        trust = TRUST_DISK;
    // Without the clone the restore reads the save itself and compares all of it.
    store.changed = trust & TRUST_RAM && !(trust & TRUST_SAVE);
    if (trust) report("clean suspend, %s no check", trust & TRUST_RAM ? "RAM and disk need" : "the disk image needs");
    const bool cloned = trust & TRUST_RAM && noted.kind == CLONED_RAM;
    if ((!cloned && replay(slot, r, &live, false)) || check_save(slot, r, trust)) goto bad;
    store.shared = !cloned || noted.shared;
    publish_hashes();
    *out = r;
    return 0;
bad:
    free(r);
    return -1;
}

// When the UI was killed the previous kernel can still be tearing down
// mappings, or it is in a call that clones or deletes a file in many pieces.
// That can take more than a second, and it keeps its locks until then.
// A new owner must acquire both exclusive locks before proceeding.
static int exclusive(int fd) {
    for (int attempt = 0; flock(fd, LOCK_EX | LOCK_NB); attempt++) {
        if (errno != EWOULDBLOCK || attempt == 300) return -1;
        usleep(10000);
    }
    return 0;
}

#if TARGET_OS_IOS || TARGET_OS_VISION || defined(KOTUX_TESTING)
// iOS terminates a suspended extension holding App Group locks (0xdead10cc).
// Drop them only after the writer finishes and all CPUs are parked, before
// reporting the pause to the app. Keep the descriptors and mappings alive.
static void unlock_machine(void) {
    flock(kotux_disk_fd, LOCK_UN);
    flock(store.lock, LOCK_UN);
}

static int same_file(int fd, const char *name) {
    struct stat held, current;
    if (fstat(fd, &held) || lstat(name, &current)) return -1;
    return held.st_dev == current.st_dev && held.st_ino == current.st_ino ? 0 : fail(ESTALE);
}

// A different kernel may have started and exited while we slept. Every
// boot or restore replaces guest RAM, even if the disk name didn't change.
// Never resume or export a stale machine. Don't block the UI on another owner.
static int relock_machine(void) {
    if (flock(store.lock, LOCK_EX | LOCK_NB)) return errno;
    char file[PATH_MAX];
    path(file, -1, "lock");
    int error = 0;
    if (same_file(store.lock, file) || flock(kotux_disk_fd, LOCK_EX | LOCK_NB) ||
        same_file(kotux_disk_fd, store.disk)) error = errno;
    const struct part_file live = part_set("working", kotux_ram_bytes(), 0);
    for (unsigned k = 0; !error && k < live.bytes / live.part; k++) {
        struct stat st;
        part_name(file, &live, k);
        if (lstat(file, &st) || same_part(k, &st)) error = errno;
    }
    if (error) unlock_machine();
    return error;
}
#else
static void unlock_machine(void) {}
static int relock_machine(void) { return 0; }
#endif

static int lock_machine(const char *disk, bool create) {
    if (strlen(disk) > PATH_MAX - 64) return fail(ENAMETOOLONG);
    strcpy(store.disk, disk);
    snprintf(store.directory, PATH_MAX, "%s.machine", disk);
    if (create && mkdir(store.directory, 0700) && errno != EEXIST) return -1;
    struct stat s;
    if (lstat(store.directory, &s) || !S_ISDIR(s.st_mode)) return fail(ENOTDIR);
    char file[PATH_MAX];
    path(file, -1, "lock");
    store.lock = open(file, O_RDWR | O_NOFOLLOW | O_CREAT, 0600);
    if (store.lock < 0 || exclusive(store.lock)) return -1;
    path(file, -1, "auth");
    if (read_file(file, store.key, sizeof store.key, false)) {
        if (!create || errno != ENOENT) return -1;
        char current[PATH_MAX];
        path(current, -1, CURRENT);
        if (access(current, F_OK) == 0 || errno != ENOENT) return fail(EBADMSG);
        arc4random_buf(store.key, sizeof store.key);
        if (write_file(file, store.key, sizeof store.key, false)) return -1;
    }
    return 0;
}

// The machine is fine, but the files of its last save are not. So the next save must not build on them.
static void distrust_save(void) {
    store.failed = store.changed = true;
    report("the last save may have changed since the suspend, so the next one is complete");
}
static int prepare_files(const char *disk, const char *key) {
    if (lock_machine(disk, true)) return -1;
    char file[PATH_MAX];
    struct stat s;
    CC_SHA256(key, (CC_LONG)strlen(key), store.identity);
    if (kotux_safe_roots()) {
        struct { Digest key; uint64_t policy[2]; } both;
        memcpy(both.key, store.identity, sizeof both.key);
        kotux_safe_policy(both.policy);
        CC_SHA256(&both, sizeof both, store.identity);
    }
    struct marker m;
    const bool marked = !marker(&m, false);
    if (!marked) {
        if (errno != ENOENT) return -1;
        m.current = 0;
    }
    if (m.current) {
        int slot = m.current;
        if (load(slot, &store.last, TRUSTED)) {
            if (errno != EBADMSG && errno != ENOENT) return -1;
            if (!m.fallback || load(m.fallback, &store.last, CHECKED)) return -1;
            slot = m.fallback;
            note("integrity failure, using previous", store.last->generation, 0);
        }
        machine_profile = store.last->profile;
        store.slot = slot;
        atomic_store(&saved_at, store.last->created);
        atomic_store(&committed, store.last->generation);
    }
    // A process that has ended early can leave files of a repair. They don't look like the
    // image of a save, because a client may refuse a disk that has one but no marker.
    if (!store.last) unlink_copies();
    delete_old();
    store.rewrite = 0;
    store.force_full = false;
    // RAM is fine then, but its files in the save are not. The next save must not build on them.
    if (store.changed) distrust_save();
    else store.failed = false;
    if (!store.last) {
        // Never truncate a file that a paused predecessor may still have mapped.
        if (choose_part()) return -1;
        struct part_file live = part_set("working", kotux_ram_bytes(), O_RDWR);
        if (create_parts(&live)) return -1;
        store.shared = false;
    }
    if (map_ram()) return -1;
    if (store.last) {
        char src[PATH_MAX];
        path(src, store.slot, "ext4");
        set_previous_aside();
        path(file, -1, PREVIOUS);
        if (unlink(file) && errno != ENOENT) return -1;
        if (clonefile(src, file, 0)) return -1;
    } else {
        strcpy(file, disk);
    }
    kotux_disk_fd = open(file, O_RDWR | O_NOFOLLOW);
    if (kotux_disk_fd < 0 || exclusive(kotux_disk_fd)) return -1;
    disk_state = SHARED;
    if (fstat(kotux_disk_fd, &s) || !S_ISREG(s.st_mode)) return fail(EINVAL);
    if (!store.last && s.st_size == TEMPLATE_SIZE) {
        if (grow_disk(kotux_disk_fd)) return -1;
        s.st_size = DISK_SIZE;
    }
    if (s.st_size < DISK_MIN || s.st_size > DISK_MAX || s.st_size % BLOCK ||
        (store.last && store.last->disk_bytes != s.st_size)) return fail(EINVAL);
    store.disk_bytes = s.st_size;
    if (store.last) {
        int previous = open(disk, O_RDWR | O_NOFOLLOW);
        if (previous < 0 && errno != ENOENT) return -1;
        int error = 0;
        if (previous >= 0) {
            // Preserve the pre-rollback disk for independent file recovery.
            // The guest only sees the disk paired with the restored RAM.
            if (exclusive(previous) || renamex_np(file, disk, RENAME_SWAP))
                error = errno;
            close(previous);
        } else if (rename(file, disk)) error = errno;
        if (error) return fail(error);
    }
    // Remove what an interrupted save or an older version left of guest RAM. The
    // app can offer the disks of these slots for file recovery, so keep those.
    (void)unlink_parts("verify");
    (void)unlink_parts("audit");
    for (int slot = 1; marked && slot <= 3; slot++)
        if (slot != (int)m.current && slot != (int)m.fallback) (void)unlink_parts(slot_set(slot));
    return 0;
}
#if TARGET_OS_VISION
// A framework survives a disk switch. Preserve only the same explicit set
// of Linux globals as a checkpoint, never dyld or host-library state.
static struct record *cold_boot;
static atomic_bool retiring;
extern void finish_cpu(void);

void machine_reset_checkpoint(void) {
    globals(cold_boot, true);
    machine_reset_vectors();
    memset(&store, 0, sizeof store);
    store.lock = -1;
    flushes.lost = false;
    request = lastError = 0;
    clock_offset = changed = duration = pause_ms = capture_wait_ms = 0;
    ready = retiring = pressure = input_pending = false;
    kotux_state = 0;
}
#endif

int machine_prepare(const char *disk, const char *key, bool *resume, long *delta) {
    if (layout() || prepare_files(disk, key)) return -1;
#if TARGET_OS_VISION
    if (!cold_boot) {
        cold_boot = calloc(1, store.fixed_size);
        if (!cold_boot) return fail(ENOMEM);
        cold_boot->base = store.base;
        globals(cold_boot, false);
    }
#endif
    atomic_store(&lastError, 0);
    struct record *r = store.last;
    *resume = r != NULL;
#if !TARGET_OS_VISION
    if (!kotux_image_offset) note("no room at the fixed image address,", 0, 0);
#endif
    if (forget_clean()) return -1; // RAM changes from here on.
    if (r) {
        *delta = store.base - r->base;
        // Only kernel pages with image references need writes. All other
        // pages remain file mappings, faulted in by the restored guest.
        if (*delta) for (unsigned p = 0; p < ram_bytes(r) / PAGE; p++) {
            if (TEST(r->relocated, p))
                adjust((unsigned char *)kotux_ram + p * PAGE, PAGE, r);
        }
        globals(r, true);
        if (r->safe) kotux_safe_resume_epoch();
        note("restoring", r->generation, 0);
    }
    return tracker_start(r, r && *delta);
}

// Must the guest stop as soon as possible? Then nothing but a copy of the changed
// pages helps before the pause. It flushes RAM in any case, and doing that before
// as well only costs time. Under memory pressure this is also true for RAM in a
// single file, which is flushed all the time. In several files much more can have
// changed since the last flush, and Linux can go on while that is written.
static bool urgent(void) {
    return REQUEST_OP(request) >= SUSPEND || (pressure && !split_ram());
}

// A suspend, and a save that clones RAM, need all of it in storage with the vCPUs
// parked. Ordinary saves don't flush RAM, and with automatic saves off nothing else
// does, apart from the OS every half minute. So flush it now and then to keep these
// pauses short. Not more often, because a busy guest changes the same pages again
// and again, and each flush writes them all. A page that can't be written stays in
// memory, and the next flush tries again.
//
// With RAM in a single file, do it all the time. The OS's list of changed areas can
// fill up then, see parts.inc, which can stop a vCPU for seconds. Only fsync empties
// the list, msync doesn't.
//
// Linux must not be needed for this. A vCPU that waits for the list also holds
// up the threads and timers on it. And before a cut Linux writes out its files,
// which takes much longer with a full list.
#define FLUSH_SECONDS 10
static struct {
    pthread_mutex_t lock;
    pthread_cond_t changed;
    pthread_t thread;
    bool started, held;
    atomic_bool running;
    uint64_t cpu_time; // of this process at the last look
    bool touched;      // the guest was busy since the last flush
    uint64_t last;     // when that began
} flusher = {.lock = PTHREAD_MUTEX_INITIALIZER, .changed = PTHREAD_COND_INITIALIZER};

static void *flush_ram(void *unused) {
    (void)unused;
    const struct timespec interval = {.tv_nsec = SECOND / 10};
    pthread_mutex_lock(&flusher.lock);
    while (flusher.started) {
        if (flusher.held) pthread_cond_wait(&flusher.changed, &flusher.lock);
        else pthread_cond_timedwait_relative_np(&flusher.changed, &flusher.lock, &interval);
        if (!flusher.started || flusher.held) continue;
        const uint64_t now = RAW_NOW(), cpu_time = clock_gettime_nsec_np(CLOCK_PROCESS_CPUTIME_ID);
        // Also flush once after the guest went idle. The app is often left then.
        flusher.touched |= cpu_time - flusher.cpu_time >= SECOND / 200;
        flusher.cpu_time = cpu_time;
        if (!flusher.touched || (split_ram() && now - flusher.last < FLUSH_SECONDS * SECOND)) continue;
        // While APFS copies the block map of the disk, a flush of RAM can't finish either,
        // and a vCPU that writes to one of the pages being flushed waits for it. So look
        // again later, unless the changes since the cut fill half of the smallest list.
        // A save that has only copied its pages can leave some older ones in it.
        // A repair begins with such a copy too.
        if ((disk_state & (READ_ONLY | CLOSED) || repair.state == BUSY) &&
            (split_ram() || changed_areas() < 1000)) continue;
        // Leave storage alone during a call, as automatic saves do.
        if (machine_audio_duplex(now)) continue;
        flusher.touched = false;
        flusher.last = now;
        flusher.running = true;
        pthread_mutex_unlock(&flusher.lock);
        (void)flush_live();
        pthread_mutex_lock(&flusher.lock);
        flusher.running = false;
        pthread_cond_broadcast(&flusher.changed);
    }
    pthread_mutex_unlock(&flusher.lock);
    return NULL;
}
static void start_flusher(void) {
#if TARGET_OS_OSX
    // With 32 GB of usable RAM or more, the list has 32749 entries for 8 GB. No
    // guest is that large, and flushing would only wear out storage. All other
    // devices have room for 2 GB at most.
    uint64_t memory = 0;
    size_t size = sizeof memory;
    bool enough = !sysctlbyname("hw.memsize_usable", &memory, &size, NULL, 0) && memory >= 32ULL << 30;
#ifdef KOTUX_TESTING
    if (getenv("KOTUX_FLUSH_ALWAYS")) enough = false;
#endif
    if (enough) return;
#endif
    pthread_mutex_lock(&flusher.lock);
    flusher.held = flusher.touched = false;
    flusher.last = RAW_NOW();
    if (!flusher.started) flusher.started = !pthread_create(&flusher.thread, NULL, flush_ram, NULL);
    pthread_mutex_unlock(&flusher.lock);
}
static void stop_flusher(void) {
    pthread_mutex_lock(&flusher.lock);
    const bool started = flusher.started;
    flusher.started = false;
    pthread_cond_broadcast(&flusher.changed);
    pthread_mutex_unlock(&flusher.lock);
    if (started) pthread_join(flusher.thread, NULL);
}
// Let a flush in progress finish, but don't wait forever when storage is slow. Return
// whether it has. Call this with the lock held.
static bool flusher_rests(bool also_if_urgent) {
    const uint64_t limit = RAW_NOW() + 2 * SECOND;
    const struct timespec interval = {.tv_nsec = SECOND / 10};
    while (flusher.running && RAW_NOW() < limit && (also_if_urgent || !urgent()))
        pthread_cond_timedwait_relative_np(&flusher.changed, &flusher.lock, &interval);
    return !flusher.running;
}
// A flush in progress would slow down the pause of a save.
static bool hold_flusher(bool hold) {
    pthread_mutex_lock(&flusher.lock);
    flusher.held = hold;
    if (!hold) pthread_cond_broadcast(&flusher.changed);
    const bool idle = hold ? flusher_rests(true) : !flusher.running;
    pthread_mutex_unlock(&flusher.lock);
    return idle;
}
static void finish_ram_flush(void) {
    pthread_mutex_lock(&flusher.lock);
    (void)flusher_rests(false);
    pthread_mutex_unlock(&flusher.lock);
}

// Do now, with the CPUs running, what the pause would wait for. This has a thread
// of its own. A vCPU that waits for storage holds up every program with a timer or
// other work on it, and the flusher has to go on in the meantime.
static struct {
    enum { NOTHING, RUNNING, READY } _Atomic state;
    pthread_mutex_t lock;
    bool clone;       // The save can't copy RAM
    bool incomplete;  // The rest was left out for an urgent request
    uint64_t took;    // How long all of RAM took to flush for it
    unsigned written; // Changed pages in the sample then
} preparation = {.lock = PTHREAD_MUTEX_INITIALIZER};

// Count the pages that have changed since they were written to storage, in every
// 32nd area of 256 KiB. For all of RAM that takes about a millisecond.
static unsigned sampled_changes(size_t from, size_t size) {
    enum { AREA = 256 << 10, STEP = 32 * AREA };
    const int pages = AREA / getpagesize();
    char state[AREA / PAGE];
    unsigned changed = 0;
    for (size_t at = from; at < from + size; at += STEP) {
        if (mincore((char *)kotux_ram + at, AREA, state)) continue;
        for (int p = 0; p < pages; p++)
            changed += !!(state[p] & (MINCORE_MODIFIED | MINCORE_MODIFIED_OTHER));
    }
    return changed;
}

// Leave out the rest for an urgent request. It can still be cancelled, and then this
// was no complete preparation.
static bool cut_short(void) {
    if (urgent()) preparation.incomplete = true;
    return preparation.incomplete;
}

// A clone needs all of RAM in storage, also the pages that an fsync misses because
// they are written to while it runs. The flusher goes on in the meantime, so this
// can take up to twice as long as the same amount in the pause.
static void flush_all(void) {
    enum { PART = 64 << 20 };
    const uint64_t start = RAW_NOW();
    preparation.written = 0;
    for (size_t at = 0; at < kotux_ram_bytes() && ready && !cut_short(); at += PART) {
        const size_t size = MIN(PART, kotux_ram_bytes() - at);
        preparation.written += sampled_changes(at, size);
        if (msync((char *)kotux_ram + at, size, MS_SYNC)) store.sync_error = errno;
    }
    preparation.took = RAW_NOW() - start;
    // A second pass only helps if the guest has not changed as much again.
    const unsigned changed = sampled_changes(0, kotux_ram_bytes());
    if (ready && !cut_short() && changed <= MAX(preparation.written, 64U) / 2 && flush_live())
        store.sync_error = errno;
}

// The flusher goes on until most of the work is done, because the list of changed
// areas can fill up again within a second. Then little is left for the time after.
static void *prepare_save(void *unused) {
    (void)unused;
    store.sync_error = sync_disk() ? errno : 0;
    pack.ready = false;
    if (pressure || !copies_ram() || !prepare_ram()) preparation.clone = true;
    for (;;) {
        if (preparation.clone && !store.sync_error) flush_all();
        if (!cut_short() && !store.sync_error && sync_disk()) store.sync_error = errno;
        while (!hold_flusher(true) && !cut_short()) {}
        if (preparation.clone || pressure || (copies_ram() && prepare_ram())) break;
        hold_flusher(false);
        preparation.clone = true;
    }
    // The guest may have written files while the flusher finished.
    if (!cut_short() && !store.sync_error && sync_disk()) store.sync_error = errno;
    pthread_mutex_lock(&preparation.lock);
    preparation.state = READY;
    pthread_mutex_unlock(&preparation.lock);
    return NULL;
}
static bool start_preparation(bool clone) {
    pthread_t thread;
    preparation.state = RUNNING;
    preparation.clone = clone;
    preparation.incomplete = false;
    if (pthread_create(&thread, NULL, prepare_save, NULL)) {
        preparation.state = NOTHING;
        return false;
    }
    pthread_detach(thread);
    return true;
}
// A finished one counts only once.
static int check_preparation(void) {
    pthread_mutex_lock(&preparation.lock);
    const int state = preparation.state;
    if (state == READY) preparation.state = NOTHING;
    pthread_mutex_unlock(&preparation.lock);
    return state;
}
static void finish_preparation(void) {
    while (check_preparation() == RUNNING) usleep(10000);
}

// Does a save use storage now? The flush of guest RAM doesn't count: with programs that
// change much memory it goes on nearly all the time, and storage rarely stalls for it.
static bool storage_busy(void) {
    return kotux_state != 1 || preparation.state == RUNNING || disk_state & (READ_ONLY | CLOSED) ||
        repair.state == BUSY;
}

void machine_release(void) {
    finish_preparation();
    end_repair();
    machine_finish_disk();
    stop_flusher();
    tracker_stop();
    if (kotux_ram && kotux_ram != MAP_FAILED) munmap(kotux_ram, kotux_ram_bytes());
    kotux_ram = NULL;
    if (kotux_disk_fd >= 0) close(kotux_disk_fd);
    if (store.lock >= 0) close(store.lock);
    kotux_disk_fd = store.lock = -1;
    free(store.last);
    store.last = NULL;
    close_table(&previous_hashes);
    close_table(&pending_hashes);
    close_table(&audit_hashes);
    store.slot = 0;
    machine_progress = -1;
    atomic_store(&saved_at, 0);
    atomic_store(&committed, 0);
}

static void reclaim(void) {
    if (atomic_exchange(&pressure, false) && !store.last->frames && !store.force_full) {
        madvise(kotux_ram, kotux_ram_bytes(), MADV_DONTNEED);
    }
}
// This rendezvous is host state, never part of the authenticated guest.
// Each secondary parks on its Linux stop thread. stop_machine prevents
// a new round until every participant has returned from this one.
static pthread_mutex_t barrier = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t rendezvous = PTHREAD_COND_INITIALIZER;
static pthread_cond_t arrived = PTHREAD_COND_INITIALIZER;
static unsigned parked;
void kotux_park_secondary(void) {
    pthread_mutex_lock(&barrier);
    parked++;
    // Wake only the CPU that takes the save. One that is already parked would
    // write to its stack in guest RAM until it sleeps again, which can be
    // after its pages were copied.
    pthread_cond_signal(&arrived);
    while (parked) pthread_cond_wait(&rendezvous, &barrier);
    pthread_mutex_unlock(&barrier);
#if TARGET_OS_VISION
    if (retiring) finish_cpu();
#endif
}
void kotux_wait_secondary(unsigned expected) {
    pthread_mutex_lock(&barrier);
    while (parked < expected) pthread_cond_wait(&arrived, &barrier);
    pthread_mutex_unlock(&barrier);
}
void kotux_release_secondary(void) {
    pthread_mutex_lock(&barrier);
    parked = 0;
    pthread_cond_broadcast(&rendezvous);
    pthread_mutex_unlock(&barrier);
}

#if TARGET_OS_VISION
void machine_finish_checkpoint(void) {
    if (kotux_state != 4) return;
    end_repair(); // It writes to the console, which closes soon.
    pthread_mutex_lock(&sleeping);
    retiring = true;
    kotux_state = 0;
    pthread_cond_broadcast(&resumed);
    pthread_mutex_unlock(&sleeping);
    kotux_release_secondary();
}
#endif

struct save_job {
    uint64_t start, wait;
    int operation;
    bool background;
};
static void *save_worker(void *arg) {
    // Copy the arguments before releasing the guest stack.
    const struct save_job job = *(struct save_job *)arg;
    // The CPU that started this save writes to its guest stack until it
    // sleeps. It holds this lock until then.
    pthread_mutex_lock(&staging);
    pthread_mutex_unlock(&staging);
    pthread_mutex_lock(&transaction);
    int error = commit(job.background) ? errno : 0;
    if (error && pack.size) pack_reset(false); // it can fail before it used the copy
    if (error) drop_copy();
    uint64_t finish = RAW_NOW();
    if (!job.background && !error) reclaim();
    uint64_t cut = job.background && released ? release_time : finish;
    atomic_store(&capture_wait_ms, job.wait / 1000000);
    atomic_store(&pause_ms, (cut - job.start) / 1000000);
    atomic_store(&duration, (finish - job.start) / 1000000);
    atomic_store(&lastError, error);
    if (store.last) {
        // A marker rename can succeed even if the final directory sync failed.
        if (!error) atomic_store(&saved_at, store.last->created);
        atomic_store(&committed, store.last->generation);
    }
    // A failed final directory sync may advance committed, never freshness.
    if (!error) atomic_store(&published_cut, job.start);
    record_phase(error ? KOTUX_FAILED : KOTUX_PUBLISHED, error);
    machine_progress = -1;
    // Two quiet saves in a row mean that the guest has done nothing for ten seconds.
    struct round round;
    const bool idle = job.background && !error && !job.operation && store.idle >= 8 &&
        store.unwritten && plan_round(&round);
    const bool quiet = store.idle > 4;
    if (job.background) {
        if (!released) unfreeze(); // failure before capture finished
        if (job.operation || error)
            note(error ? "save failed, retaining" : "saved", committed, error);
        schedule_after(job.start, finish, error);
        atomic_store(&kotux_state, 1);
    }
    pthread_mutex_unlock(&transaction);
    if (!job.background) {
        pthread_mutex_lock(&staging);
        released = true;
        pthread_cond_signal(&staged);
        pthread_mutex_unlock(&staging);
    }
    // Nobody waits for this thread any more, unless it has made a suspend. A flush of the
    // guest can wait for the deletion of a large file, and so can a save. So do that now only
    // while it is quiet, or if the save may have failed for lack of space. For a busy guest it
    // happens within a minute, or at once if less than 8 GiB are free.
    if (idle) run_round(&round);
    else if (!job.background) delete_copy_later();
    else if (quiet || error) delete_copy();
    else delete_soon();
    return NULL;
}
void machine_started(void) {
    // Do not guess a monotonic timestamp for a generation from another process.
    published_cut = 0;
    attempt = committed;
    machine_progress = -1;
    last_poll = RAW_NOW();
    reset_schedule();
    store.saved_cut = store.last_cut;
    atomic_store(&ready, true);
    start_flusher();
}
int machine_halted(void) {
    atomic_store(&ready, false);
    hold_flusher(true);
    // No writer may publish an older snapshot after we retire the marker.
    pthread_mutex_lock(&transaction);
    struct marker m = {0};
    finish_preparation(); // If its flush of the disk fails, the one below tries again.
    end_repair();
    machine_finish_disk();
    if (store.disk_error || durable(kotux_disk_fd) || marker(&m, true)) {
        lastError = store.disk_error ? store.disk_error : errno;
        note("could not retire", committed, lastError);
    } else lastError = 0;
    unlock_machine();
    pthread_mutex_unlock(&transaction);
    return lastError ? -1 : 0;
}
// Session shutdown must stop the guest even if storage is full. Keep the
// ordinary CLI suspend operation retryable on failure.
void kotux_quiesce(void) {
    kotux_pause_network();
    // A writer can move from saving to running between two loads.
    int state = atomic_load(&kotux_state);
    if (state == 1 || state == 3) queue_request(QUIESCE);
}
int kotux_cancel_quiesce(void) {
    uint_fast64_t pending = atomic_load(&request);
    // It can also wait for the writer of the save before it.
    int state = atomic_load(&kotux_state);
    if ((state != 1 && state != 3) || REQUEST_OP(pending) != QUIESCE ||
        !atomic_compare_exchange_strong(&request, &pending, 0))
        return EBUSY;
    if (kotux_open_network()) {
        int error = errno;
        kotux_quiesce();
        return error;
    }
    kotux_network_opened();
    return 0;
}

// Programs wait from the request for a suspend until it is done. Otherwise they go
// on changing files and memory, and writing all of that out can take minutes. iOS
// gives an app that leaves the screen about 30 seconds. After that they go on, so
// that a suspend that gets stuck can't stop them for good.
static bool programs_wait(void) {
    uint64_t limit = 30 * SECOND;
#ifdef KOTUX_TESTING
    const char *seconds = getenv("KOTUX_PROGRAMS_WAIT");
    if (seconds) limit = atoi(seconds) * SECOND;
#endif
    return RAW_NOW() - atomic_load(&suspend_requested) < limit;
}
bool kotux_suspending(void) {
    return REQUEST_OP(atomic_load_explicit(&request, memory_order_relaxed)) >= SUSPEND && programs_wait();
}

// The guest normally polls every 100 ms. If an idle guest missed its
// one-shot wakeup, recheck timers on all CPUs without waiting on a writer
// or touching a frozen snapshot. Never advance the guest clock by hand.
uint64_t kotux_check_guest(void) {
    if (!ready || kotux_state != 1) return 0;
    uint64_t poll = last_poll, now = RAW_NOW();
    if (now < poll + 2000000000ULL) return 0;
    if (now >= last_wake + 2000000000ULL && !pthread_mutex_trylock(&irq)) {
        if (ready && kotux_state == 1 && last_poll == poll) {
            last_wake = now;
            kotux_wake_timers();
        }
        pthread_mutex_unlock(&irq);
    }
    return (now - poll) / 1000000;
}
// After a changed save the machine needs a good one, also if the user makes all others.
static bool only_requested_saves(void) { return machine_manual_snapshots() && !store.changed; }

static int save_due(uint64_t now, bool active, bool deferred) {
    if (kotux_state == 3) return 0;
    can_recheck = false;
    attempt = committed + 1;
    if (request) goto sync;
    if (only_requested_saves()) {
        if (pack.held) pack_reset(false);
        return 0;
    }
#ifdef KOTUX_TESTING
    if (getenv("KOTUX_MANUAL_ONLY")) return 0;
#endif
    bool duplex = machine_audio_duplex(now);
    duplex_since_cut |= duplex;
    if (now < store.deadline || now - store.last_cut < SECOND) return 0;
    if (duplex_since_cut) {
        if (duplex_save_deferred(now, store.last_cut, duplex)) return 0;
        goto sync; // The post-call cut has its own deadline.
    }
    if (!pressure && store.due <= store.last_cut && save_resting(now, store.rest, burst.moved)) return 0;
    if (!active && now < store.last_cut + store.idle * SECOND) return 0;
    // Due now. The rest is over and can't begin again before the next cut.
    if (store.due <= store.last_cut) store.due = now;
    if (deferred && !pressure) return 0;
    unsigned delay = interaction_wait(now);
    if (delay) {
        record_phase(KOTUX_DEFERRED, delay);
        return 0;
    }
    if (server_machine && interaction_enabled(&server_machine->interaction))
        can_recheck = !skipped_sync;
sync:
    decided = now;
    record_phase(KOTUX_SYNC, REQUEST_OP(request));
    return 1;
}
// The guest runs, but it can't save yet.
void kotux_alive(void) { last_poll = RAW_NOW(); }
int kotux_requested(void) {
    if (!ready) return 0;
    const uint64_t now = RAW_NOW();
    last_poll = now;
    kotux_expire_session();
    // Look at the work of every poll, also of those that can't start a save.
    const bool active = input_pending || cpu_active();
    const bool deferred = burst_save_deferred(&burst, now, store.last_cut, machine_instructions(), active);
    return save_due(now, active, deferred);
}

// A pause that clones RAM has to write what has changed since the flush before it.
// Would that take too long, at the speed of that flush? This can be up to twice the
// real time. If the flush wrote less than 32 MiB (64 pages of the sample), it says
// little about the speed of storage.
static bool pause_too_long(void) {
    uint64_t pause = preparation.took * sampled_changes(0, kotux_ram_bytes()) / MAX(preparation.written, 64U);
#ifdef KOTUX_TESTING
    char file[PATH_MAX];
    path(file, -1, "test-slow");
    if (!access(file, F_OK)) pause = 2 * SECOND;
#endif
    return slow_save_deferred(RAW_NOW(), store.saved_cut, pause);
}

// The last save stays valid, and everything is as it was before this attempt.
static int give_up(uint64_t wait) {
    hold_flusher(false);
    if (pack.size) pack_reset(pack.held);
    store.deadline = RAW_NOW() + wait;
    record_phase(KOTUX_SKIPPED, 0);
#ifdef KOTUX_TESTING
    note("test gave up, keeping", committed, 0);
#endif
    return 0;
}

// Still on the Linux thread, before stop_machine and before claiming a
// request, rotating maps, changing cadence or creating a writer.
// Return 1 to go on, 0 to give up, or -1 to call again in a moment.
int kotux_after_sync(void) {
    last_poll = RAW_NOW(); // Linux still runs
    // The pause would wait for that copy, or for the deletion of a file in many pieces.
    if (disk_state & (READ_ONLY | CLOSED) || (repair.state == BUSY && !urgent())) return -1;
    const int state = check_preparation();
    if (state == RUNNING) return -1;
    if (state == READY) {
        if (urgent() || store.sync_error) goto park;
        // The guest goes on writing until it is parked. If that doesn't fit into
        // the copy any more, the pause would clone RAM that is not in storage. The
        // same goes for memory pressure that came too late for the preparation, and
        // for a preparation cut short by a request that was cancelled.
        const bool grown = !preparation.clone && (pressure || !pack_fits(changed_ram() / 8 * 9));
        if (grown || preparation.incomplete) {
            hold_flusher(false);
            if (start_preparation(grown)) return -1;
            hold_flusher(true);
        } else if (preparation.clone && !request && !pressure && pause_too_long())
            return give_up(MAX(2 * SECOND, preparation.took));
        goto park;
    }
    if (can_recheck && !request && !pressure) {
        unsigned delay = interaction_wait(RAW_NOW());
        if (!request && !pressure && (delay || only_requested_saves())) {
            skipped_sync = true;
            record_phase(KOTUX_SKIPPED, delay);
            return 0;
        }
    }
    const bool hurry = urgent();
    if (!hurry) {
        record_phase(KOTUX_PREFLUSH, 0);
        if (start_preparation(false)) return -1;
    }
    store.sync_error = sync_disk() ? errno : 0;
    pack.ready = false;
    if (!pressure && !(copies_ram() && prepare_ram()) && !hurry && !store.sync_error &&
        sync_live()) store.sync_error = errno;
    hold_flusher(true);
    // If the request was cancelled, this is an ordinary save again.
    if (hurry && !urgent()) {
        hold_flusher(false);
        if (start_preparation(false)) return -1;
        hold_flusher(true);
    }
park:
    record_phase(KOTUX_PARK, 0);
    return 1;
}
void kotux_unparked(void) {
    record_phase(KOTUX_RUNNING, 0);
    kotux_disk_wake(); // The cut may have dropped requests.
}

int kotux_capture(void) {
    uint64_t pending = atomic_exchange(&request, 0);
    uint64_t start = RAW_NOW(), queued = decided;
    // A manual save may have arrived after the periodic decision, or while
    // a previous writer was publishing. Count from the earlier request.
    if (pending && REQUEST_TIME(pending) < queued) queued = REQUEST_TIME(pending);
    int operation = REQUEST_OP(pending);
    skipped_sync = false;
    record_phase(KOTUX_CAPTURE, operation);
    duplex_since_cut = machine_audio_duplex(start);
    atomic_store(&kotux_state, 3);
    bool busy = atomic_exchange(&input_pending, false) || cpu_active();
    store.activity = machine_instructions();
    store.last_cut = start;
    burst.start = 0;
    burst.cut = true;
    if (busy || operation) store.idle = 4;
    else if (store.idle < 10) store.idle += 2;
    pthread_mutex_lock(&irq);
    pthread_t writer;
    struct save_job job = {start, start - queued, operation, operation < SUSPEND && !pressure};
    released = false;
    pthread_mutex_lock(&staging);
    int error = pthread_create(&writer, NULL, save_worker, &job);
    while (!error && !released) pthread_cond_wait(&staged, &staging);
    pthread_mutex_unlock(&staging);
    if (!error && job.background) {
        hold_flusher(false);
        pthread_detach(writer);
        pthread_mutex_unlock(&irq);
        // A later suspend or session deadline requires a fresh cut: the
        // CPUs may already have run past this one by publication time.
        return 0;
    }
    if (!error) pthread_join(writer, NULL);
    else {
        lastError = error;
        finish_requests(); // Without the writer nobody else has.
    }
    pthread_mutex_unlock(&irq);
    // A shutdown requested during this save can use the same frozen state.
    if (REQUEST_OP(request) == QUIESCE) operation = REQUEST_OP(atomic_exchange(&request, 0));
    if (operation || lastError)
        note(lastError ? "save failed, retaining" : "saved", committed, lastError);
    bool pause = operation == QUIESCE || (operation == SUSPEND && !lastError);
    if (!pause || lastError) (void)forget_clean(); // The clone of RAM is of no use, and there is no note.
    if (!pause) delete_old(); // A save for memory pressure has set an image aside, too.
    if (pause) {
        pthread_mutex_lock(&sleeping);
        if (!lastError && !store.last->frames && !store.force_full)
            madvise(kotux_ram, kotux_ram_bytes(), MADV_DONTNEED);
        kotux_pause_network();
        // As after a restore, the guest's clock goes on from where the vCPUs stopped.
        // The time to write out the save doesn't count, nor does a process that was
        // frozen meanwhile. Linux would take that for a CPU that has stalled.
        uint64_t then = start + kotux_clock_bias();
        // Nobody can cancel the request any more, so the guest surely stops with this save.
        if (!lastError) note_clean(store.slot, store.last->generation, kotux_ram_bytes(),
                                   previous_hashes.pages, store.cloned, store.shared);
        delete_old();
        unlock_machine();
        atomic_store(&kotux_state, lastError ? 5 : 4);
        while (kotux_state == 4 || kotux_state == 5)
            pthread_cond_wait(&resumed, &sleeping);
#if TARGET_OS_VISION
        if (retiring) {
            pthread_mutex_unlock(&sleeping);
            finish_cpu();
        }
#endif
        kotux_clock_resume(then);
        pthread_mutex_unlock(&sleeping);
    }
    hold_flusher(false);
    last_poll = RAW_NOW();
    if (pause) {
        reset_schedule();
        if (!lastError) store.saved_cut = store.last_cut;
    } else schedule_after(start, last_poll, lastError);
    atomic_store(&kotux_state, 1);
    return pause;
}
void kotux_woke(void) {
    note("resumed", committed, 0);
    machine_started();
}
void kotux_request(int pause) {
    int op = pause ? SUSPEND : SAVE;
    int state = atomic_load(&kotux_state);
    if (state == 1 || state == 3) queue_request(op);
}
int kotux_continue(void) {
#ifdef KOTUX_TESTING
    // The failed-save fixture restores available space before retrying.
    if (kotux_state == 5) unsetenv("KOTUX_FAULT");
#endif
    pthread_mutex_lock(&sleeping);
    int error = (kotux_state == 4 || kotux_state == 5) ? relock_machine() : EINVAL;
    // A suspend that has failed has recorded nothing, so nobody can say what has become of the save before it.
    if (!error && store.last && (kotux_state == 5 || save_changed(kotux_ram_bytes()))) distrust_save();
    if (!error && (forget_clean() || kotux_open_network())) {
        error = errno;
        unlock_machine();
    }
    if (!error) {
        atomic_store(&request, 0);
        atomic_store(&kotux_state, 1);
        pthread_cond_signal(&resumed);
    }
    pthread_mutex_unlock(&sleeping);
    if (!error) kotux_network_opened();
    return error;
}
void kotux_pressure(void) { machine_pressure(); pressure = true; kotux_request(0); }
double kotux_progress(void) {
    // A queued suspension may still be waiting on an unrelated autosave.
    return REQUEST_OP(request) == QUIESCE ? -1 : machine_progress;
}
uint64_t kotux_generation(void) { return committed; }
uint64_t kotux_saved_at(void) { return saved_at; }
uint64_t kotux_changed(void) { return changed; }
uint64_t kotux_duration(void) { return duration; }
uint64_t kotux_capture_wait_ms(void) { return capture_wait_ms; }
uint64_t kotux_pause_ms(void) { return pause_ms; }
int kotux_last_error(void) { return lastError; }
uint64_t kotux_resident(void) {
    if (!ready) return 0;
    int size = getpagesize();
    size_t bytes = kotux_ram_bytes();
    char *pages = malloc(bytes / size);
    if (!pages) return 0;
    uint64_t total = 0;
    if (!mincore(kotux_ram, bytes, pages))
        for (unsigned i = 0; i < bytes / size; i++)
            if (pages[i] & MINCORE_INCORE) total += size;
    free(pages);
    return total;
}

// A backup contains a normal ext4 disk and the authenticated continuation.
// The local authentication key never leaves the original machine directory.
static const char *backup_names[] = {"disk.ext4", "memory.ram", "execution.state"};
static const char *suffixes[] = {"ext4", NULL, "state"};
static int transfer(int slot, const char *dir, bool restore, const struct record *r) {
    if (strlen(dir) > PATH_MAX - 64) return fail(ENAMETOOLONG);
    char temp[PATH_MAX], local[PATH_MAX], backup[PATH_MAX];
    if (!restore) {
        snprintf(temp, sizeof temp, "%s.XXXXXX", dir);
        if (!mkdtemp(temp)) return -1;
    }
    int error = 0;
    if (restore) store.part = (size_t)r->part_mib * BLOCK;
    for (int i = 0; i < 3; i++) {
        if (suffixes[i]) path(local, slot, suffixes[i]);
        snprintf(backup, sizeof backup, "%s/%s", restore ? dir : temp, backup_names[i]);
        size_t n = i == 0 ? r->disk_bytes : i == 1 ? ram_bytes(r) : r->bytes + sizeof(Digest);
        if (i == 1) {
            // A backup keeps guest RAM in one file.
            const struct part_file one = part_path(backup, n, restore ? O_RDONLY : O_RDWR);
            const struct part_file parts = part_set(slot_set(slot), n, O_RDWR);
            if (restore ? transfer_parts(one, parts) || sync_parts(&parts) : materialize(slot, r, one)) error = errno;
            if (error) break;
            continue;
        }
        if (!restore && i == 2) {
            // Backups remain self-contained even in the middle of a journal.
            struct record *flat = malloc(r->bytes);
            if (!flat) { error = ENOMEM; break; }
            memcpy(flat, r, r->bytes);
            flat->entries = flat->frames = 0;
            memset(flat->journal, 0, sizeof flat->journal);
            if (write_file(backup, flat, flat->bytes, true)) error = errno;
            free(flat);
            break;
        }
        int fd = exact(restore ? backup : local, n, O_RDONLY);
        if (fd < 0) { error = errno; break; }
        const char *destination = restore ? local : backup;
        if (clone_fd(fd, destination)) error = errno;
        close(fd);
        if (error) break;
        fd = exact(destination, n, O_RDONLY);
        if (fd < 0) { error = errno; break; }
        if (durable(fd)) error = errno;
        close(fd);
        if (error) break;
    }
    if (restore) {
        // Don't hold on to the space of the backup.
        if (error) (void)unlink_parts(slot_set(slot));
        return error ? fail(error) : sync_dir(store.directory);
    }
    if (!error && (sync_dir(temp) || renamex_np(temp, dir, RENAME_EXCL))) error = errno;
    if (error) {
        for (int i = 0; i < 3; i++) {
            snprintf(backup, sizeof backup, "%s/%s", temp, backup_names[i]);
            unlink(backup);
        }
        rmdir(temp);
        return fail(error);
    }
    return 0;
}

int kotux_export(const char *dir) {
    pthread_mutex_lock(&transaction);
    int error = kotux_state == 4 && store.last ? relock_machine() : EBUSY;
    if (!error) {
        if (transfer(store.slot, dir, false, store.last)) error = errno;
        unlock_machine();
    }
    pthread_mutex_unlock(&transaction);
    return error;
}

// Called only by the idle service, after load() verified the source, the
// entire journal and the disk. The caller owns an unpublished staging folder.
// Re-key the continuation locally. Never sign an imported execution record.
static int fork_session(int slot, const char *disk, struct record *r) {
    char folder[PATH_MAX], file[PATH_MAX], source[PATH_MAX];
    if (strlen(disk) > PATH_MAX - 64) return fail(ENAMETOOLONG);
    snprintf(folder, sizeof folder, "%s.machine", disk);
    if (mkdir(folder, 0700)) return -1;
    path(source, slot, "ext4");
    if (clonefile(source, disk, CLONE_NOFOLLOW)) return -1;
    snprintf(file, sizeof file, "%s/1.ext4", folder);
    if (clonefile(source, file, CLONE_NOFOLLOW)) return -1;
    // load() materialized and checked the live files.
    const struct part_file live = part_set("working", ram_bytes(r), 0);
    for (unsigned k = 0; k < live.bytes / live.part; k++) {
        part_name(source, &live, k);
        if (k) snprintf(file, sizeof file, "%s/1.%u.ram", folder, k);
        else snprintf(file, sizeof file, "%s/1.ram", folder);
        if (clonefile(source, file, CLONE_NOFOLLOW)) return -1;
    }

    strlcpy(store.directory, folder, sizeof store.directory);
    arc4random_buf(store.key, sizeof store.key);
    path(file, -1, "auth");
    if (write_file(file, store.key, sizeof store.key, false)) return -1;
    r->entries = r->frames = 0;
    memset(r->journal, 0, sizeof r->journal);
    path(file, 1, "state");
    if (write_file(file, r, r->bytes, true)) return -1;
    struct marker m = { .current = 1 };
    return marker(&m, true);
}

// Growing the container is a single sparse extension. ext4 resizes at
// mount. No checkpoint may retain the previous block device geometry.
static int extend_disk(const char *disk, const char *gib) {
    char *end;
    unsigned long n = strtoul(gib, &end, 10);
    if (*end || !n || n > DISK_MAX >> 30) return fail(EINVAL);
    int fd = open(disk, O_RDWR | O_NOFOLLOW);
    if (fd < 0) return -1;
    struct stat st;
    off_t bytes = (off_t)n << 30;
    int rc = -1;
    if (!exclusive(fd) && !fstat(fd, &st)) {
        uint32_t sb[15];
        if (!S_ISREG(st.st_mode) || bytes <= st.st_size || st.st_size < DISK_MIN || st.st_size % BLOCK)
            errno = EINVAL;
        else if (!full_io(fd, sb, sizeof sb, 1024, false)) {
            if ((sb[14] & 0xffff) != 0xef53 || sb[6] != 2 || !sb[1] || sb[1] > st.st_size / PAGE)
                errno = EINVAL;
            else if (!ftruncate(fd, bytes)) rc = durable(fd);
        }
    }
    close(fd);
    return rc;
}

static int offline(const char *disk, const char *dir, int operation) {
    struct marker m;
    if (operation < KOTUX_BACKUP || operation > KOTUX_GROW) return fail(EINVAL);
    struct stat st;
    bool fresh = operation == KOTUX_CLONE || operation == KOTUX_GROW || operation == KOTUX_DISK;
    if (fresh && (lstat(disk, &st) || !S_ISREG(st.st_mode))) return fail(ENOENT);
    if (lock_machine(disk, fresh)) return -1;
    if (marker(&m, false)) {
        if (!fresh || errno != ENOENT) return -1;
        m = (struct marker){0};
    }
    if (operation == KOTUX_GROW)
        return m.current ? fail(EBUSY) : extend_disk(disk, dir);
    if (operation == KOTUX_CLONE && !m.current) return clonefile(disk, dir, CLONE_NOFOLLOW);
    if (operation == KOTUX_DISK) {
        // File recovery must work even when the new binary cannot interpret
        // an older native state. This is a raw, offline disk copy only.
        char name[PATH_MAX];
        if (m.current) path(name, m.current, "ext4");
        else strcpy(name, disk);
        return clonefile(name, dir, CLONE_NOFOLLOW);
    }
    if (layout()) return -1;
    int slot = m.current;
    bool restore = operation == KOTUX_RESTORE;
    if (restore) {
        slot = 1;
        while (slot == (int)m.current || slot == (int)m.fallback) slot++;
        char file[PATH_MAX];
        if (snprintf(file, sizeof file, "%s/execution.state", dir) >= (int)sizeof file) return fail(ENAMETOOLONG);
        struct record *incoming;
        if (read_record(file, &incoming)) return -1;
        int rc = incoming->frames || incoming->entries ? fail(EBADMSG) :
                 transfer(slot, dir, true, incoming);
        free(incoming);
        if (rc) return -1;
    } else if (!slot) return fail(ENOENT);
    struct record *record;
    if (load(slot, &record, ARCHIVED)) return -1;
    int rc = restore ? 0 : operation == KOTUX_CLONE ? fork_session(slot, dir, record)
                                                      : transfer(slot, dir, false, record);
    free(record);
    if (!restore) return rc;
    m.fallback = m.current;
    m.current = slot;
    return marker(&m, true);
}

int kotux_archive(const char *disk, const char *dir, int operation) {
    int stopped = 0;
    if (!atomic_compare_exchange_strong(&kotux_state, &stopped, -1)) return EBUSY;
    int error = offline(disk, dir, operation) ? errno : 0;
    machine_release();
    atomic_store(&kotux_state, 0);
    return error;
}
