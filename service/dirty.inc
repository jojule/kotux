// SPDX-License-Identifier: GPL-2.0-only
// Host-only state. No pointers or write permissions survive a restore.
// This mapping is independent of the client's writable MAP_SHARED view.
#include <TargetConditionals.h>
#include <signal.h>
#include <sys/ucontext.h>

enum tracking { SCAN, VERIFY, TRACK };
struct writes {
    _Atomic uint64_t user[MAX_PAGES/64], native[MAX_PAGES/64];
};
static struct {
    enum tracking mode;
    size_t stride, bytes;
    struct writes live;
    unsigned char frozen[MAX_PAGES/8], candidates[MAX_PAGES/8];
    struct sigaction previous;
    atomic_bool armed;
    uint64_t epoch;
} tracker;
_Static_assert(ATOMIC_LLONG_LOCK_FREE == 2, "fault handler needs lock-free bitmap operations");

static inline void mark_page(_Atomic uint64_t *bits, unsigned page) {
    uint64_t mask = UINT64_C(1) << (page % 64);
    atomic_fetch_or_explicit(bits + page/64, mask, memory_order_relaxed);
}

// The client can only acquire writable translations through the adapter.
// Mark the physical page before handing control back, even for atomics.
void machine_ram_translation(uint64_t offset) {
    if (tracker.armed) mark_page(tracker.live.user, offset / PAGE);
}

// Is the page already among those that can differ from the last cut? Then one
// more writable translation of it changes nothing for the next one.
bool machine_ram_marked(uint64_t offset) {
    const unsigned page = offset / PAGE;
    return !tracker.armed ||
        (atomic_load_explicit(tracker.live.user + page/64, memory_order_relaxed) >> page % 64 & 1);
}

// Linux executes C and assembly directly on guest stacks. Make the entire
// Darwin page writable and include all of its guest pages in this epoch.
// Simultaneous first writers can take the same fault. Both must be able
// to finish independently, without waiting for a lock in a signal handler.
static void enable_page(size_t offset) {
    size_t size = tracker.stride;
    offset &= ~(size - 1);
    if (mprotect((char *)kotux_ram + offset, size, PROT_READ | PROT_WRITE)) _exit(78);
    unsigned page = offset / PAGE;
    uint64_t mask = ((UINT64_C(1) << (size / PAGE)) - 1) << (page % 64);
    atomic_fetch_or_explicit(tracker.live.native + page/64, mask, memory_order_release);
}

// Darwin writes syscall results directly. Prepare output buffers before
// entering the host, including every iovec and both ends of a crossing.
void machine_ram_output(void *data, size_t length) {
    if (!tracker.armed || !length) return;
    size_t start = (uintptr_t)data - (uintptr_t)kotux_ram;
    if (start >= tracker.bytes || length > tracker.bytes - start) return;
    size_t end = start + length;
    for (size_t off = start & ~(tracker.stride-1); off < end; off += tracker.stride) {
        unsigned page = off / PAGE;
        uint64_t word = atomic_load_explicit(tracker.live.native + page/64, memory_order_acquire);
        if (!(word & (UINT64_C(1) << (page % 64)))) enable_page(off);
    }
}

// A stale TLB fault can arrive after a different CPU handled the same
// page. Retry once per page per thread, never loop on a backing-store error.
static _Thread_local struct {
    uint64_t epoch;
    uintptr_t address;
    unsigned char stack[65536];
} cpu_fault;

static void ram_fault(int sig, siginfo_t *info, void *context) {
    int saved = errno;
    size_t off = (uintptr_t)info->si_addr - (uintptr_t)kotux_ram;
    // A nonresident protected page can raise a translation fault instead
    // of a permission fault. Limit retries to ARM data writes within RAM.
    uint32_t esr = ((ucontext_t *)context)->uc_mcontext->__es.__esr;
    if (tracker.armed && off < tracker.bytes && (esr >> 26) == 0x24 &&
        (esr & 64) && (esr & 0x3f) >= 4 && (esr & 0x3f) <= 15) {
        size_t page = off & ~(tracker.stride - 1);
        if (cpu_fault.epoch == tracker.epoch && cpu_fault.address == page) _exit(78);
        cpu_fault.epoch = tracker.epoch;
        cpu_fault.address = page;
        enable_page(off);
        errno = saved;
        return;
    }
    sigaction(sig, &tracker.previous, NULL);
    raise(sig);
}

