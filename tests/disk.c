// SPDX-License-Identifier: GPL-2.0-only
// Flushes and requests of the disk image on host threads, and access to it after a save or a
// suspend.
// The argument is an empty folder on APFS.
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/clonefile.h>
#include <sys/stat.h>
#include <sys/uio.h>

// What checkpoint.c and Linux define
#define SECOND 1000000000ULL
#define RAW_NOW() clock_gettime_nsec_np(CLOCK_UPTIME_RAW)
static int kotux_disk_fd = -1;
static atomic_int failures, wakes;
static atomic_bool pause_goes_on; // and holds the interrupt lock
static void machine_disk_failed(void) { failures++; }
static int fail(int error) { errno = error; return -1; }
static atomic_bool ram_flush; // is under way
static void finish_ram_flush(void) { while (ram_flush) usleep(100); }
static atomic_bool saving;
static bool storage_busy(void) { return saving; }
static atomic_size_t marked; // bytes that the next save must look at
static void machine_disk_write(uint64_t offset, size_t size);
static atomic_size_t announced; // guest memory that the host is about to change
static void machine_ram_output(void *data, size_t size) { (void)data; announced += size; }
void kotux_disk_wake(void) {
    while (pause_goes_on) usleep(100);
    wakes++;
}

// Storage that takes as long as the test wants, and fails when it wants. A flush
// saves what each CPU has written before the flush began, and nothing newer.
enum { CPUS = 6, ROUNDS = 1000 };
static atomic_int written[CPUS], stored[CPUS];
static atomic_bool hold, broken, full, interrupted;
static atomic_int calls, under_way, slow_every = 8;
static _Thread_local int own_calls;
static int test_fsync(int fd) {
    int seen[CPUS];
    (void)fd;
    assert(!under_way++); // one at a time
    calls++;
    own_calls++;
    for (int i = 0; i < CPUS; i++) seen[i] = written[i];
    while (hold) usleep(100);
    if (calls % slow_every == 0) usleep(400); // longer than a vCPU waits for it
    for (int i = 0; i < CPUS; i++) stored[i] = seen[i];
    under_way--;
    if (interrupted) return interrupted = false, errno = EINTR, -1;
    return broken ? errno = EIO, -1 : full ? errno = ENOSPC, -1 : 0;
}
// A system without room for another thread
static atomic_bool crowded;
static int test_create(pthread_t *thread, const pthread_attr_t *attr, void *(*start)(void *), void *arg) {
    return crowded ? EAGAIN : pthread_create(thread, attr, start, arg);
}
// Nobody may read or write the live disk while its map is copied.
static atomic_int guest_writes;
bool kotux_disk_ready(bool write);
// Requests of the guest can take long and fail, and none may be made during a cut.
enum { SECTOR = 512 };
static atomic_bool hold_requests, broken_requests, short_requests, cutting, sometimes_slow;
static atomic_int made;
static _Thread_local int own_requests;
static ssize_t test_request(int fd, const struct iovec *memory, int pieces, off_t at, bool write) {
    assert(!cutting && (write || announced));
    own_requests++;
    if (made++ % 8 == 0 && sometimes_slow) usleep(500);
    while (hold_requests) usleep(100);
    if (broken_requests) return errno = EIO, -1;
    // Take only the first piece if the test wants less than everything.
    struct iovec part = *memory;
    if (pieces == 1) part.iov_len /= 2;
    const struct iovec *what = short_requests ? &part : memory;
    const ssize_t n = (write ? pwritev : preadv)(fd, what, short_requests ? 1 : pieces, at);
    assert(!cutting);
    return n;
}
static ssize_t test_pwritev(int fd, const struct iovec *memory, int pieces, off_t at) {
    return test_request(fd, memory, pieces, at, true);
}
static ssize_t test_preadv(int fd, const struct iovec *memory, int pieces, off_t at) {
    return test_request(fd, memory, pieces, at, false);
}
// Nobody may read or write the live disk while its map is copied.
static ssize_t test_pwrite(int fd, const void *bytes, size_t n, off_t at) {
    assert(n == SECTOR);
    if (fd == kotux_disk_fd) for (int i = 0; i < 20; i++) assert(!guest_writes && !kotux_disk_ready(false));
    return pwrite(fd, bytes, n, at);
}
// Hints about what to read next
static atomic_bool hold_hints;
static atomic_int hints;
static atomic_llong hint;
static int test_hint(int fd, int command, struct radvisory *range) {
    assert(fd == kotux_disk_fd && command == F_RDADVISE && range->ra_count == 256 << 10);
    hint = range->ra_offset;
    hints++;
    while (hold_hints) usleep(100);
    return fcntl(fd, command, range);
}
#define fcntl test_hint
#define fsync test_fsync
#define pthread_create test_create
#define pwrite test_pwrite
#define pwritev test_pwritev
#define preadv test_preadv
#include "disk.inc"
#undef fcntl
#undef fsync
#undef pthread_create
#undef pwrite
#undef pwritev
#undef preadv
static void machine_disk_write(uint64_t offset, size_t size) {
    (void)offset;
    assert(!cutting);
    marked += size;
}

