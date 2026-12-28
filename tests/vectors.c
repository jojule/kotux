// SPDX-License-Identifier: GPL-2.0-only
// Linux leaves the vector registers of a task with its CPU until somebody else needs them.
// Each thread here keeps its own values in all 32 and compares them after system calls, page
// faults, signals, forks and moves to another CPU. With a program as the second argument it
// also checks that a new program gets empty registers.
#define _GNU_SOURCE
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <time.h>
#include <ucontext.h>
#include <unistd.h>

enum { PAGE = 4096, PAGES = 64, THREADS = 12, MOVING = 4, PROGRAMS = 200 };
struct vectors { uint64_t half[64]; };
struct fpsimd { uint32_t magic, size, fpsr, fpcr; struct vectors v; };
static atomic_int wrong, stop;
static atomic_long rounds, signals, changed, forks;
static _Thread_local struct vectors *kept; // what this thread has in its registers
static _Thread_local volatile uint64_t change;

#define ALL(op, base) \
    op " q0, q1, [" base "]\n\t" op " q2, q3, [" base ", #32]\n\t" \
    op " q4, q5, [" base ", #64]\n\t" op " q6, q7, [" base ", #96]\n\t" \
    op " q8, q9, [" base ", #128]\n\t" op " q10, q11, [" base ", #160]\n\t" \
    op " q12, q13, [" base ", #192]\n\t" op " q14, q15, [" base ", #224]\n\t" \
    op " q16, q17, [" base ", #256]\n\t" op " q18, q19, [" base ", #288]\n\t" \
    op " q20, q21, [" base ", #320]\n\t" op " q22, q23, [" base ", #352]\n\t" \
    op " q24, q25, [" base ", #384]\n\t" op " q26, q27, [" base ", #416]\n\t" \
    op " q28, q29, [" base ", #448]\n\t" op " q30, q31, [" base ", #480]\n\t"
#define CLOBBERED "memory", "cc", "v0", "v1", "v2", "v3", "v4", "v5", "v6", "v7", "v8", "v9", \
    "v10", "v11", "v12", "v13", "v14", "v15", "v16", "v17", "v18", "v19", "v20", "v21", "v22", \
    "v23", "v24", "v25", "v26", "v27", "v28", "v29", "v30", "v31"

// Load all registers, make one system call or touch one page, and store them.
static __attribute__((noinline)) long call(const struct vectors *in, struct vectors *out, long number,
                                           long a, long b, long c, long d) {
    register long x8 __asm__("x8") = number;
    register long x0 __asm__("x0") = a;
    register long x1 __asm__("x1") = b;
    register long x2 __asm__("x2") = c;
    register long x3 __asm__("x3") = d;
    register long x4 __asm__("x4") = 0;
    register const struct vectors *from __asm__("x19") = in;
    register struct vectors *to __asm__("x20") = out;
    __asm__ volatile(ALL("ldp", "%1") "svc #0\n\t" ALL("stp", "%2")
                     : "+r"(x0) : "r"(from), "r"(to), "r"(x8), "r"(x1), "r"(x2), "r"(x3), "r"(x4) : CLOBBERED);
    return x0;
}
static __attribute__((noinline)) void touch(const struct vectors *in, struct vectors *out, char *page) {
    register const struct vectors *from __asm__("x19") = in;
    register struct vectors *to __asm__("x20") = out;
    __asm__ volatile(ALL("ldp", "%0") "strb wzr, [%2]\n\t" ALL("stp", "%1")
                     : : "r"(from), "r"(to), "r"(page) : CLOBBERED);
}

static void fill(struct vectors *v, uint64_t seed) {
    for (int i = 0; i < 64; i++) v->half[i] = (seed += 0x9e3779b97f4a7c15u) * 0xbf58476d1ce4e5b9u;
}
static void check(const struct vectors *in, const struct vectors *out, const char *what) {
    if (!memcmp(in, out, sizeof *in)) return;
    int i = 0;
    while (in->half[i] == out->half[i]) i++;
    if (wrong++ < 8) printf("WRONG after %s: v%d has %#llx instead of %#llx\n", what, i / 2,
                            (unsigned long long)out->half[i], (unsigned long long)in->half[i]);
}

// It uses all registers itself. If asked to, it also changes those that the thread gets back.
static void handler(int number, siginfo_t *info, void *context) {
    (void)info;
    struct fpsimd *saved = (void *)((ucontext_t *)context)->uc_mcontext.__reserved;
    signals++;
    if (saved->magic != FPSIMD_MAGIC) {
        wrong++;
        return;
    }
    if (change) {
        fill(&saved->v, change);
        *kept = saved->v;
        change = 0;
        changed++;
    }
    struct vectors in, out;
    fill(&in, signals * 77 + number);
    call(&in, &out, SYS_getppid, 0, 0, 0, 0);
    check(&in, &out, "a call in a handler");
}

