// SPDX-License-Identifier: GPL-2.0-only
// What a program and a system call may do with a page after mprotect(). The kernel keeps the
// rights in the page table entry, so each change has to replace all of them. Try every way to
// get to a page: private and shared, with and without a file, untouched, read, written, and
// shared with a child.
#define _GNU_SOURCE
#include <errno.h>
#include <setjmp.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>

enum { PAGE = 4096, PAGES = 3, CALLS = 64 };
enum access { LOAD, STORE, RUN, CALL_READS, CALL_WRITES, ACCESSES };
enum state { UNTOUCHED, READ, WRITTEN, WITH_CHILD, STATES };
static const char *const accesses[] = {"load", "store", "run", "read by a call", "written by a call"};
static const char *const kinds[] = {"private", "shared", "private file", "shared file"};
static const char *const states[] = {"untouched", "read", "written", "shared with a child"};
static const uint32_t ret = 0xd65f03c0;
static sigjmp_buf back;
static volatile sig_atomic_t code;
static int channel[2], source;

static void handler(int number, siginfo_t *info, void *context) {
    (void)context;
    code = number == SIGSEGV ? info->si_code : -1;
    siglongjmp(back, 1);
}

// 1 if it worked, 0 if it was refused in the right way, -1 if something else happened
static int attempt(enum access access, char *page) {
    if (sigsetjmp(back, 1)) return code == SEGV_ACCERR ? 0 : -1;
    char copy[CALLS];
    ssize_t n;
    switch (access) {
    case LOAD: (void)*(volatile char *)page; return 1;
    case STORE: *(volatile uint32_t *)page = ret; return 1;
    case RUN: ((void (*)(void))page)(); return 1;
    case CALL_READS:
        n = write(channel[1], page, CALLS);
        if (n < 0) return errno == EFAULT ? 0 : -1;
        return n == CALLS && read(channel[0], copy, CALLS) == CALLS ? 1 : -1;
    default:
        n = pread(source, page, CALLS, 0);
        return n == CALLS ? 1 : n < 0 && errno == EFAULT ? 0 : -1;
    }
}
static bool allowed(enum access access, int rights) {
    if (access == RUN) return rights & PROT_EXEC;
    return rights & (access == STORE || access == CALL_WRITES ? PROT_WRITE : PROT_READ);
}

static int file(void) {
    char name[] = "access-rights.XXXXXX";
    const int fd = mkstemp(name);
    uint32_t code_bytes[PAGES * PAGE / 4];
    for (unsigned i = 0; i < PAGES * PAGE / 4; i++) code_bytes[i] = ret;
    if (fd < 0 || unlink(name) || write(fd, code_bytes, sizeof code_bytes) != sizeof code_bytes) {
        perror("file");
        exit(2);
    }
    return fd;
}

static const char *name(int rights) {
    static char text[2][4];
    static int next;
    char *s = text[next ^= 1];
    snprintf(s, 4, "%c%c%c", rights & PROT_READ ? 'r' : '-', rights & PROT_WRITE ? 'w' : '-',
             rights & PROT_EXEC ? 'x' : '-');
    return s;
}

int main(void) {
    // Linux decides by itself what write-only and execute-only pages allow. Leave them out.
    static const int rights[] = {PROT_NONE, PROT_READ, PROT_READ | PROT_WRITE, PROT_READ | PROT_EXEC,
                                 PROT_READ | PROT_WRITE | PROT_EXEC};
    enum { RIGHTS = sizeof rights / sizeof *rights };
    struct sigaction action = {.sa_sigaction = handler, .sa_flags = SA_SIGINFO | SA_NODEFER};
    const int numbers[] = {SIGSEGV, SIGBUS, SIGILL, SIGTRAP};
    for (int i = 0; i < 4; i++) sigaction(numbers[i], &action, NULL);
    source = file();
    if (pipe(channel)) return 2;
    int cases = 0, wrong = 0;
    for (int kind = 0; kind < 4; kind++)
    for (int state = 0; state < STATES; state++)
    for (int from = 2; from < RIGHTS; from += 2) // both allow writing
    for (int to = 0; to < RIGHTS; to++)
    for (int access = 0; access < ACCESSES; access++) {
        const int fd = kind < 2 ? -1 : file();
        const int flags = (kind & 1 ? MAP_SHARED : MAP_PRIVATE) | (kind < 2 ? MAP_ANONYMOUS : 0);
        char *page = mmap(NULL, PAGES * PAGE, rights[from], flags, fd, 0);
        if (page == MAP_FAILED) return perror("mmap"), 2;
        if (fd >= 0) close(fd);
        if (state == READ) (void)*(volatile char *)page;
        if (state >= WRITTEN) for (int i = 0; i < PAGE / 4; i++) ((volatile uint32_t *)page)[i] = ret;
        __builtin___clear_cache(page, page + PAGE);
        const pid_t child = state == WITH_CHILD ? fork() : 0;
        if (state == WITH_CHILD && !child) {
            pause();
            _exit(0);
        }
        // An untouched page without a file holds no code yet.
        const bool code_there = kind >= 2 || state >= WRITTEN;
        const char *step = "with the new rights";
        int got = 0, want = 0;
        bool ok = !mprotect(page, PAGE, rights[to]);
        for (int again = 0; ok && again < 2; again++) { // the second time with a page that is there
            if (access == RUN && !code_there && allowed(RUN, rights[to])) break;
            got = attempt(access, page);
            want = allowed(access, rights[to]);
            ok = got == want;
        }
        if (ok) { // back to all rights that it had, and the page next to it never changed
            step = "with the old rights again";
            ok = !mprotect(page, PAGE, rights[from]);
            for (int other = LOAD; ok && other < ACCESSES; other++) {
                if (other == RUN && (!code_there || access == CALL_WRITES)) continue;
                got = attempt(other, page + (other == CALL_WRITES ? PAGE : 0));
                want = allowed(other, rights[from]);
                ok = got == want;
            }
        }
        cases++;
        if (!ok && wrong++ < 12)
            printf("WRONG: %s, %s, %s to %s, %s, %s: %d instead of %d\n", kinds[kind], states[state],
                   name(rights[from]), name(rights[to]), accesses[access], step, got, want);
        if (child) {
            kill(child, SIGKILL);
            waitpid(child, NULL, 0);
        }
        munmap(page, PAGES * PAGE);
    }
    printf("%s access rights: %d cases, %d wrong\n", wrong ? "FAIL" : "PASS", cases, wrong);
    return wrong != 0;
}
