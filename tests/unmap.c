// SPDX-License-Identifier: GPL-2.0-only
// Run in an ARM64 guest with at least four CPUs. See docs/building.md.
// Some threads load from memory, or pass it to system calls, while others
// unmap, protect, move and replace it. Every value names its area and its
// round, so a page or page table that is freed too early shows as a foreign
// or outdated value.
#define _GNU_SOURCE
#include <pthread.h>
#include <setjmp.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>

enum { AREAS = 3, READERS = 5, PAGES = 16, PAGE = 4096, WORDS = PAGE / 8 };
#define LENGTH ((size_t)PAGES * PAGE)
#define ROUNDS 0xffffffffffUL

// Each area is alone in its page tables, so that unmapping it frees them.
static char *area_base(int area) { return (char *)(0x3000000000UL + area * 0x40200000UL); }
static char *move_base(int area) { return (char *)(0x7000000000UL + area * 0x200000UL); }
static unsigned long value(int area, unsigned long round) {
    return 0x5a5a000000000000UL | (unsigned long)area << 40 | round;
}

static _Atomic unsigned long gone[AREAS], mapped[AREAS]; // Rounds
static atomic_int stop, wrong;
static atomic_ulong rounds, loads, faults, calls;
static __thread sigjmp_buf env;
static __thread volatile sig_atomic_t armed;

static void fault(int number) {
    if (!armed) _exit(3);
    siglongjmp(env, number);
}

static unsigned long next(unsigned long *seed) {
    return *seed = *seed * 6364136223846793005UL + 1442695040888963407UL;
}

static void require(int ok, const char *what) {
    if (ok) return;
    perror(what);
    _exit(2);
}

static void report(const char *what, int area, unsigned long got) {
    if (atomic_fetch_add(&wrong, 1) < 5) printf("%s: area %d has %#lx\n", what, area, got);
}

// A reader may find a new page that is still zero. Anything else must be from
// this area, from a round that was not unmapped before the load began.
static void check(const char *what, int area, unsigned long got, unsigned long low) {
    unsigned long high = atomic_load(&mapped[area]), round = got & ROUNDS;
    if (got && ((got & ~ROUNDS) != value(area, 0) || round <= low || round > high)) report(what, area, got);
}

static void *reader(void *argument) {
    unsigned long seed = (long)argument * 7919 + 1;
    int fds[2];
    require(!pipe(fds), "pipe");
    while (!atomic_load_explicit(&stop, memory_order_relaxed)) {
        unsigned long random = next(&seed), low, got;
        int area = (random >> 33) % AREAS;
        volatile unsigned long *word =
            (void *)(area_base(area) + (random >> 40) % PAGES * PAGE + (random >> 50) % WORDS * 8);
        low = atomic_load(&gone[area]);
        if (random >> 60 == 0) {
            atomic_fetch_add_explicit(&calls, 1, memory_order_relaxed);
            if (write(fds[1], (void *)word, sizeof got) != sizeof got) continue; // EFAULT
            require(read(fds[0], &got, sizeof got) == sizeof got, "read");
            check("write", area, got, low);
        } else if (sigsetjmp(env, 0)) {
            armed = 0;
            atomic_fetch_add_explicit(&faults, 1, memory_order_relaxed);
        } else {
            armed = 1;
            got = *word;
            armed = 0;
            atomic_fetch_add_explicit(&loads, 1, memory_order_relaxed);
            check("load", area, got, low);
        }
    }
    return NULL;
}

static void *mapper(void *argument) {
    int area = (long)argument, rw = PROT_READ | PROT_WRITE, flags = MAP_PRIVATE | MAP_ANONYMOUS;
    unsigned long seed = area * 31 + 5, round = 0;
    char *base = area_base(area);
    while (!atomic_load_explicit(&stop, memory_order_relaxed)) {
        unsigned long random = next(&seed);
        atomic_store(&mapped[area], ++round);
        require(mmap(base, LENGTH, rw, flags | MAP_FIXED, -1, 0) == base, "mmap");
        volatile unsigned long *words = (void *)base;
        for (size_t i = 0; i < PAGES * WORDS; i += (random >> 20) % 3 ? 1 : 64) words[i] = value(area, round);
        for (volatile int delay = (random >> 30) % 3000; delay > 0; delay--) {}
        switch ((random >> 45) % 4) {
        case 0: {
            char *to = mremap(base, LENGTH, LENGTH, MREMAP_MAYMOVE | MREMAP_FIXED, move_base(area));
            require(to != MAP_FAILED, "mremap");
            for (int i = 0; i < PAGES; i++) {
                unsigned long got = *(unsigned long *)(to + i * PAGE);
                if (got != value(area, round)) report("mremap", area, got);
            }
            memset(to, 0x11, LENGTH);
            require(!munmap(to, LENGTH), "munmap");
            break;
        }
        case 1:
            require(!mprotect(base, LENGTH, PROT_NONE), "mprotect");
            atomic_store(&gone[area], round);
            for (volatile int delay = 300; delay > 0; delay--) {}
            require(!munmap(base, LENGTH), "munmap");
            break;
        case 2:
            require(!madvise(base, LENGTH, MADV_DONTNEED), "madvise");
            // Fall through.
        default:
            require(!munmap(base, LENGTH), "munmap");
        }
        atomic_store(&gone[area], round);
        // Fill the pages that have just been freed.
        char *other = mmap(NULL, LENGTH, rw, flags, -1, 0);
        require(other != MAP_FAILED, "mmap");
        memset(other, 0xee, LENGTH);
        require(!munmap(other, LENGTH), "munmap");
    }
    atomic_fetch_add(&rounds, round);
    return NULL;
}

int main(int argc, char **argv) {
    int seconds = argc > 1 ? atoi(argv[1]) : 10;
    struct sigaction action = {.sa_handler = fault, .sa_flags = SA_NODEFER};
    pthread_t threads[AREAS + READERS];
    require(!sigaction(SIGSEGV, &action, NULL) && !sigaction(SIGBUS, &action, NULL), "sigaction");
    for (long i = 0; i < AREAS + READERS; i++) {
        int error = pthread_create(&threads[i], NULL, i < AREAS ? mapper : reader, (void *)(i < AREAS ? i : i - AREAS));
        require(!error, "pthread_create");
    }
    while (seconds-- > 0) {
        sleep(1);
        pid_t child = fork(); // Protects every page against writes meanwhile.
        if (!child) _exit(0);
        require(child > 0 && waitpid(child, NULL, 0) == child, "fork");
    }
    atomic_store(&stop, 1);
    for (int i = 0; i < AREAS + READERS; i++) pthread_join(threads[i], NULL);
    printf("%s %lu rounds, %lu loads, %lu faults, %lu system calls, %d wrong values\n", wrong ? "FAIL" : "PASS", rounds,
           loads, faults, calls, wrong);
    return wrong != 0;
}
