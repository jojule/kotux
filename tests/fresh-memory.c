// SPDX-License-Identifier: GPL-2.0-only
// The kernel maps several zeroed pages at once for a program that writes fresh memory in order.
// Whatever part of them it uses, all of them have to be zero, and no page that another thread
// has written meanwhile may be replaced. A child leaves old data in free memory all the time.
#define _GNU_SOURCE
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

enum { PAGE = 4096, SHARED = 600, DIRT = 64 << 20 };
static long wrong, pages;
static char *area;
static atomic_int round_now, finished, stop;

static char *fresh(size_t size) {
    char *p = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (p == MAP_FAILED) {
        perror("mmap");
        exit(2);
    }
    return p;
}
static void complain(const char *what, long page, uint64_t value) {
    if (wrong++ < 8) printf("WRONG: %s, page %ld has %#llx\n", what, page, (unsigned long long)value);
}
static void leave_dirt(void) {
    const pid_t child = fork();
    if (!child) {
        memset(fresh(DIRT), 0xaa, DIRT);
        _exit(0);
    }
    waitpid(child, NULL, 0);
}

// Write a part of a mapping in order, sometimes with a gap in it that has no rights.
static void fill_alone(void) {
    const long length = 1 + rand() % 200, used = 1 + rand() % length;
    const long gap = rand() % 3 ? -1 : rand() % length;
    char *p = fresh((length + 1) * PAGE);
    if (gap >= 0) mprotect(p + gap * PAGE, PAGE, PROT_NONE);
    for (long i = 0; i < used; i++) if (i != gap) p[i * PAGE + 8] = 1;
    for (long i = 0; i <= length; i++) {
        if (i == gap) continue;
        const uint64_t *word = (const uint64_t *)(p + i * PAGE);
        for (int j = 0; j < PAGE / 8; j++)
            if (word[j] != (j == 1 && i < used)) {
                complain("fresh memory", i, word[j]);
                break;
            }
    }
    pages += length + 1;
    munmap(p, (length + 1) * PAGE);
}

static atomic_int *counter(int page) { return (atomic_int *)(area + page * PAGE + 64); }
static void *other(void *unused) { // from the other end, or anywhere
    (void)unused;
    unsigned seed = 1;
    for (int last = 0;;) {
        while (round_now == last) if (stop) return NULL;
        last = round_now;
        for (int i = SHARED - 1; i >= 0; i--) (*counter(last & 1 ? i : (int)(rand_r(&seed) % SHARED)))++;
        finished = last;
    }
}
static void fill_together(void) {
    area = fresh(SHARED * PAGE);
    const int now = ++round_now;
    for (int i = 0; i < SHARED; i++) area[i * PAGE] = 7;
    while (finished != now) usleep(50);
    long sum = 0;
    for (int i = 0; i < SHARED; i++) {
        if (area[i * PAGE] != 7) complain("a store of this thread is gone", i, area[i * PAGE]);
        sum += *counter(i);
    }
    if (sum != SHARED && wrong++ < 8)
        printf("WRONG: %ld of %d stores of the other thread are gone\n", SHARED - sum, SHARED);
    munmap(area, SHARED * PAGE);
}

int main(int argc, char **argv) {
    if (argc != 2) {
        fprintf(stderr, "Usage: %s SECONDS\n", argv[0]);
        return 2;
    }
    pthread_t thread;
    if (pthread_create(&thread, NULL, other, NULL)) return 2;
    const time_t end = time(NULL) + atoi(argv[1]);
    while (time(NULL) < end) {
        leave_dirt();
        for (int i = 0; i < 20; i++) fill_alone();
        fill_together();
    }
    stop = 1;
    pthread_join(thread, NULL);
    printf("%s fresh memory: %ld pages, %d rounds with a second writer, %ld wrong\n",
           wrong ? "FAIL" : "PASS", pages, round_now, wrong);
    return wrong != 0;
}
