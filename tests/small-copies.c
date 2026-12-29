// SPDX-License-Identifier: GPL-2.0-only
// A system call must write an aligned value of 2, 4 or 8 bytes at once, also at the end
// of a longer copy. If it writes the bytes one by one, another thread can see half of
// the value.
// This client makes system calls in the place of the first program on a disposable
// disk, without executing guest instructions. Meanwhile a second thread looks at the
// value in the guest's memory, as a program on another virtual CPU could.
#include <kotux/Client.h>
#include <kotux/Channel.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/wait.h>

enum {
    LINUX_MOUNT = 40, LINUX_FTRUNCATE = 46, LINUX_OPENAT = 56, LINUX_READ = 63,
    LINUX_PREAD = 67, LINUX_PWRITE = 68, LINUX_MMAP = 222
};
// A look takes the cache line away from the CPU that runs Linux. The bytes of the next
// system call then wait for the line and arrive together. So look less often than Linux
// writes. If it writes single bytes, about one in a thousand looks finds half a value.
enum { CHANGES = 50000, INTERVAL_NS = 1000 };

struct request {
    int number, file;
    uint64_t address, offset;
};

// The longest copy, in 8-byte steps
enum { SPACE = 72 };
#define VALUE 0x1111111111111111
#define OTHER 0x2222222222222222

static struct kotux_client client;
static unsigned size;
static uint64_t values[2];
static atomic_uint changes, halves;

static void fail(const char *what, int code) {
    fprintf(stderr, "%s failed: %d\n", what, code);
    exit(2);
}

static struct processor *turn(void) {
    for (unsigned i = 0;; i = (i + 1) % client.control->count)
        if (atomic_load_explicit(&client.control->cpu[i].turn, memory_order_acquire) & 1)
            return &client.control->cpu[i];
}

static int64_t call(const char *name, int number, const uint64_t arguments[6]) {
    struct processor *p = turn();
    memcpy(p->regs.x, arguments, 6 * sizeof *arguments);
    p->regs.x[8] = number;
    p->regs.pc += 4;
    p->reason = SYSCALL;
    p->command = TRAP;
    handoff(p, 0);
    const int64_t result = turn()->regs.x[0];
    if (result >= 0) return result;
    fprintf(stderr, "%s failed: Linux error %lld\n", name, -(long long)result);
    exit(2);
}
#define CALL(name, ...) call(#name, LINUX_##name, (const uint64_t[6]){__VA_ARGS__})

// Have Linux make a page present and writable, and find it in the shared memory.
static unsigned char *guest(uint64_t address) {
    for (;;) {
        struct processor *p = turn();
        unsigned char *page;
        const int error = kotux_translate_page(&client, p, address, WRITE_PAGE, &page);
        if (!error) return page + address % MACHINE_PAGE;
        if (error != EFAULT) fail("Translation", error);
        p->address = address;
        p->reason = PAGE_FAULT;
        p->command = TRAP;
        handoff(p, 0);
    }
}

static uint64_t load(const void *word) {
    if (size == 2) return *(const volatile uint16_t *)word;
    if (size == 4) return *(const volatile uint32_t *)word;
    return *(const volatile uint64_t *)word;
}

static void *watch(void *word) {
    uint64_t last = 0, next = 0;
    while (changes < CHANGES) {
        const uint64_t value = load(word);
        if (value != last) {
            if (value != values[0] && value != values[1]) halves++;
            changes++;
            last = value;
        }
        while (clock_gettime_nsec_np(CLOCK_UPTIME_RAW) < next);
        next = clock_gettime_nsec_np(CLOCK_UPTIME_RAW) + INTERVAL_NS;
    }
    return NULL;
}

static void make(const char *what, const struct request *r, unsigned bytes) {
    const uint64_t arguments[6] = {r->file, r->address, bytes, r->offset};
    const int64_t copied = call(what, r->number, arguments);
    if (copied != bytes) fail(what, copied);
}

