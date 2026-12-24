// SPDX-License-Identifier: GPL-2.0-only
// A page fault invalidates only the translation of its own CPU once Linux has
// made a page present. Threads on other CPUs read the zero page or a page shared
// with a child first. When the writer has replaced it, they must see the new page.
// The child must keep the old one, also if mprotect() changed the entries before,
// and it must not write to a page after protecting it.
#define _GNU_SOURCE
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

enum { READERS = 3, MOST = 256, FEW = 32, SIZE = MOST * 4096, WORDS = 4096 / sizeof(long) };
enum { FORK, PROTECT, DISCARD, KINDS };

static _Atomic unsigned long *memory;
static pthread_barrier_t barrier;
static atomic_ulong stale, checks;
static unsigned long current, before;
static int pages, ready[2];
static bool stop;

static void fail(const char *what) { perror(what); exit(2); }
static void refused(int number) { (void)number; _exit(0); }
static void step(void) { pthread_barrier_wait(&barrier); }

static int differing(unsigned long want) {
    int count = 0;
    for (int i = 0; i < pages; i++) count += atomic_load(&memory[i * WORDS]) != want;
    return count;
}

static void check(unsigned long want) {
    atomic_fetch_add(&stale, differing(want));
    atomic_fetch_add(&checks, pages);
}

static void fill(unsigned long value) {
    for (int i = 0; i < pages; i++) atomic_store(&memory[i * WORDS], value);
}

static void *reader(void *unused) {
    (void)unused;
    for (;;) {
        step(); // the old pages are in place
        if (stop) return NULL;
        check(before);
        step(); // every reader has their translations
        step(); // the writer has replaced them
        check(current);
        step();
    }
}

// Share the pages with a child, or drop them so that reads find the zero page.
static pid_t prepare(int kind) {
    if (kind == DISCARD) {
        before = 0;
        if (madvise((void *)memory, SIZE, MADV_DONTNEED)) fail("madvise");
        return 0;
    }
    before = current - 1;
    fill(before);
    const pid_t child = fork();
    if (child < 0) fail("fork");
    if (!child) {
        // Look once the parent has written to all of its own pages.
        char go;
        close(ready[1]);
        if (read(ready[0], &go, 1) != 1 || differing(before)) _exit(1);
        if (kind != PROTECT) _exit(0);
        // Now write to them and take that right away. The next write must fail.
        fill(before);
        if (mprotect((void *)memory, SIZE, PROT_READ)) _exit(1);
        signal(SIGSEGV, refused);
        fill(before);
        _exit(1);
    }
    if (kind == PROTECT && (mprotect((void *)memory, SIZE, PROT_READ) ||
                            mprotect((void *)memory, SIZE, PROT_READ | PROT_WRITE))) fail("mprotect");
    return child;
}

int main(int count, char **args) {
    const time_t end = time(NULL) + (count > 1 ? atoi(args[1]) : 20);
    unsigned long rounds[KINDS] = {0};
    pthread_t threads[READERS];
    if (sysconf(_SC_NPROCESSORS_ONLN) < READERS) {
        printf("FAIL: needs %d CPUs\n", READERS);
        return 2;
    }
    memory = mmap(NULL, SIZE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (memory == MAP_FAILED) fail("mmap");
    if (pipe(ready)) fail("pipe");
    pthread_barrier_init(&barrier, NULL, READERS + 1);
    for (int i = 0; i < READERS; i++)
        if (pthread_create(&threads[i], NULL, reader, NULL)) fail("pthread_create");
    for (current = 1; time(NULL) < end; current++) {
        const int kind = current % KINDS;
        // A client can drop single pages. For many at once it may drop them all.
        pages = current % 2 ? FEW : MOST;
        const pid_t child = prepare(kind);
        step();
        step();
        fill(current);
        step();
        step();
        if (child) {
            int status;
            if (write(ready[1], "", 1) != 1) fail("write");
            if (waitpid(child, &status, 0) != child) fail("waitpid");
            if (status) {
                puts("A child found a wrong page or wrote to a protected one");
                atomic_fetch_add(&stale, 1);
            }
        }
        rounds[kind]++;
    }
    stop = true;
    step();
    for (int i = 0; i < READERS; i++) pthread_join(threads[i], NULL);
    const bool good = !stale && rounds[FORK] && rounds[PROTECT] && rounds[DISCARD];
    printf("%s: %lu checks, %lu stale, rounds: fork %lu, protect %lu, discard %lu\n", good ? "PASS" : "FAIL",
           (unsigned long)checks, (unsigned long)stale, rounds[FORK], rounds[PROTECT], rounds[DISCARD]);
    return !good;
}