// A first write can be the stack spill itself. Each native CPU thread,
// including restarted CPUs, needs a signal stack outside the RAM mapping.
void machine_cpu_stack(void) {
    if (tracker.mode == SCAN) return;
    stack_t alt = {.ss_sp = cpu_fault.stack, .ss_size = sizeof cpu_fault.stack};
    if (sigaltstack(&alt, NULL)) _exit(78);
}

// The bytes of one cut, taken while every CPU is parked: either a clone of
// live guest RAM, or packed, with only the candidate pages, one after another
// in ascending order.
struct cut {
    struct part_file ram; // the clone, unless it is packed
    bool tracked; // the candidates say which pages can differ
    bool packed;
    bool cloned;  // the slot already holds a clone that can be the new base
    const char *audit; // a full clone for the verifying tracker, or NULL
};

// Holds the pages of a packed cut. The file has no name. It is written
// through a mapping and emptied before it is closed, so its pages stay in
// the page cache: they don't reach storage and don't count as process
// memory. pwrite would send them to storage at once, with the CPUs parked.
static struct {
    int fd;
    size_t size; // zero if there is none, then every cut is a full one
    char *map;
    bool ready;  // the pages for the next cut are in memory
    bool held;   // some of them stay there after a cut
} pack = {.fd = -1};

static int cut_read(struct cut *cut, void *bytes, size_t size, off_t packed, off_t offset) {
    return cut->packed ? full_io(pack.fd, bytes, size, packed, false)
                       : part_io(&cut->ram, bytes, size, offset, false);
}

static void pack_close(void) {
    if (pack.size) munmap(pack.map, pack.size);
    if (pack.fd >= 0) {
        (void)ftruncate(pack.fd, 0);
        close(pack.fd);
    }
    pack.fd = -1;
    pack.size = 0;
    pack.ready = pack.held = false;
}

static void pack_open(void) {
    char file[PATH_MAX];
    path(file, -1, "cut.XXXXXX");
    // Copying more than this can take longer than flushing and cloning. It also
    // has to fit in the OS's list of changed areas, see parts.inc.
    const size_t size = MIN(tracker.bytes / 4, (size_t)500 << 20);
    pack.fd = mkstemp(file);
    if (pack.fd < 0) return;
    if (!unlink(file) && !ftruncate(pack.fd, size)) {
        void *map = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, pack.fd, 0);
        if (map != MAP_FAILED) {
            pack.map = map;
            pack.size = size;
            return;
        }
    }
    pack_close();
}

// Finding memory can be slow while the OS is short of it. Keep some between
// the automatic saves of a busy guest. Otherwise give all of it back.
static void pack_reset(bool hold) {
    pack.ready = false;
    pack.held = hold;
    if (ftruncate(pack.fd, hold ? pack.size / 4 : 0) || ftruncate(pack.fd, pack.size)) pack_close();
}

// Mapped writes can't report a full volume. The OS may page the copy out,
// and a new base needs the same space again.
static bool pack_fits(size_t size) {
    struct statfs fs;
    return pack.size && size <= pack.size && !fstatfs(pack.fd, &fs) &&
        (uint64_t)fs.f_bavail * fs.f_bsize / 2 > size;
}

// The extension link guard must match its app variant. Only the Mac
// benchmark and fault-test executables allow runtime mode selection.
#ifdef KOTUX_VERIFY_DIRTY
const int kotux_ram_verify = 1;
#else
const int kotux_ram_map = 1;
#endif

