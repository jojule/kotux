// SPDX-License-Identifier: GPL-2.0-only
// Run in an ARM64 guest. See docs/building.md.
// A seccomp filter and a SIGSYS handler must see the address of the program
// that made the system call.
#define _GNU_SOURCE
#include <errno.h>
#include <linux/filter.h>
#include <linux/seccomp.h>
#include <signal.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <sys/prctl.h>
#include <sys/syscall.h>
#include <ucontext.h>

extern char after_call[];
static __attribute__((noinline)) long call(long number) {
    register long x8 __asm__("x8") = number, x0 __asm__("x0") = 0;
    __asm__ volatile("svc #0\n.globl after_call\nafter_call:" : "+r"(x0) : "r"(x8) : "memory");
    return x0;
}

static volatile uintptr_t trapped, resumed;
static volatile int trapped_number;
static void handler(int number, siginfo_t *info, void *context) {
    (void)number;
    trapped = (uintptr_t)info->si_call_addr;
    trapped_number = info->si_syscall;
    resumed = ((ucontext_t *)context)->uc_mcontext.pc;
}

#define FIELD(name) BPF_STMT(BPF_LD | BPF_W | BPF_ABS, offsetof(struct seccomp_data, name))
#define ANSWER(value) BPF_STMT(BPF_RET | BPF_K, (value))
int main(void) {
    uintptr_t here = (uintptr_t)after_call;
    struct sock_filter filter[] = {
        FIELD(nr),
        BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, SYS_getppid, 2, 0),
        BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, SYS_getuid, 0, 7),
        ANSWER(SECCOMP_RET_TRAP),
        FIELD(instruction_pointer),
        BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, (uint32_t)here, 0, 3),
        BPF_STMT(BPF_LD | BPF_W | BPF_ABS, offsetof(struct seccomp_data, instruction_pointer) + 4),
        BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, (uint32_t)((uint64_t)here >> 32), 0, 1),
        ANSWER(SECCOMP_RET_ERRNO | ERANGE),
        ANSWER(SECCOMP_RET_ERRNO | EDOM),
        ANSWER(SECCOMP_RET_ALLOW),
    };
    struct sock_fprog program = {sizeof filter / sizeof *filter, filter};
    struct sigaction action = {.sa_sigaction = handler, .sa_flags = SA_SIGINFO};
    if (sigaction(SIGSYS, &action, NULL) || prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0) ||
        prctl(PR_SET_SECCOMP, SECCOMP_MODE_FILTER, &program)) {
        perror("seccomp");
        return 2;
    }
    long result = call(SYS_getppid);
    call(SYS_getuid);
    int failed = result != -ERANGE || trapped != here || resumed != here || trapped_number != SYS_getuid;
    printf("%s filter %s, signal %#lx, context %#lx, expected %#lx\n", failed ? "FAIL" : "PASS",
           result == -ERANGE ? "matches" : "sees another address", (long)trapped, (long)resumed, (long)here);
    return failed;
}