static void fork_once(struct vectors *in, uint64_t seed) {
    struct vectors out;
    const long child = call(in, &out, SYS_clone, SIGCHLD, 0, 0, 0);
    if (!child) {
        struct vectors own, back;
        fill(&own, seed);
        call(&own, &back, SYS_sched_yield, 0, 0, 0, 0);
        _exit(memcmp(in, &out, sizeof out) || memcmp(&own, &back, sizeof own));
    }
    check(in, &out, "a fork");
    int status = 0;
    while (waitpid(child, &status, 0) < 0) {}
    if (status) {
        wrong++;
        puts("WRONG in a child");
    }
    forks++;
}

static void *keep(void *argument) {
    const long id = (long)argument, process = getpid(), thread = syscall(SYS_gettid);
    const long cpus = sysconf(_SC_NPROCESSORS_ONLN);
    const struct timespec moment = {0, 1000};
    uint64_t seed = (uint64_t)id << 40;
    struct vectors in, out;
    kept = &in;
    char *pages = mmap(NULL, PAGES * PAGE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (pages == MAP_FAILED) exit(2);
    for (long round = 0; !stop; round++, rounds++) {
        fill(&in, ++seed);
        if (id < MOVING) { // from CPU to CPU
            cpu_set_t cpu;
            CPU_ZERO(&cpu);
            CPU_SET(round % cpus, &cpu);
            call(&in, &out, SYS_sched_setaffinity, 0, sizeof cpu, (long)&cpu, 0);
            check(&in, &out, "a move to another CPU");
            fill(&in, ++seed);
        }
        switch (round % 8) {
        case 0: call(&in, &out, SYS_getppid, 0, 0, 0, 0); check(&in, &out, "getppid"); break;
        case 1: call(&in, &out, SYS_sched_yield, 0, 0, 0, 0); check(&in, &out, "sched_yield"); break;
        case 2: call(&in, &out, SYS_nanosleep, (long)&moment, 0, 0, 0); check(&in, &out, "nanosleep"); break;
        case 3: call(&in, &out, SYS_tgkill, process, thread, SIGUSR1, 0); check(&in, &out, "a signal"); break;
        case 4:
            change = seed;
            call(&in, &out, SYS_tgkill, process, thread, SIGUSR1, 0);
            check(&in, &out, "a handler that changed them");
            break;
        case 5:
            madvise(pages, PAGES * PAGE, MADV_DONTNEED);
            touch(&in, &out, pages + round / 8 % PAGES * PAGE);
            check(&in, &out, "a page fault");
            break;
        case 6: if (round % 40 == 6) fork_once(&in, ~seed); break;
        default: // long enough for a tick
            for (volatile int i = 0; i < 2000; i++) {}
            call(&in, &out, SYS_gettid, 0, 0, 0, 0);
            check(&in, &out, "gettid");
        }
    }
    return NULL;
}

static int start_programs(char *program) {
    int old = 0;
    for (int i = 0; i < PROGRAMS; i++) {
        const pid_t child = fork();
        if (!child) {
            struct vectors in, out;
            fill(&in, i);
            char *arguments[] = {program, NULL};
            call(&in, &out, SYS_execve, (long)program, (long)arguments, (long)environ, 0);
            _exit(2);
        }
        int status = 0;
        if (child < 0 || waitpid(child, &status, 0) != child) exit(2);
        if (WIFEXITED(status) && WEXITSTATUS(status) == 2) exit(2); // could not start it
        old += status != 0;
    }
    if (old) printf("WRONG: %d of %d new programs saw old registers\n", old, PROGRAMS);
    return old;
}

int main(int argc, char **argv) {
    if (argc < 2 || argc > 3) {
        fprintf(stderr, "Usage: %s SECONDS [FIRST-REGISTERS]\n", argv[0]);
        return 2;
    }
    if (argc == 3) wrong += start_programs(argv[2]);
    struct sigaction action = {.sa_sigaction = handler, .sa_flags = SA_SIGINFO | SA_RESTART};
    sigfillset(&action.sa_mask);
    sigaction(SIGUSR1, &action, NULL);
    sigaction(SIGALRM, &action, NULL);
    pthread_t threads[THREADS];
    for (long i = 0; i < THREADS; i++) if (pthread_create(&threads[i], NULL, keep, (void *)i)) return 2;
    const struct itimerval often = {{0, 3000}, {0, 3000}};
    setitimer(ITIMER_REAL, &often, NULL);
    const time_t end = time(NULL) + atoi(argv[1]);
    while (time(NULL) < end) usleep(1000);
    stop = 1;
    for (int i = 0; i < THREADS; i++) pthread_join(threads[i], NULL);
    printf("%s vector registers: %ld rounds, %ld signals, %ld changed by a handler, %ld forks, %d wrong\n",
           wrong ? "FAIL" : "PASS", rounds, signals, changed, forks, wrong);
    return wrong != 0;
}
