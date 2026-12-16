// SPDX-License-Identifier: MIT
// Launch macOS Kotux with a disposable disk. Stop before executing guest instructions.
#include <kotux/Client.h>
#include <kotux/Channel.h>
#include <assert.h>
#include <signal.h>
#include <stdio.h>
#include <sys/wait.h>

static struct processor *next_slice(struct machine *m) {
    for (;;) {
        for (unsigned i = 0; i < m->count; ++i)
            if (atomic_load_explicit(&m->cpu[i].turn, memory_order_acquire) & 1) {
                assert(m->cpu[i].command == RUN_USER);
                return &m->cpu[i];
            }
        usleep(1000);
    }
}

int main(int argc, char **argv) {
    if (argc != 3) {
        fprintf(stderr, "Usage: %s path/to/kotux disposable.ext4\n", argv[0]);
        return 2;
    }
    int pair[2], console[2];
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, pair) || pipe(console)) return 1;
    pid_t pid = fork();
    if (pid == -1) return 1;
    if (pid == 0) {
        close(pair[0]);
        close(console[0]);
        close(console[1]);
        if (dup2(pair[1], 3) < 0) _exit(126);
        if (pair[1] != 3) close(pair[1]);
        execl(argv[1], argv[1], (char *)NULL);
        _exit(127);
    }
    alarm(30);
    close(pair[1]);
    unsigned state;
    uint64_t generation;
    int fd = pair[0];
    struct kotux_client c = {0};
    int rc = kotux_status(fd, &state, &generation);
    if (!rc && !state)
        rc = kotux_start(&c, fd, argv[2], console[0], STDERR_FILENO,
                         (struct kotux_device){0}, KOTUX_AUDIO, NULL);
    if (!rc && !c.control) rc = EPROTO;
    if (!rc) rc = kotux_status(fd, &state, &generation);
    if (!rc && (state != 1 || c.services != KOTUX_AUDIO ||
                (c.features & KOTUX_FEATURES) != KOTUX_FEATURES)) rc = EPROTO;
    for (int attempts = 0; !rc && attempts < 8; ++attempts) {
        struct processor *p = next_slice(c.control);
        unsigned char *page;
        uint64_t pc = p->regs.pc;
        rc = kotux_translate_page(&c, p, pc, EXEC_PAGE, &page);
        if (!rc) {
            uint32_t word;
            if ((pc & 3) || !pc || !p->regs.sp) { rc = EPROTO; break; }
            memcpy(&word, page + pc % MACHINE_PAGE, sizeof word);
            printf("PASS Linux handed off PC 0x%llx, first instruction 0x%08x, %u CPUs\n",
                   (unsigned long long)pc, word, c.control->count);
            break;
        }
        if (rc != EFAULT || attempts == 7) break;
        p->address = pc;
        p->reason = PAGE_FAULT;
        p->command = TRAP;
        handoff(p, 0);
        rc = 0;
    }
    close(fd);
    close(console[0]);
    close(console[1]);
    kotux_unmap(&c);
    int status = 0;
    if (waitpid(pid, &status, 0) != pid || status) rc = EIO;
    if (rc) fprintf(stderr, "Boot probe failed: %s\n", strerror(rc));
    return rc != 0;
}