static int tracker_start(struct record *restored, bool rebased) {
#if defined(KOTUX_VERIFY_DIRTY)
    const enum tracking selected = VERIFY;
#elif TARGET_OS_OSX
    const char *mode = getenv("KOTUX_RAM_TRACKING");
#ifdef KOTUX_TESTING
    if (!mode) mode = "verify";
#endif
    if (mode && !strcmp(mode, "scan")) return 0;
    enum tracking selected = TRACK;
    if (mode && !strcmp(mode, "verify")) selected = VERIFY;
    else if (mode && strcmp(mode, "map")) return fail(EINVAL);
#else
    const enum tracking selected = TRACK;
#endif
    tracker.stride = getpagesize();
    tracker.bytes = kotux_ram_bytes();
    if (tracker.stride != PAGE && tracker.stride != 4*PAGE) return fail(ENOTSUP);
    struct sigaction act = {.sa_sigaction = ram_fault, .sa_flags = SA_SIGINFO | SA_ONSTACK};
    sigemptyset(&act.sa_mask);
    if (sigaction(SIGBUS, NULL, &tracker.previous)) return -1;
    if (tracker.previous.sa_handler != SIG_DFL) return fail(EBUSY);
    if (sigaction(SIGBUS, &act, NULL)) return -1;
    tracker.mode = selected;
    pack_open();
    memset(&tracker.live, 0, sizeof tracker.live);
    if (restored) {
        // Restore already verified every byte. Only pointer fixups written
        // before the CPU threads start need to seed the next map.
        if (rebased) memcpy(tracker.live.user, restored->relocated, tracker.bytes/PAGE/8);
        if (mprotect(kotux_ram, tracker.bytes, PROT_READ)) return -1;
        ++tracker.epoch;
        tracker.armed = true;
    }
    return 0;
}

static void tracker_stop(void) {
    if (tracker.mode != SCAN) {
        tracker.armed = false;
        pack_close();
        sigaction(SIGBUS, &tracker.previous, NULL);
        tracker.mode = SCAN;
    }
}

// Split the generations only while every CPU is parked. Never promote
// kernel-page candidates into the writable bitmap of the following epoch.
static int tracker_cut(void) {
    if (tracker.mode == SCAN) return 0;
    if (mprotect(kotux_ram, tracker.bytes, PROT_READ)) return -1;
    ++tracker.epoch;
    machine_expire_translations();
    for (unsigned i = 0; i < tracker.bytes/PAGE/64; i++) {
        uint64_t bits = atomic_exchange(&tracker.live.native[i], 0);
        bits |= atomic_exchange(&tracker.live.user[i], 0);
        memcpy(tracker.frozen + i*sizeof bits, &bits, sizeof bits);
    }
    tracker.armed = true;
    return 0;
}

// The first save after a restore usually finds the kernel at a new address.
// Then every kernel page is a candidate, and most were not read back yet.
static bool kernel_moved(void) {
    return store.base != store.last->base || store.extent != store.last->extent;
}

// Kernel pages can need another look although nobody wrote to them.
// Changes in kernel ownership may invalidate relocation metadata even if
// the bytes compare equal.
static void choose_candidates(const struct record *r) {
    const struct record *last = store.last;
    const unsigned pages = ram_bytes(r) / PAGE;
    // The relocation heuristic depends on the kernel image's current
    // address range. ASLR can make an unchanged word a new match. On
    // the first publication after rebasing, re-evaluate every nonzero
    // kernel page. A zero page cannot contain an image address.
    const bool rebased = kernel_moved();
    Digest zero;
    static const unsigned char empty[PAGE];
    if (rebased) CC_SHA256(empty, PAGE, zero);
#ifdef KOTUX_TESTING
    static bool dropped;
    if (!dropped && tracker.mode == VERIFY && getenv("KOTUX_DROP_DIRTY")) {
        memset(tracker.frozen, 0, pages/8);
        dropped = true;
    }
#endif
    for (unsigned i = 0; i < pages/8; ++i) {
        tracker.candidates[i] = tracker.frozen[i];
        unsigned recheck = r->kernel[i] & (rebased ? 0xff : ~last->kernel[i]);
        while (recheck) {
            unsigned p = 8*i + __builtin_ctz(recheck);
            if (!rebased || memcmp(previous_hashes.pages[p], zero, sizeof zero))
                SET(tracker.candidates, p);
            recheck &= recheck - 1;
        }
    }
}