static void finished(uint64_t number, int result) {
    while (!kotux_disk_flushed(number)) usleep(100);
    assert(kotux_disk_flushed(number) == result);
}

static void *write_and_flush(void *cpu) {
    const intptr_t i = (intptr_t)cpu;
    for (int n = 1; n <= ROUNDS; n++) {
        written[i] = n;
        finished(kotux_disk_flush(), 1);
        assert(stored[i] == n);
    }
    return NULL;
}

static void all_cpus(void) {
    pthread_t threads[CPUS];
    for (int i = 0; i < CPUS; i++) written[i] = stored[i] = 0;
    for (intptr_t i = 0; i < CPUS; i++) assert(!pthread_create(&threads[i], NULL, write_and_flush, (void *)i));
    for (int i = 0; i < CPUS; i++) pthread_join(threads[i], NULL);
    machine_finish_disk();
    assert(flushes.done == flushes.wanted && flushes.begun == flushes.done);
}

static void *wait_for(void *step) {
    ((void (*)(void))step)();
    return NULL;
}
static atomic_bool returned;
static void cut(void) { finish_flush(); returned = true; }
static void save(void) { assert(!sync_disk()); returned = true; }
static void end(void) { machine_finish_disk(); returned = true; }
static void unshared(void) { finish_unsharing(); returned = true; }

