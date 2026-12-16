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
// Changes in kernel ownership may invalidate relocation metadata even if
// the bytes compare equal. Coalesce adjacent candidates for the snapshot.
static int tracked_hash(int fd, struct record *r) {
    struct record *last = store.last;
    const unsigned pages = ram_bytes(r) / PAGE;
    if (open_table(&pending_hashes)) return -1;
    memcpy(r->relocated, last->relocated, pages/8);
    unsigned char *buf = malloc(BLOCK);
    if (!buf) return -1;
    unsigned dirty = 0;
    // The relocation heuristic depends on the kernel image's current
    // address range. ASLR can make an unchanged word a new match. On
    // the first publication after rebasing, re-evaluate every nonzero
    // kernel page. A zero page cannot contain an image address.
    bool rebased = r->base != last->base || r->extent != last->extent;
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
        r->relocated[i] &= r->kernel[i];
        tracker.candidates[i] = tracker.frozen[i];
        unsigned recheck = r->kernel[i] & (rebased ? 0xff : ~last->kernel[i]);
        while (recheck) {
            unsigned p = 8*i + __builtin_ctz(recheck);
            if (!rebased || memcmp(previous_hashes.pages[p], zero, sizeof zero))
                SET(tracker.candidates, p);
            recheck &= recheck - 1;
        }
    }
    for (unsigned base = 0; base < pages; base += BLOCK/PAGE) {
        Digest sums[BLOCK/PAGE];
        memcpy(sums, previous_hashes.pages + base, sizeof sums);
        unsigned limit = base + BLOCK/PAGE;
        for (unsigned i = base; i < limit;) {
            if (!tracker.candidates[i/8]) { i = (i/8+1)*8; continue; }
            if (!TEST(tracker.candidates, i)) { i++; continue; }
            unsigned start = i;
            do { i++; } while (i < limit && TEST(tracker.candidates, i));
            if (full_io(fd, buf, (i-start)*PAGE, (off_t)start*PAGE, false)) {
                free(buf);
                return -1;
            }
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
    int rc = scan_hash(fd, scan, &audit_hashes, false);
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
                                  !!TEST(r->relocated, i), !!TEST(scan->relocated, i), rebased);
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

static int snapshot_hash(int fd, struct record *r, bool checking) {
    if (!checking && tracker.armed && store.last) return tracked_hash(fd, r);
    return scan_hash(fd, r, &pending_hashes, checking);
}