// Copy the candidates out of guest RAM. Cloning the live files instead would
// give every page that the guest writes later a new extent. Flushing and
// releasing the file then takes longer with each save.
static size_t candidate_bytes(const struct record *r) {
    size_t pages = 0;
    for (unsigned i = 0; i < ram_bytes(r)/PAGE/8; ++i) pages += __builtin_popcount(tracker.candidates[i]);
    return pages * PAGE;
}
static void pack_ram(const struct record *r, struct cut *cut) {
    const unsigned pages = ram_bytes(r) / PAGE;
    char *to = pack.map;
    cut->packed = true;
    for (unsigned i = 0; i < pages;) {
        if (!tracker.candidates[i/8]) { i = (i/8+1)*8; continue; }
        if (!TEST(tracker.candidates, i)) { i++; continue; }
        unsigned start = i;
        do { i++; } while (i < pages && TEST(tracker.candidates, i));
        size_t n = (size_t)(i - start) * PAGE;
        memcpy(to, (char *)kotux_ram + (size_t)start * PAGE, n);
        to += n;
    }
}

static uint64_t changed_word(unsigned i) {
    return atomic_load_explicit(&tracker.live.user[i], memory_order_relaxed) |
        atomic_load_explicit(&tracker.live.native[i], memory_order_relaxed);
}
static size_t changed_ram(void) {
    size_t pages = 0;
    for (unsigned i = 0; i < tracker.bytes/PAGE/64; i++) pages += __builtin_popcountll(changed_word(i));
    return pages * PAGE;
}

// Has anybody written to RAM since the cut? Then these pages are candidates as well. They
// also stay changed for the next save.
static bool late_writes(void) {
    uint64_t late = 0;
    for (unsigned i = 0; i < tracker.bytes/PAGE/64; i++) {
        uint64_t frozen, candidates, bits = changed_word(i);
        if (!bits) continue;
        late |= bits;
        memcpy(&frozen, tracker.frozen + i*sizeof bits, sizeof bits);
        memcpy(&candidates, tracker.candidates + i*sizeof bits, sizeof bits);
        frozen |= bits;
        candidates |= bits;
        memcpy(tracker.frozen + i*sizeof bits, &frozen, sizeof bits);
        memcpy(tracker.candidates + i*sizeof bits, &candidates, sizeof bits);
    }
    return late;
}

// How many areas of 256 KiB contain changed pages? See flush_ram().
static unsigned changed_areas(void) {
    unsigned areas = 0;
    for (unsigned i = 0; i < tracker.bytes/PAGE/64; i++) areas += !!changed_word(i);
    return areas;
}

// Will the next ordinary save copy the changed pages, or clone RAM?
static bool copies_ram(void) {
    return store.last && !store.failed && tracker.mode != SCAN && !kernel_moved() &&
        pack_fits(changed_ram());
}

// The copy in the pause must not wait for memory or storage. Claim its
// pages and read back changed pages that the OS has dropped while the CPUs
// still run. If that takes too long, clone instead.
static bool prepare_ram(void) {
    const uint64_t limit = RAW_NOW() + SECOND/2, page = (UINT64_C(1) << (tracker.stride/PAGE)) - 1;
    const size_t size = changed_ram() / 8 * 9; // the guest goes on writing until it is parked
    for (size_t at = 0; at < size && at < pack.size; at += tracker.stride) {
        ((volatile char *)pack.map)[at] = 0;
        if (at % BLOCK == 0 && RAW_NOW() > limit) return false;
    }
    for (unsigned i = 0; i < tracker.bytes/PAGE/64; i++) {
        const uint64_t bits = changed_word(i);
        if (!bits) continue;
        for (unsigned p = 0; p < 64; p += tracker.stride/PAGE)
            if (bits >> p & page) (void)*((volatile char *)kotux_ram + ((size_t)i*64 + p)*PAGE);
        if (RAW_NOW() > limit) return false;
    }
    return pack.ready = true;
}

static void tracker_retry(void) {
    if (!tracker.armed) return;
    for (unsigned i = 0; i < tracker.bytes/PAGE/64; i++) {
        uint64_t bits;
        memcpy(&bits, tracker.frozen + i*sizeof bits, sizeof bits);
        // Do not signal that a currently read-only kernel page is writable.
        atomic_fetch_or(&tracker.live.user[i], bits);
    }
}