static void flush_tests(void) {
    uint64_t numbers[4];
    // Without a thread each flush is over when the call returns. The next one starts it.
    crowded = true;
    all_cpus();
    assert(calls == CPUS * ROUNDS && !flushes.started && kotux_disk_flushed(kotux_disk_flush()) == 1);
    crowded = false;
    calls = 0;

    for (int i = 0; i < 100; i++) finished(kotux_disk_flush(), 1);
    assert(calls == 100 && !failures);

    // No CPU flushes by itself, however quick storage has been.
    slow_every = INT_MAX;
    const int own = own_calls;
    for (int i = 0; i < 1000; i++) finished(kotux_disk_flush(), 1);
    assert(own_calls == own);
    pthread_t thread;

    // Slow storage: the caller comes back soon. What it asks for meanwhile is not
    // covered by the flush under way, but one more is enough for all of it.
    calls = 100;
    hold = true;
    numbers[0] = kotux_disk_flush();
    while (calls < 101) usleep(100);
    for (int i = 1; i < 4; i++) numbers[i] = kotux_disk_flush();
    assert(numbers[1] == numbers[0] + 1 && numbers[2] == numbers[1] && numbers[3] == numbers[1]);
    for (int i = 0; i < 4; i++) assert(!kotux_disk_flushed(numbers[i]));
    const int before = wakes;
    hold = false;
    finished(numbers[1], 1);
    finished(numbers[0], 1);
    machine_finish_disk();
    assert(calls == 102);
    while (wakes < before + 2) usleep(100);

    // After an error no flush succeeds any more, because the OS may not report it again.
    hold = broken = true;
    numbers[0] = kotux_disk_flush();
    hold = false;
    finished(numbers[0], -1);
    assert(failures == 1);
    broken = false;
    finished(kotux_disk_flush(), -1);
    assert(kotux_disk_flushed(numbers[0]) == -1 && failures == 1);
    // The same if a save was the one that learned of it.
    flushes.lost = false;
    finished(kotux_disk_flush(), 1);
    broken = true;
    assert(sync_disk() && errno == EIO && failures == 2);
    broken = false;
    assert(!sync_disk());
    finished(kotux_disk_flush(), -1);
    flushes.lost = false;
    // On a full disk nothing is lost yet, so a save can try again. Linux doesn't.
    full = true;
    assert(sync_disk() && errno == ENOSPC && failures == 2 && !flushes.lost);
    full = false;
    finished(kotux_disk_flush(), 1);
    full = true;
    finished(kotux_disk_flush(), -1);
    full = false;
    finished(kotux_disk_flush(), -1);
    assert(failures == 3);
    flushes.lost = false;
    // A signal is no error.
    interrupted = true;
    assert(!sync_disk() && !interrupted && failures == 3);
    // Whoever flushes for a save waits for the flush of a guest and the other way round.
    hold = true;
    numbers[0] = kotux_disk_flush();
    while (!under_way) usleep(100);
    returned = false;
    assert(!pthread_create(&thread, NULL, wait_for, (void *)save));
    usleep(20000);
    assert(!returned);
    hold = false;
    pthread_join(thread, NULL);
    finished(numbers[0], 1);

    // A cut waits for the flush under way, which may have the only report of an error.
    // It must not wait for the next one: the thread can't begin that in the pause.
    hold = pause_goes_on = true;
    returned = false;
    numbers[0] = kotux_disk_flush();
    while (!under_way) usleep(100);
    numbers[1] = kotux_disk_flush();
    assert(numbers[1] == numbers[0] + 1 && !pthread_create(&thread, NULL, wait_for, (void *)cut));
    usleep(20000);
    assert(!returned);
    hold = false;
    pthread_join(thread, NULL);
    assert(kotux_disk_flushed(numbers[0]) == 1 && !kotux_disk_flushed(numbers[1]));
    pause_goes_on = false;
    finished(numbers[1], 1);

    // At the end of a guest nothing may be left, not even a thread that wakes Linux.
    machine_finish_disk();
    pause_goes_on = true;
    returned = false;
    finished(kotux_disk_flush(), 1);
    assert(!pthread_create(&thread, NULL, wait_for, (void *)end));
    usleep(20000);
    assert(!returned && wakers == 1);
    pause_goes_on = false;
    pthread_join(thread, NULL);
    assert(!wakers);

    // All CPUs at once. What a CPU wrote before a flush is stored when that is over, and
    // some of them share a flush. Do that with storage that is often, seldom and never
    // slow.
    for (int i = 0; i < 3; i++) {
        slow_every = (int[]){8, 64, INT_MAX}[i];
        calls = 0;
        all_cpus();
        assert(slow_every == INT_MAX || calls < CPUS * ROUNDS);
    }
}

// Nobody waits for the hints, however long they take, but the end of a guest.
static void hint_tests(void) {
    pthread_t thread;
    kotux_disk_fd = open("hints", O_RDWR | O_CREAT | O_EXCL, 0600);
    assert(kotux_disk_fd >= 0 && !ftruncate(kotux_disk_fd, 1 << 20));
    crowded = true;
    kotux_disk_read_ahead(4096);
    assert(!wakers && !ahead.started);
    crowded = false;
    hold_hints = true;
    kotux_disk_read_ahead(4096);
    while (hints < 1) usleep(100);
    assert(hint == 4096 && wakers == 1);
    for (int i = 2; i < 10; i++) kotux_disk_read_ahead(i * 4096);
    returned = false;
    assert(wakers == 2 && !pthread_create(&thread, NULL, wait_for, (void *)end));
    usleep(20000);
    assert(!returned && hints == 1);
    hold_hints = false;
    pthread_join(thread, NULL);
    assert(hints == 2 && hint == 9 * 4096 && !wakers);
    assert(!close(kotux_disk_fd) && !unlink("hints"));
    kotux_disk_fd = -1;
}

// Whoever holds this for writing has stopped the vCPUs.
static pthread_rwlock_t vcpus = PTHREAD_RWLOCK_INITIALIZER;

