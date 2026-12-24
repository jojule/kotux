// SPDX-License-Identifier: GPL-2.0-only
// A signal must not change the stack just below SP, except for the frame record.
// Linux reserves 4 KiB there for registers and leaves the unused part alone.
// libffi 3.4 moves SP above the arguments of a call for two instructions.
#define _GNU_SOURCE
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/syscall.h>
#include <ucontext.h>
#include <unistd.h>

enum { SIZE = 65536, RECORD = 16, REQUIRED = 256, PATTERN = 0xa5 };
static unsigned char stack[SIZE] __attribute__((aligned(16)));
static volatile uint64_t seen, marks;

static void handler(int sig, siginfo_t *info, void *context) {
    ucontext_t *u = context;
    seen = u->uc_mcontext.sp;
    (void)info;
    (void)sig;
    // The records must end with a zero magic and size.
    unsigned char *p = u->uc_mcontext.__reserved;
    for (unsigned offset = 0; offset < 4096;) {
        uint32_t head[2];
        memcpy(head, p + offset, sizeof head);
        if (!head[0] && !head[1]) {
            marks = 1;
            break;
        }
        if (head[1] < 16 || head[1] % 16) break;
        offset += head[1];
    }
}

int main(void) {
    struct sigaction action = {.sa_sigaction = handler, .sa_flags = SA_SIGINFO};
    sigaction(SIGUSR1, &action, NULL);
    unsigned char *top = stack + SIZE;
    memset(stack, PATTERN, SIZE);
    long process = getpid(), thread = syscall(SYS_gettid);
    register long x8 __asm__("x8") = SYS_tgkill;
    register long x0 __asm__("x0") = process;
    register long x1 __asm__("x1") = thread;
    register long x2 __asm__("x2") = SIGUSR1;
    // The signal arrives when the system call returns, with SP at the top.
    __asm__ volatile("mov x19, sp\n\tmov sp, %4\n\tsvc #0\n\tmov sp, x19"
                     : "+r"(x0) : "r"(x8), "r"(x1), "r"(x2), "r"(top) : "x19", "memory", "cc");
    unsigned intact = 0;
    while (intact < SIZE - RECORD && top[-RECORD - 1 - (int)intact] == PATTERN) intact++;
    int ok = !x0 && seen == (uint64_t)top && marks && intact >= REQUIRED && intact < SIZE - RECORD;
    printf("%s %u bytes below the frame record are intact, at least %u required%s\n", ok ? "PASS" : "FAIL",
           intact, REQUIRED, marks ? "" : ", no end mark");
    return !ok;
}
