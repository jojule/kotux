// SPDX-License-Identifier: GPL-2.0-only
// Reserve 256 GiB in one piece, as language runtimes do for their heaps, and check that the
// parts of a program don't get in each other's way: its heap, the stack for several limits,
// and mappings at a given address. Compile it as position-independent code (the default).
#define _GNU_SOURCE
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <unistd.h>

#define MB (1UL << 20)
#define GB (1UL << 30)
#define NEED(x) do { if (!(x)) { printf("FAIL line %d, %s: %s (%m)\n", __LINE__, name, #x); exit(1); } } while (0)

static const struct { const char *name; rlim_t stack; size_t reserve; } runs[] = {
    {"stack of 8 MiB", 8 * MB, 256 * GB},
    {"stack of 64 KiB", 64 << 10, 256 * GB},
    {"stack of 1 GiB", GB, 256 * GB},
    {"unlimited stack", RLIM_INFINITY, 128 * GB}, // the old layout, as on other ports
};
static const char *name = "start";

static void use(char *p) {
    NEED(!mprotect(p, 4096, PROT_READ | PROT_WRITE));
    NEED(!*p);
    *p = 42;
    NEED(*p == 42);
}

static void check(size_t reserve, rlim_t stack) {
    char local = 7;
    // small mappings first, as a loader and threads make them
    char *small[200];
    for (int i = 0; i < 200; i++) {
        small[i] = mmap(NULL, MB, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        NEED(small[i] != MAP_FAILED);
        *small[i] = (char)i;
    }
    char *p = mmap(NULL, reserve, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    NEED(p != MAP_FAILED);
    use(p);
    use(p + reserve / 2);
    use(p + reserve - 4096);

    // the heap grows after the program, the stack towards the mappings
    char *heap = sbrk(256 * MB);
    NEED(heap != (void *)-1);
    heap[256 * MB - 1] = 1;
    size_t deep = stack == RLIM_INFINITY ? 256 * MB : stack - stack / 4;
    volatile char *far = (char *)((uintptr_t)&local - deep);
    *far = 5;
    NEED(*far == 5 && local == 7);
    for (int i = 0; i < 200; i++) NEED(*small[i] == (char)i);
    NEED(*p == 42 && p[reserve / 2] == 42 && p[reserve - 4096] == 42);
    NEED(!munmap(p, reserve));

    // an address that a program asks for, if it is free
    void *wish = (void *)0x1000000000;
    NEED(mmap(wish, GB, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0) == wish);
}

int main(int argc, char **argv) {
    int run = argc > 1 ? atoi(argv[1]) : -1;
    if (run >= 0) {
        name = runs[run].name;
        check(runs[run].reserve, runs[run].stack);
        printf("%s: %zu GiB reserved\n", name, runs[run].reserve / GB);
        fflush(stdout);
    }
    if (++run == sizeof runs / sizeof *runs) {
        puts("PASS large mappings");
        return 0;
    }
    // The kernel chooses the layout when a program starts.
    struct rlimit limit;
    NEED(!getrlimit(RLIMIT_STACK, &limit));
    limit.rlim_cur = runs[run].stack;
    if (setrlimit(RLIMIT_STACK, &limit)) {
        printf("SKIP %s: not allowed here\n", runs[run].name);
        return 1;
    }
    char number[12];
    snprintf(number, sizeof number, "%d", run);
    execl("/proc/self/exe", argv[0], number, (char *)NULL);
    NEED(!"exec");
}