// Requests of a guest. Each block says who wrote it and when.
enum { BLOCK = 4096, SPOTS = 256 };
struct block { uint64_t who, version, rest[BLOCK / 8 - 2]; };
static struct block sent[PLACES], back;
static _Thread_local bool handed; // Did another thread make the last request?
static int request(bool write, void *data, size_t size, off_t offset) {
    const int place = kotux_disk_take(), own = own_requests;
    assert(place >= 0 && kotux_disk_add(place, data, size));
    kotux_disk_start(place, write, offset);
    handed = own_requests == own;
    return place;
}
static int store(int i, uint64_t version) {
    for (int k = 0; k < BLOCK / 8; k++) ((uint64_t *)&sent[i])[k] = version;
    sent[i].who = i;
    return request(true, &sent[i], BLOCK, (off_t)i * BLOCK);
}
static bool stored_block(int i, uint64_t version) {
    assert(pread(kotux_disk_fd, &back, BLOCK, (off_t)i * BLOCK) == BLOCK);
    return back.who == (uint64_t)i && back.version == version && back.rest[BLOCK / 8 - 3] == version;
}
static int result(int place) {
    int state;
    while (!(state = kotux_disk_result(place))) usleep(100);
    kotux_disk_give_back(place);
    return state;
}
static void cut_requests(void) { finish_requests(); returned = true; }
static void store_here(void) { assert(result(store(1, 4)) == 1 && !handed); }
// Storage was not slow, and no thread makes a request any more.
static void quiet(void) {
    machine_finish_disk();
    requests.slow = 0;
}

static uint64_t versions[CPUS][SPOTS];
static atomic_int dropped, by_host, by_cpu, writers;
static void *use_blocks(void *cpu) {
    const intptr_t who = (intptr_t)cpu;
    struct block block = {.who = who};
    for (int n = 1; n <= 4000; n++) {
        const int spot = arc4random_uniform(SPOTS);
        block.version = block.rest[BLOCK / 8 - 3] = n;
        for (int state = 2; state == 2;) {
            // A vCPU makes a decision and acts on it without a cut in between.
            assert(!pthread_rwlock_rdlock(&vcpus));
            const int place = request(true, &block, BLOCK, (who * SPOTS + spot) * (off_t)BLOCK);
            assert(!pthread_rwlock_unlock(&vcpus));
            if (handed) by_host++;
            else by_cpu++;
            state = result(place);
            if (state == 2) dropped++;
            assert(state > 0);
        }
        versions[who][spot] = n;
        // Read any of the own blocks. It has to be the last version.
        const int other = arc4random_uniform(SPOTS);
        for (int state = 2; state == 2;) {
            struct block read = {0};
            assert(!pthread_rwlock_rdlock(&vcpus));
            const int place = request(false, &read, BLOCK, (who * SPOTS + other) * (off_t)BLOCK);
            assert(!pthread_rwlock_unlock(&vcpus));
            state = result(place);
            assert(state > 0 && (state == 2 || read.version == versions[who][other]));
        }
    }
    writers--;
    return NULL;
}