// One request writes the value, alone or at the end of a longer copy. The other one
// replaces it with a multiple of 8 bytes, which even older versions write at once.
static bool check(const char *what, unsigned char *target, uint64_t value,
                  struct request small, struct request whole) {
    static const struct { unsigned bytes, size; } copies[] = {
        {2, 2}, {4, 4}, {8, 8}, {10, 2}, {12, 4}, {66, 2}, {68, 4}
    };
    bool good = true;
    for (unsigned i = 0; i < sizeof copies / sizeof *copies; i++) {
        const unsigned bytes = copies[i].bytes;
        size = copies[i].size;
        const uint64_t mask = UINT64_MAX >> (64 - 8 * size);
        values[0] = value & mask;
        values[1] = OTHER & mask;
        changes = halves = 0;
        pthread_t thread;
        const int error = pthread_create(&thread, NULL, watch, target + bytes - size);
        if (error) fail("Thread", error);
        while (changes < CHANGES) {
            make(what, &small, bytes);
            make(what, &whole, (bytes + 7) / 8 * 8);
        }
        pthread_join(thread, NULL);
        printf("%s %s, last %u of %u bytes: %u of %u values were half-written\n",
               halves ? "FAIL" : "PASS", what, size, bytes, halves, changes);
        if (halves) good = false;
    }
    return good;
}

static bool check_all(void) {
    // One page for names and values, and one to write to.
    enum { READ_WRITE = 3, SHARED = 1, PRIVATE_ANONYMOUS = 0x22, CREATE = 0102, HERE = -100 };
    const uint64_t own = CALL(MMAP, 0, 2 * MACHINE_PAGE, READ_WRITE, PRIVATE_ANONYMOUS, -1);
    const uint64_t target = own + MACHINE_PAGE;
    char *text = (char *)guest(own);
    strcpy(text, "/small-copies");
    const int file = CALL(OPENAT, HERE, own, CREATE, 0600);
    CALL(FTRUNCATE, file, MACHINE_PAGE);
    const uint64_t mapped = CALL(MMAP, 0, MACHINE_PAGE, READ_WRITE, SHARED, file);
    strcpy(text, "/proc");
    CALL(MOUNT, own + 1, own, own + 1);
    strcpy(text, "/proc/self/mem");
    const int memory = CALL(OPENAT, HERE, own, 2);
    strcpy(text, "/dev/zero");
    const int zero = CALL(OPENAT, HERE, own, 0);
    // The system calls find their values at unaligned addresses and offsets.
    enum { FROM = 1025, BACK = FROM + SPACE };
    unsigned char *page = guest(mapped);
    memset(text + FROM, VALUE & 0xff, SPACE);
    memset(text + BACK, OTHER & 0xff, SPACE);
    memcpy(page + FROM, text + FROM, 2 * SPACE);
    const struct request
        write_file = {LINUX_PWRITE, file, own + FROM, 0}, restore_file = {LINUX_PWRITE, file, own + BACK, 0},
        write_memory = {LINUX_PWRITE, memory, own + FROM, target}, restore = {LINUX_PWRITE, memory, own + BACK, target},
        read_file = {LINUX_PREAD, file, target, FROM}, reread = {LINUX_PREAD, file, target, BACK},
        clear = {LINUX_READ, zero, target, 0};
    bool good = check("pwrite() to a mapped file", page, VALUE, write_file, restore_file);
    good &= check("write to /proc/self/mem", guest(target), VALUE, write_memory, restore);
    good &= check("pread() from a file", guest(target), VALUE, read_file, reread);
    good &= check("read() of /dev/zero", guest(target), 0, clear, restore);
    return good;
}

int main(int count, char **args) {
    if (count != 3) {
        fprintf(stderr, "Usage: %s path/to/kotux disposable.ext4\n", args[0]);
        return 2;
    }
    int pair[2], console[2];
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, pair) || pipe(console)) return 2;
    const pid_t child = fork();
    if (child < 0) return 2;
    if (!child) {
        close(pair[0]);
        close(console[0]);
        close(console[1]);
        if (dup2(pair[1], 3) < 0) _exit(126);
        if (pair[1] != 3) close(pair[1]);
        execl(args[1], args[1], (char *)NULL);
        _exit(127);
    }
    // Keep the results if the alarm ends the test.
    setvbuf(stdout, NULL, _IOLBF, 0);
    alarm(60);
    close(pair[1]);
    const int error = kotux_start(&client, pair[0], args[2], console[0], STDERR_FILENO,
                                  (struct kotux_device){0}, 0, NULL);
    if (error) {
        fprintf(stderr, "Start failed: %s\n", strerror(error));
        return 2;
    }
    const bool good = check_all();
    close(pair[0]);
    int status;
    if (waitpid(child, &status, 0) != child || status) fail("Service", status);
    return !good;
}
