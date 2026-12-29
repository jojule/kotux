// SPDX-License-Identifier: MIT
#include <kotux/Client.h>
#include <kotux/Channel.h>
#include <assert.h>
#include <fcntl.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <stdio.h>
_Static_assert(MACHINE_ABI == 0x54580105u && MACHINE_PAGE == 4096 && MACHINE_CPUS == 6 &&
                   MACHINE_MAX_RAM == (4ULL << 30),
               "protocol");
static void *mapping(int fd, size_t n) {
    void *p = mmap(NULL, n, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    assert(p != MAP_FAILED);
    return p;
}
static void check_hostname(void) {
    assert(kotux_valid_initial_hostname(""));
    assert(kotux_valid_initial_hostname("Demo-01"));
    assert(!kotux_valid_initial_hostname("-demo"));
    assert(!kotux_valid_initial_hostname("demo-"));
    assert(!kotux_valid_initial_hostname("host.example"));
    assert(!kotux_valid_initial_hostname("host init=/bin/sh"));
    assert(!kotux_valid_initial_hostname("host\nother"));
    char name[KOTUX_HOSTNAME_BYTES];
    memset(name, 'a', sizeof name);
    assert(!kotux_valid_initial_hostname(name));
    name[sizeof name - 1] = 0;
    assert(kotux_valid_initial_hostname(name));
}
static unsigned open_files(void) {
    unsigned n = 0;
    for (int fd = 0; fd < 256; fd++) n += fcntl(fd, F_GETFD) >= 0;
    return n;
}
// Send guest RAM as "count" files that each hold one window, and map it.
static void check_parts(unsigned count) {
    const uint64_t part = 16384, bytes = count * part;
    const unsigned before = open_files();
    int s[2], files[KOTUX_ATTACH_MAX], received[KOTUX_ATTACH_MAX];
    assert(!socketpair(AF_UNIX, SOCK_STREAM, 0, s));
    for (unsigned i = 0; i <= count; i++) {
        char name[] = "/tmp/kotux-parts.XXXXXX", *dir = getenv("TMPDIR"), path[1024];
        snprintf(path, sizeof path, "%s/%s", dir ? dir : "/tmp", name + 5);
        assert((files[i] = mkstemp(path)) >= 0 && !unlink(path));
        assert(!ftruncate(files[i], i ? (off_t)bytes : MACHINE_BYTES));
        if (i) assert(pwrite(files[i], &i, sizeof i, (off_t)((i - 1) * part + 16)) == sizeof i);
    }
    struct machine *m = mapping(files[0], MACHINE_BYTES);
    m->abi = MACHINE_ABI;
    m->count = 1;
    m->bytes = bytes;
    struct message msg = {.op = ATTACH, .value = {part}};
    unsigned n = count + 1;
    assert(attach_header(MACHINE_ABI, s[0], &msg, true, files, &n));
    assert(attach_header(MACHINE_ABI, s[1], &msg, false, received, &n) && n == count + 1);
    struct kotux_client c = {0};
    assert(kotux_map_parts(&c, received[0], received + 1, count, part / 2) == EPROTO);
    assert(kotux_map_parts(&c, received[0], received + 1, count - 1, part) == EPROTO);
    assert(kotux_map_parts(&c, received[0], received + 1, count, 0) == EPROTO);
    assert(!ftruncate(files[count], (off_t)(bytes - part)));
    assert(kotux_map_parts(&c, received[0], received + 1, count, part) == EPROTO && !c.control);
    assert(!ftruncate(files[count], (off_t)bytes));
    assert(pwrite(files[count], &count, sizeof count, (off_t)(bytes - part + 16)) == sizeof count);
    assert(!kotux_map_parts(&c, received[0], received + 1, count, part) && c.bytes == bytes);
    while (n) close(received[--n]);
    // Write across every border and find both halves in their own files.
    for (unsigned i = 1; i <= count; i++) {
        unsigned value;
        memcpy(&value, c.ram + (i - 1) * part + 16, sizeof value);
        assert(value == i);
        if (i < count) memset(c.ram + i * part - 1, 7, 2);
    }
    for (unsigned i = 1; i < count; i++) {
        unsigned char left = 0, right = 0;
        assert(pread(files[i], &left, 1, (off_t)(i * part - 1)) == 1 && left == 7);
        assert(pread(files[i + 1], &right, 1, (off_t)(i * part)) == 1 && right == 7);
    }
    kotux_unmap(&c);
    // Only ATTACH may carry files. A refused frame leaves none open.
    msg = (struct message){.op = START};
    n = count + 1;
    const unsigned held = open_files();
    assert(attach_header(MACHINE_ABI, s[0], &msg, true, files, &n));
    assert(!attach_header(MACHINE_ABI, s[1], &msg, false, received, &n) && open_files() == held);
    munmap(m, MACHINE_BYTES);
    for (unsigned i = 0; i <= count; i++) close(files[i]);
    close(s[0]);
    close(s[1]);
    assert(open_files() == before);
}
int main(void) {
    check_hostname();
    check_parts(2);
    check_parts(KOTUX_RAM_PARTS_MAX);
    int s[2], fds[2];
    assert(!socketpair(AF_UNIX, SOCK_STREAM, 0, s));
    int pid = fork();
    assert(pid >= 0);
    alarm(6);
    int sock = pid ? s[0] : s[1];
    close(pid ? s[1] : s[0]);
    struct message msg = {.op = ATTACH};
    if (pid) {
        for (unsigned i = 0; i < 2; i++) {
            FILE *f = tmpfile();
            assert(f);
            fds[i] = fileno(f);
            assert(!ftruncate(fds[i], i ? MACHINE_PAGE * 2 : MACHINE_BYTES));
        }
    } else
        assert(header(sock, &msg, false, fds) && msg.op == ATTACH);
    struct machine *m = mapping(fds[0], MACHINE_BYTES);
    unsigned char *mem = mapping(fds[1], 2 * MACHINE_PAGE);
    struct processor *p = &m->cpu[0];
    if (pid) {
        m->abi = MACHINE_ABI;
        m->count = 1;
        m->bytes = 2 * MACHINE_PAGE;
        assert(header(sock, &msg, true, fds) && header(sock, &msg, false, NULL) &&
               msg.op == ATTACH);
        for (unsigned i = 0; i < 2; i++) {
            p->command = RUN_USER;
            p->regs.pc = 0x42c;
            handoff(p, 1);
            assert(acquire_turn(m, p, 1) && p->command == TRANSLATE && p->permission == WRITE_PAGE);
            p->offset = i ? MACHINE_PAGE : UINT64_MAX;
            handoff(p, 1);
            assert(acquire_turn(m, p, 1) && p->command == TRAP &&
                   p->reason == (i ? TIMESLICE : PAGE_FAULT));
            if (!i)
                assert(p->address == 0x4123 && p->regs.pc == 0x42c);
            p->translations++;
        }
        assert(mem[MACHINE_PAGE + 0x123] == 123 && p->regs.pc == 0x430 && p->retired == 1);
        // The next instruction is a simulated ARM64 SVC. A normal exit
        // points past the instruction, unlike the retryable fault above.
        p->command = RUN_USER;
        handoff(p, 1);
        assert(acquire_turn(m, p, 1) && p->command == TRAP && p->reason == SYSCALL);
        assert(p->regs.pc == 0x434 && p->regs.x[8] == 172 && p->retired == 2);
        int status;
        assert(waitpid(pid, &status, 0) == pid && !status);
        puts("PASS descriptor transfer, RAM in 1, 2 and 64 files, simulated write fault + retry, shared RAM write, "
             "SVC return PC and instruction count");
    } else {
        struct kotux_client client = {0};
        assert(kotux_map(&client, fds[0], fds[0]) == EPROTO);
        assert(!kotux_map(&client, fds[0], fds[1]));
        p = &client.control->cpu[0];
        assert(client.bytes == MACHINE_PAGE * 2 && header(sock, &msg, true, NULL));
        for (unsigned i = 0; i < 2; i++) {
            assert(acquire_turn(m, p, 0) && p->command == RUN_USER && p->translations == i);
            unsigned char *page;
            assert(kotux_translate_page(&client, p, 0x4123, READ_PAGE | WRITE_PAGE, &page) ==
                   EINVAL);
            int rc = kotux_translate_page(&client, p, 0x4123, WRITE_PAGE, &page);
            if (rc == EFAULT) {
                p->reason = PAGE_FAULT;
                p->address = 0x4123;
            } else {
                assert(rc == 0 && page == client.ram + MACHINE_PAGE);
                page[0x123] = 123;
                p->regs.pc += 4;
                p->retired++;
                p->reason = TIMESLICE;
            }
            p->command = TRAP;
            handoff(p, 0);
        }
        assert(acquire_turn(m, p, 0) && p->command == RUN_USER && p->regs.pc == 0x430);
        p->regs.x[8] = 172; // Linux ARM64 getpid
        p->regs.pc += 4;
        p->retired++;
        p->command = TRAP;
        p->reason = SYSCALL;
        handoff(p, 0);
        kotux_unmap(&client);
    }
    return 0;
}