static void request_tests(void) {
    pthread_t thread, threads[CPUS];
    int place, places[PLACES];
    kotux_disk_fd = open("requests", O_RDWR | O_CREAT | O_EXCL, 0600);
    assert(kotux_disk_fd >= 0 && !ftruncate(kotux_disk_fd, (off_t)CPUS * SPOTS * BLOCK));
    quiet();
    failures = 0;

    // The caller makes the request while storage is quiet, and without another thread.
    marked = 0;
    assert(result(store(0, 1)) == 1 && !handed && stored_block(0, 1) && marked == BLOCK);
    crowded = saving = true;
    assert(result(store(0, 2)) == 1 && !handed && stored_block(0, 2) && !requests.threads && !wakers);
    broken_requests = true;
    assert(result(store(0, 1)) == -1 && failures == 1 && stored_block(0, 2));
    broken_requests = crowded = saving = false;
    failures = 0;

    // Pieces of memory in any order, some of them next to each other, are one request.
    static struct block scattered[4 * PIECES];
    place = kotux_disk_take();
    for (int i = 0; i < 8; i++) {
        const int from = (int[]){5, 6, 7, 2, 9, 0, 1, 4}[i];
        scattered[from].version = 100 + i;
        assert(kotux_disk_add(place, &scattered[from], BLOCK));
    }
    assert(requests.list[place].pieces == 5);
    int before = made;
    kotux_disk_start(place, true, 16 * BLOCK);
    assert(result(place) == 1 && made == before + 1);
    for (int i = 0; i < 8; i++) {
        assert(pread(kotux_disk_fd, &back, BLOCK, (16 + i) * BLOCK) == BLOCK && back.version == 100 + (uint64_t)i);
    }
    // They can begin and end anywhere.
    place = kotux_disk_take();
    char *bytes = (char *)scattered;
    announced = 0;
    assert(kotux_disk_add(place, bytes + 1, 100) && kotux_disk_add(place, bytes + 5000, 3996));
    assert(kotux_disk_add(place, bytes + 20001, 4096));
    kotux_disk_start(place, false, 17 * BLOCK);
    assert(result(place) == 1 && announced == 2 * BLOCK);
    char expected[2 * BLOCK];
    assert(pread(kotux_disk_fd, expected, sizeof expected, 17 * BLOCK) == sizeof expected);
    assert(!memcmp(expected, bytes + 1, 100) && !memcmp(expected + 100, bytes + 5000, 3996));
    assert(!memcmp(expected + BLOCK, bytes + 20001, 4096));
    // There is a limit to them, but not for one that follows the last.
    place = kotux_disk_take();
    for (int i = 0; i < PIECES; i++) assert(kotux_disk_add(place, &scattered[2 * i], BLOCK));
    assert(!kotux_disk_add(place, &scattered[2 * PIECES], BLOCK));
    assert(kotux_disk_add(place, &scattered[2 * PIECES - 1], BLOCK));
    kotux_disk_start(place, true, 0);
    assert(result(place) == 1);
    quiet();

    // During a save the host does it, and the next save knows of it.
    marked = 0;
    saving = true;
    place = store(0, 1);
    assert(handed && result(place) == 1 && stored_block(0, 1) && marked == BLOCK);
    saving = false;
    quiet();
    assert(result(store(0, 2)) == 1 && !handed && stored_block(0, 2));

    // The task is woken.
    saving = true;
    before = wakes;
    place = store(0, 3);
    assert(handed && result(place) == 1);
    machine_finish_disk();
    assert(wakes == before + 1);
    saving = false;

    // Also for a while after a slow request, and always for a large one
    requests.slow = RAW_NOW();
    place = store(0, 1);
    assert(handed && result(place) == 1 && stored_block(0, 1));
    quiet();
    static char large[128 << 10], more[128 << 10];
    place = request(false, large, sizeof large, 0);
    assert(handed && result(place) == 1 && ((struct block *)large)->version == 1);

    // While storage holds up one, a small one could wait behind it. If it does not, the small
    // one stays where it is.
    before = made;
    hold_requests = true;
    place = request(true, more, sizeof more, SPOTS * BLOCK);
    while (made == before) usleep(100);
    usleep(2000);
    requests.slow = 0;
    int small = store(0, 2);
    assert(handed && !kotux_disk_result(small));
    hold_requests = false;
    assert(result(place) == 1 && result(small) == 1);
    quiet();
    atomic_store(&requests.since[0], RAW_NOW() + SECOND);
    assert(result(store(0, 3)) == 1 && !handed);
    atomic_store(&requests.since[0], 0);

    // A flush that is over in a moment holds up no request. A write waits for it.
    slow_every = INT_MAX;
    for (int i = 0; i < 200; i++) {
        const uint64_t flush = kotux_disk_flush();
        requests.slow = 0;
        assert(result(store(0, i)) == 1 && stored_block(0, i));
        finished(flush, 1);
    }
    // If storage stalls in it, threads make the requests, and no CPU gets stuck.
    quiet();
    hold = true;
    const uint64_t flush = kotux_disk_flush();
    while (!under_way) usleep(100);
    requests.slow = 0;
    place = store(0, 2);
    assert(handed && result(place) == 1 && stored_block(0, 2));
    requests.slow = 0;
    place = request(false, &back, BLOCK, 0);
    assert(handed && result(place) == 1);
    // The same if the thread lost its core right before it could note the time
    flushes.since = 0;
    requests.slow = 0;
    place = store(0, 6);
    assert(handed && result(place) == 1 && stored_block(0, 6));
    hold = false;
    finished(flush, 1);
    quiet();
    assert(result(store(0, 3)) == 1 && !handed);

    // A small request hangs on its CPU. No other CPU may get stuck as well.
    hold_requests = true;
    const int calls_before = made;
    assert(!pthread_create(&thread, NULL, wait_for, (void *)store_here));
    while (made == calls_before) usleep(100);
    usleep(3000);
    assert(!requests.begun);
    finished(kotux_disk_flush(), 1);
    place = store(2, 5);
    assert(handed && !kotux_disk_result(place));
    hold_requests = false;
    assert(result(place) == 1 && stored_block(2, 5));
    pthread_join(thread, NULL);
    for (int i = 0; i < CALLS; i++) assert(!calls_here[i]);
    quiet();

    // Storage holds them up: the caller comes back soon, a few go on at the same time, and
    // there is an end to the places.
    quiet();
    saving = hold_requests = true;
    made = 0;
    for (int i = 0; i < PLACES; i++) {
        const uint64_t start = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
        places[i] = store(i, 5);
        assert(handed && !kotux_disk_result(places[i]));
        assert(clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - start < 5 * SECOND);
    }
    assert(kotux_disk_take() == -1);
    while (made < HANDS) usleep(100);
    usleep(20000);
    assert(made == HANDS && requests.threads == HANDS);

    // A cut waits for those that have begun. The others are never made, and the guest learns it.
    returned = false;
    assert(!pthread_create(&thread, NULL, wait_for, (void *)cut_requests));
    while (kotux_disk_result(places[PLACES - 1]) != 2) usleep(100);
    usleep(20000);
    assert(!returned);
    hold_requests = false;
    pthread_join(thread, NULL);
    cutting = true;
    usleep(20000);
    assert(made == HANDS);
    cutting = false;
    int count = 0;
    for (int i = 0; i < PLACES; i++) {
        const int state = result(places[i]);
        assert(state == 1 || state == 2);
        assert(stored_block(i, 5) == (state == 1));
        count += state == 1;
    }
    assert(count == HANDS);
    machine_finish_disk();

    // No thread can go on before the end of the pause, because all of them wake a task.
    // A cut must not wait for what they would do next.
    pause_goes_on = true;
    for (int i = 0; i < HANDS + 2; i++) places[i] = store(i, 6);
    while (made < 2 * HANDS) usleep(100);
    finish_requests();
    cutting = true;
    for (int i = 0; i < HANDS + 2; i++) assert(kotux_disk_result(places[i]) == (i < HANDS ? 1 : 2));
    cutting = false;
    pause_goes_on = false;
    for (int i = 0; i < HANDS + 2; i++) kotux_disk_give_back(places[i]);
    machine_finish_disk();

    // Storage that fails, or takes only a part
    assert(!failures);
    broken_requests = true;
    place = store(0, 7);
    assert(handed && result(place) == -1 && failures == 1);
    broken_requests = false;
    short_requests = true;
    marked = 0;
    assert(result(store(0, 7)) == -1 && failures == 2 && marked == BLOCK / 2);
    announced = 0;
    assert(result(request(false, &back, BLOCK, 3 * BLOCK)) == -1 && failures == 3 && announced == BLOCK);
    short_requests = false;
    assert(result(store(0, 7)) == 1 && failures == 3 && stored_block(0, 7));

    // Once data was lost, nothing is written any more, but the guest can still read.
    flushes.lost = true;
    assert(result(store(0, 8)) == -1 && stored_block(0, 7));
    assert(result(request(false, &back, BLOCK, 0)) == 1 && back.version == 7);
    flushes.lost = false;

    // At the end of a guest everything is made, and no result keeps its place.
    hold_requests = true;
    for (int i = 0; i < PLACES; i++) places[i] = store(i, 8);
    returned = false;
    assert(!pthread_create(&thread, NULL, wait_for, (void *)end));
    usleep(20000);
    assert(!returned);
    hold_requests = false;
    pthread_join(thread, NULL);
    for (int i = 0; i < PLACES; i++) assert(stored_block(i, 8) && requests.list[i].state == FREE);
    assert(!wakers && requests.first == requests.last && !requests.begun);

    // All CPUs write and read while saves come and go, and storage is slow now and then. No
    // request is lost, and none is made in a cut.
    assert(!ftruncate(kotux_disk_fd, 0) && !ftruncate(kotux_disk_fd, (off_t)CPUS * SPOTS * BLOCK));
    sometimes_slow = true;
    writers = CPUS;
    for (intptr_t i = 0; i < CPUS; i++) assert(!pthread_create(&threads[i], NULL, use_blocks, (void *)i));
    for (int i = 0; writers; i++) {
        assert(!pthread_rwlock_wrlock(&vcpus)); // stop them
        finish_requests();
        cutting = true;
        usleep(i % 30);
        cutting = false;
        assert(!pthread_rwlock_unlock(&vcpus));
        saving = i % 4;
        usleep(i % 100);
    }
    for (int i = 0; i < CPUS; i++) pthread_join(threads[i], NULL);
    saving = sometimes_slow = false;
    machine_finish_disk();
    printf("%d writes made by the host, %d by a CPU, %d dropped in a cut and made again\n", by_host, by_cpu, dropped);
    assert(by_host >= 1000);
    for (int i = 0; i < CPUS; i++) for (int k = 0; k < SPOTS; k++) {
        assert(pread(kotux_disk_fd, &back, BLOCK, (i * SPOTS + k) * (off_t)BLOCK) == BLOCK);
        assert(back.version == versions[i][k] && back.rest[BLOCK / 8 - 3] == versions[i][k]);
        assert(!versions[i][k] || back.who == (uint64_t)i);
    }
    assert(failures == 3 && !close(kotux_disk_fd) && !unlink("requests"));
}