// Reuse page digests only from the preceding authenticated generation.
static int tracked_hash(struct cut *cut, struct record *r) {
    struct record *last = store.last;
    const unsigned pages = ram_bytes(r) / PAGE;
    if (open_table(&pending_hashes)) return -1;
    memcpy(r->relocated, last->relocated, pages/8);
    unsigned char *buf = malloc(BLOCK);
    if (!buf) return -1;
    unsigned dirty = 0, packed = 0;
    for (unsigned i = 0; i < pages/8; ++i) r->relocated[i] &= r->kernel[i];
    for (unsigned base = 0; base < pages; base += BLOCK/PAGE) {
        Digest sums[BLOCK/PAGE];
        memcpy(sums, previous_hashes.pages + base, sizeof sums);
        unsigned limit = base + BLOCK/PAGE;
        for (unsigned i = base; i < limit;) {
            if (!tracker.candidates[i/8]) { i = (i/8+1)*8; continue; }
            if (!TEST(tracker.candidates, i)) { i++; continue; }
            unsigned start = i;
            do { i++; } while (i < limit && TEST(tracker.candidates, i));
            if (cut_read(cut, buf, (i-start)*PAGE, (off_t)packed*PAGE, (off_t)start*PAGE)) {
                free(buf);
                return -1;
            }
            packed += i - start;
            for (unsigned p = start; p < i; ++p) {
                unsigned char *data = buf + (p-start)*PAGE;
                CC_SHA256(data, PAGE, sums[p-base]);
                if (memcmp(sums[p-base], previous_hashes.pages[p], sizeof(Digest))) {
                    SET(r->dirty, p);
                    dirty++;
                }
                r->relocated[p/8] &= ~(1u << (p%8));
                relocation(r, p, data);
            }
        }
        if (put_hashes(&pending_hashes, base, sums, BLOCK/PAGE)) { free(buf); return -1; }
    }
    free(buf);
    atomic_store(&changed, dirty);
#if TARGET_OS_OSX || defined(KOTUX_VERIFY_DIRTY)
    if (ram_root(r, &pending_hashes, false)) return -1;
    if (tracker.mode != VERIFY) return 0;
    // Compute a separate result from the immutable snapshot. Never let a
    // failed comparison reach the journal or the publication marker.
    struct record *scan = malloc(store.fixed_size);
    if (!scan) return -1;
    memcpy(scan, r, r->bytes);
    memset(scan->dirty, 0, sizeof scan->dirty);
    memset(scan->relocated, 0, sizeof scan->relocated);
    int rc = scan_hash(cut->audit, scan, &audit_hashes, false);
    if (!rc) {
        unsigned missing = 0, bad = 0, count = 0;
        for (unsigned i = 0; i < pages; ++i) {
            if (TEST(tracker.candidates, i)) count++;
            if (TEST(scan->dirty, i) && !TEST(tracker.frozen, i)) missing++;
            if (TEST(scan->dirty, i) != TEST(r->dirty, i) ||
                TEST(scan->relocated, i) != TEST(r->relocated, i) ||
                memcmp(audit_hashes.pages[i], pending_hashes.pages[i], sizeof(Digest))) {
                if (!bad) fprintf(stderr, "dirty mismatch page=%u candidate=%d kernel=%d relocation=%d/%d rebased=%d\n",
                                  i, !!TEST(tracker.candidates, i), !!TEST(r->kernel, i),
                                  !!TEST(r->relocated, i), !!TEST(scan->relocated, i), r->base != last->base);
                bad++;
            }
        }
        fprintf(stderr, "dirty verify generation=%llu candidates=%u changed=%llu missing=%u bad=%u\n",
                r->generation, count, kotux_changed(), missing, bad);
        if (bad || missing || memcmp(r->ram_hash, scan->ram_hash, sizeof(Digest))) {
            // The independent result identified the missing writes. Do
            // not publish this cut. Carry the evidence into the retry.
            for (unsigned i = 0; i < pages/8; ++i) tracker.frozen[i] |= scan->dirty[i];
            rc = fail(EBADMSG);
        }
    }
    free(scan);
    return rc;
#else
    return ram_root(r, &pending_hashes, false);
#endif
}