enum { PART = 4096, EXTENTS = 20000 };
static char data[PART];
static void piece(int i, bool write) {
    if (write) data[0] = i;
    assert((write ? pwrite : (ssize_t (*)(int, const void *, size_t, off_t))pread)
           (kotux_disk_fd, data, PART, 2LL * i * PART) == PART && data[0] == (char)i);
}
static bool same(void) { return !system("cmp -s disk clone"); }

// A vCPU that writes. A cut stops it only between two writes.
static atomic_bool stop;
static atomic_int guest_rounds;
static void *write_often(void *unused) {
    while (!stop) {
        assert(!pthread_rwlock_rdlock(&vcpus));
        for (int i = 0; i < 100; i++) {
            if (!kotux_disk_ready(true)) continue;
            guest_writes++;
            for (int k = 0; k < 20; k++) assert(!disk_state);
            guest_writes--;
            guest_rounds++;
        }
        assert(!pthread_rwlock_unlock(&vcpus));
        usleep(1);
    }
    return unused;
}

static void *copy_clone(void *clone) {
    unshare_clone(clone);
    return NULL;
}

// Every piece of the disk image is on its own, so its block map is long.
static void map_tests(void) {
    kotux_disk_fd = open("disk", O_RDWR | O_CREAT | O_EXCL, 0600);
    assert(kotux_disk_fd >= 0 && !ftruncate(kotux_disk_fd, 2LL * EXTENTS * PART));
    for (int i = 0; i < EXTENTS; i++) piece(i, true);
    assert(!fsync(kotux_disk_fd));

    // After an ordinary save the guest can read while the map is copied, but not write.
    // Then the live disk has a map to itself, and a write starts at once. On a busy Mac
    // this thread may have to wait for a core, so try it more than once.
    double share = 1;
    for (int round = 0; round < 5 || (round < 50 && share >= .5); round++) {
        pthread_t thread;
        assert(!clonefile("disk", "clone", 0));
        disk_state |= READ_ONLY;
        assert(kotux_disk_ready(false) && !kotux_disk_ready(true));
        const uint64_t start = RAW_NOW();
        assert(!pthread_create(&thread, NULL, copy_clone, "clone"));
        uint64_t longest = 0;
        for (int i = 0; !kotux_disk_ready(true); i = (i + 7) % EXTENTS) {
            const uint64_t before = RAW_NOW();
            piece(i, false);
            if (RAW_NOW() - before > longest) longest = RAW_NOW() - before;
        }
        const uint64_t copy = RAW_NOW() - start;
        pthread_join(thread, NULL);
        const uint64_t before = RAW_NOW();
        piece(round, true);
        if (RAW_NOW() - before > longest) longest = RAW_NOW() - before;
        assert(same() && !disk_state && !unlink("clone"));
        if ((double)longest / copy < share) share = (double)longest / copy;
    }
    assert(share < .5);

    // After a suspend nothing happens before the first write. That one waits, and so
    // does everything else. The clone is published and stays as it is.
    struct stat old, new;
    assert(!clonefile("disk", "clone", 0) && !stat("clone", &old));
    disk_state |= SHARED;
    assert(kotux_disk_ready(false) && disk_state == SHARED);
    const int before = wakes;
    assert(!kotux_disk_ready(true) && !(disk_state & SHARED));
    while (!kotux_disk_ready(true)) {}
    while (wakes == before) usleep(100);
    piece(1, true);
    assert(kotux_disk_ready(false) && same() && !stat("clone", &new));
    assert(old.st_mtimespec.tv_sec == new.st_mtimespec.tv_sec && old.st_mtimespec.tv_nsec == new.st_mtimespec.tv_nsec);

    // Before that copy a flush of RAM may have to finish. Until then only writes wait.
    ram_flush = true;
    disk_state = SHARED;
    assert(!kotux_disk_ready(true) && kotux_disk_ready(false));
    returned = false;
    pthread_t thread;
    assert(!pthread_create(&thread, NULL, wait_for, (void *)unshared));
    usleep(20000);
    assert(kotux_disk_ready(false) && !kotux_disk_ready(true) && !returned && wakers == 1);
    ram_flush = false;
    pthread_join(thread, NULL);
    assert(kotux_disk_ready(true));
    machine_finish_disk();

    // A copy for the live disk waits for one that is under way.
    disk_state = SHARED | READ_ONLY;
    assert(!kotux_disk_ready(true) && disk_state == (SHARED | READ_ONLY) && kotux_disk_ready(false));
    unshare_clone("clone");
    assert(disk_state == SHARED && !kotux_disk_ready(true));
    machine_finish_disk();
    assert(!disk_state);

    // Without a thread the guest writes at once, and the copy holds up its vCPU.
    crowded = true;
    disk_state = SHARED;
    assert(kotux_disk_ready(true) && !disk_state && !wakers);
    crowded = false;

    // Without its clone nothing is lost: the guest's next write starts a copy then.
    disk_state = READ_ONLY;
    unshare_clone("missing");
    assert(disk_state == SHARED && kotux_disk_ready(false) && !kotux_disk_ready(true));
    machine_finish_disk();
    assert(!disk_state && kotux_disk_ready(true));

    // All CPUs write while saves of every kind come and go.
    pthread_t threads[CPUS];
    for (int i = 0; i < CPUS; i++) assert(!pthread_create(&threads[i], NULL, write_often, NULL));
    for (int i = 0; i < 3000; i++) {
        assert(!pthread_rwlock_wrlock(&vcpus)); // stop them
        finish_unsharing();
        assert(!(disk_state & (READ_ONLY | CLOSED)) && !guest_writes);
        if (i % 3) disk_state |= i % 3 == 1 ? READ_ONLY : READ_ONLY | SHARED;
        else disk_state |= SHARED;
        assert(!pthread_rwlock_unlock(&vcpus));
        if (i % 3) unshare_clone(i % 2 ? "clone" : "missing");
        usleep(i % 50);
    }
    stop = true;
    for (int i = 0; i < CPUS; i++) pthread_join(threads[i], NULL);
    machine_finish_disk();
    assert(guest_rounds > 3000 && !wakers);
    assert(!close(kotux_disk_fd) && !unlink("disk") && !unlink("clone"));
}

int main(int argc, char **argv) {
    assert(argc == 2 && !chdir(argv[1]));
    alarm(300); // Some mistakes would let it wait forever.
    flush_tests();
    hint_tests();
    request_tests();
    map_tests();
    puts("PASS flushes and requests of the disk image, and access to it after a save and a suspend");
}
