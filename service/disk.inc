// SPDX-License-Identifier: GPL-2.0-only
// Included by checkpoint.c and tests/disk.c. A vCPU that waits for storage holds up
// every program with a timer or other work on it. Reads and most writes of the live
// disk image are over in microseconds. For anything that can take longer the guest's
// task sleeps in Linux, and a host thread waits.

extern void kotux_disk_wake(void); // Linux looks again whether it can go on
static atomic_int wakers;          // threads that may still call it

// A file and its clone share one block map, and APFS copies it before the next write
// to either of them. For a large or fragmented disk that takes tens to hundreds of
// milliseconds, and nobody can read or write that file in the meantime. Guest tasks
// that need it sleep until then.
enum {
    SHARED = 1,    // The live disk has no map of its own. The next write starts a copy.
    READ_ONLY = 2, // APFS copies the map for the clone, or will soon do so for the live disk.
    CLOSED = 4,    // APFS copies the map for the live disk.
};
static atomic_uint disk_state;

// Give the file a map of its own, by writing the first sector with its own contents.
static bool copy_map(int fd) {
    char sector[512];
    return pread(fd, sector, sizeof sector, 0) == sizeof sector &&
        pwrite(fd, sector, sizeof sector, 0) == sizeof sector;
}

// After an ordinary save the clone gets the copy, so that the guest can read its disk
// all the time. Its writes wait, or one of them would start a copy for the live disk.
static void unshare_clone(const char *clone) {
    int fd = open(clone, O_RDWR | O_NOFOLLOW);
    if (fd < 0 || !copy_map(fd)) disk_state |= SHARED;
    if (fd >= 0) close(fd);
    disk_state &= ~READ_ONLY;
    kotux_disk_wake();
}

// The clone of a suspend is published by the time the guest goes on, and then nothing
// may write to it. A restore starts with a clone too. So the first write of the guest
// starts a copy for the live disk. The guest can still read until that begins.
static void *unshare_live(void *unused) {
    (void)unused;
    finish_ram_flush();
    disk_state = CLOSED;
    usleep(1000); // Reads that a vCPU has begun are over by then. A thread may wait.
    (void)copy_map(kotux_disk_fd);
    disk_state = 0;
    kotux_disk_wake();
    wakers--;
    return NULL;
}

// Can the guest read or write now, without a wait in the host? A write may only begin
// while the state is zero. After that only a cut can change it, with all vCPUs
// stopped. So no write is under way when a copy for the live disk begins.
bool kotux_disk_ready(bool write) {
    unsigned state = disk_state;
    if (!write) return !(state & CLOSED);
    if (state == SHARED && atomic_compare_exchange_strong(&disk_state, &state, READ_ONLY)) {
        pthread_t thread;
        wakers++;
        if (pthread_create(&thread, NULL, unshare_live, NULL)) {
            wakers--;
            disk_state = state = 0; // Then the write itself has to wait for the copy.
        } else pthread_detach(thread);
    }
    return !state;
}

// Before a cut uses the live disk
static void finish_unsharing(void) {
    while (disk_state & (READ_ONLY | CLOSED)) usleep(1000);
}

// Flushes of the disk. They have numbers, only one is under way at a time, and each
// covers all requests that came before it began.
static struct {
    pthread_mutex_t lock;
    pthread_cond_t request;
    bool started, here; // on a thread, on a vCPU
    uint64_t wanted, begun;
    atomic_uint_fast64_t done, failed;
    atomic_uint_fast64_t written; // bytes since the last one began
    atomic_uint quick;            // how many of the last ones took less than a moment
    atomic_bool slow;             // One is under way that may take longer.
} flushes = {.lock = PTHREAD_MUTEX_INITIALIZER, .request = PTHREAD_COND_INITIALIZER};

// A vCPU can wait that long without holding up others noticeably. Much is over sooner than
// a task in Linux can fall asleep and wake up again. Doze, as in Channel.h, until the
// number is large enough.
#define MOMENT (SECOND / 4000)
static void doze(atomic_uint_fast64_t *number, uint64_t enough) {
    const uint64_t limit = RAW_NOW() + MOMENT;
    for (uint64_t value, seen; (value = *number) < enough && RAW_NOW() < limit;)
        __asm__ volatile("ldaxr %0, [%1]\n\tcmp %0, %2\n\tb.ne 1f\n\twfe\n1:"
                         : "=&r"(seen) : "r"(number), "r"(value) : "cc", "memory");
}

static void count_written(size_t size) { flushes.written += size; }

// Will a flush be over in a moment? Then the thread would bring nothing, and on a
// busy device it can take far longer to get a core than to flush.
static bool will_be_quick(void) {
    return flushes.quick >= 8 && flushes.written < 128 << 10 && !storage_busy();
}

static void flush_once(uint64_t number) {
    const uint64_t start = RAW_NOW();
    flushes.slow = !will_be_quick();
    flushes.written = 0;
    if (fsync(kotux_disk_fd)) {
        // Darwin may report an error only once. Never save after it.
        machine_disk_failed();
        flushes.failed = number;
    }
    flushes.quick = RAW_NOW() - start < MOMENT ? flushes.quick + 1 : 0;
    flushes.slow = false;
    flushes.done = number;
}

static void *flush_disk(void *unused) {
    (void)unused;
    for (;;) {
        pthread_mutex_lock(&flushes.lock);
        while (flushes.wanted == flushes.begun || flushes.here) pthread_cond_wait(&flushes.request, &flushes.lock);
        const uint64_t number = ++flushes.begun;
        wakers++;
        pthread_mutex_unlock(&flushes.lock);
        flush_once(number);
        kotux_disk_wake();
        wakers--;
    }
    return NULL;
}

// Flush everything written so far, and return the number of that flush.
uint64_t kotux_disk_flush(void) {
    pthread_mutex_lock(&flushes.lock);
    if (!flushes.started) {
        pthread_t thread;
        flushes.started = !pthread_create(&thread, NULL, flush_disk, NULL);
        if (flushes.started) pthread_detach(thread);
    }
    const bool idle = !flushes.here && flushes.wanted == flushes.begun && flushes.done == flushes.begun;
    // One that has begun can miss the last writes.
    const uint64_t number = flushes.wanted = flushes.begun + 1;
    if (!flushes.started) {
        flush_once(flushes.begun = number); // one after the other
        pthread_mutex_unlock(&flushes.lock);
    } else if (idle && will_be_quick()) {
        flushes.here = true;
        flushes.begun = number;
        pthread_mutex_unlock(&flushes.lock);
        flush_once(number);
        pthread_mutex_lock(&flushes.lock);
        flushes.here = false;
        if (flushes.wanted != flushes.begun) pthread_cond_signal(&flushes.request);
        pthread_mutex_unlock(&flushes.lock);
    } else {
        pthread_cond_signal(&flushes.request);
        pthread_mutex_unlock(&flushes.lock);
        doze(&flushes.done, number);
    }
    return number;
}

// 1 if the flush is over, 0 if not. -1 if it or a later one has failed: whoever asks
// that late can't tell which one lost data.
int kotux_disk_flushed(uint64_t number) {
    if (flushes.done < number) return 0;
    return flushes.failed < number ? 1 : -1;
}

// If a flush of the guest is under way in a cut, only that one may learn of an error.
// Wait for it, but not for the next one: before that begins, its thread may have to
// wake a task, which takes until the end of the pause.
static void finish_flush(void) {
    pthread_mutex_lock(&flushes.lock);
    const uint64_t number = flushes.begun;
    pthread_mutex_unlock(&flushes.lock);
    while (flushes.done < number) usleep(100);
}

// The OS can hold up a write for 100 ms and more, even one that only goes into its cache: while
// something is being flushed, or when a lot of data is on its way to storage. A read from
// storage takes several times as long then. A host thread makes these requests, and the guest's
// task sleeps. A request has a place in this list until the guest has seen its result.
enum { PLACES = 64, HANDS = 4, PIECES = 256 };
enum { FREE, TAKEN, WANTED, BEGUN, DONE, FAILED, DROPPED }; // the last three are results
struct request {
    atomic_uint_fast64_t state;
    bool write;
    int pieces; // of memory. On the disk they follow each other.
    size_t size;
    off_t offset;
    struct iovec memory[PIECES];
};
static struct {
    pthread_mutex_t lock;
    pthread_cond_t request;
    int threads, idle;
    bool alert;                      // One of them looks for the next request without a signal.
    uint64_t first;                  // the first and the end of those not begun, in the order
    atomic_uint_fast64_t last;       // they came
    int order[PLACES];
    atomic_int begun;                // and not over
    atomic_uint_fast64_t since[HANDS]; // when each thread began the one that it makes, or 0
    atomic_uint_fast64_t slow;       // when one last took more than a millisecond
    struct request list[PLACES];
} requests = {.lock = PTHREAD_MUTEX_INITIALIZER, .request = PTHREAD_COND_INITIALIZER};

static bool make_request(const struct request *r) {
    const uint64_t start = RAW_NOW();
    ssize_t n;
    if (r->write) {
        n = pwritev(kotux_disk_fd, r->memory, r->pieces, r->offset);
        if (n > 0) machine_disk_write(r->offset, n);
    } else {
        for (int i = 0; i < r->pieces; i++) machine_ram_output(r->memory[i].iov_base, r->memory[i].iov_len);
        n = preadv(kotux_disk_fd, r->memory, r->pieces, r->offset);
    }
    const uint64_t end = RAW_NOW();
    if (end - start > SECOND / 1000) requests.slow = end;
    if (n == (ssize_t)r->size) return true;
    // Before a cut can go on, so that no save contains a failed request.
    machine_disk_failed();
    return false;
}

static void *serve_disk(void *hand) {
    atomic_uint_fast64_t *since = hand;
    bool busy = false; // The next request often comes right after the last one.
    pthread_mutex_lock(&requests.lock);
    for (;;) {
        while (requests.first == requests.last) {
            if (busy && !requests.alert) {
                const uint64_t next = requests.last + 1;
                requests.alert = true;
                pthread_mutex_unlock(&requests.lock);
                doze(&requests.last, next);
                pthread_mutex_lock(&requests.lock);
                requests.alert = busy = false;
            } else {
                requests.idle++;
                pthread_cond_wait(&requests.request, &requests.lock);
                requests.idle--;
            }
        }
        struct request *r = &requests.list[requests.order[requests.first++ % PLACES]];
        r->state = BEGUN;
        requests.begun++;
        pthread_mutex_unlock(&requests.lock);
        *since = RAW_NOW();
        const bool ok = make_request(r);
        *since = 0;
        r->state = ok ? DONE : FAILED;
        requests.begun--;
        kotux_disk_wake();
        wakers--;
        busy = true;
        pthread_mutex_lock(&requests.lock);
    }
    return NULL;
}

// Could this request hold up its vCPU? A large one can at any time, and for that one a thread
// costs little. A small one is over in microseconds unless storage is busy, or was slow within
// the last tenth of a second, or holds up one of the threads right now.
static bool may_wait(size_t size) {
    if (size >= 128 << 10 || storage_busy() || flushes.slow) return true;
    const uint64_t now = RAW_NOW();
    if (now < requests.slow + SECOND / 10) return true;
    for (int i = 0; i < HANDS; i++) {
        const uint64_t since = requests.since[i];
        if (since && now > since + SECOND / 1000) return true;
    }
    return false;
}

static bool hand_over(int place) {
    pthread_mutex_lock(&requests.lock);
    const int waiting = requests.last - requests.first;
    if (waiting >= requests.idle + requests.alert && requests.threads < HANDS) {
        pthread_t thread;
        if (!pthread_create(&thread, NULL, serve_disk, &requests.since[requests.threads])) {
            requests.threads++;
            pthread_detach(thread);
        }
    }
    const bool ok = requests.threads;
    if (ok) {
        requests.list[place].state = WANTED;
        requests.order[requests.last % PLACES] = place;
        requests.last++;
        wakers++;
        if (waiting || !requests.alert) pthread_cond_signal(&requests.request);
    }
    pthread_mutex_unlock(&requests.lock);
    return ok;
}

// The guest takes a place, adds the pieces of memory and starts the request, all without a
// sleep. Then it waits for the result and gives the place back. -1 if all places are taken.
int kotux_disk_take(void) {
    for (int i = 0; i < PLACES; i++) {
        uint64_t state = FREE;
        if (requests.list[i].state != FREE || !atomic_compare_exchange_strong(&requests.list[i].state, &state, TAKEN)) continue;
        requests.list[i].pieces = 0;
        requests.list[i].size = 0;
        return i;
    }
    return -1;
}
// False if there are too many pieces. The rest is up to another request.
bool kotux_disk_add(int place, void *data, size_t size) {
    struct request *r = &requests.list[place];
    struct iovec *last = r->pieces ? &r->memory[r->pieces - 1] : NULL;
    if (last && (char *)last->iov_base + last->iov_len == data) last->iov_len += size;
    else if (r->pieces == PIECES) return false;
    else r->memory[r->pieces++] = (struct iovec){data, size};
    r->size += size;
    return true;
}
void kotux_disk_start(int place, bool write, off_t offset) {
    struct request *r = &requests.list[place];
    r->write = write;
    r->offset = offset;
    // Without a thread the caller makes the request.
    if (!may_wait(r->size) || !hand_over(place)) r->state = make_request(r) ? DONE : FAILED;
    else if (requests.begun < HANDS) doze(&r->state, DONE);
}

// 0 if the request is not over, 1 if it is, -1 if it failed. 2 if a cut came before it had
// begun: then the guest has to ask again, first whether it can use the disk at all.
int kotux_disk_result(int place) {
    switch (requests.list[place].state) {
    case DONE: return 1;
    case FAILED: return -1;
    case DROPPED: return 2;
    default: return 0;
    }
}
void kotux_disk_give_back(int place) { requests.list[place].state = FREE; }

// At the beginning of a cut, with all vCPUs stopped. Wait for the requests that have begun.
// The others would come too late: some threads can't go on before the end of the pause,
// because they wake a task, and after the cut a write may have to wait for a copy.
static void finish_requests(void) {
    pthread_mutex_lock(&requests.lock);
    for (; requests.first != requests.last; requests.first++) {
        requests.list[requests.order[requests.first % PLACES]].state = DROPPED;
        wakers--;
    }
    pthread_mutex_unlock(&requests.lock);
    while (requests.begun) usleep(100);
}

// When the vCPUs have stopped for good: no thread uses the disk or wakes Linux after this.
void machine_finish_disk(void) {
    while (disk_state & (READ_ONLY | CLOSED) || flushes.done != flushes.wanted || wakers) usleep(1000);
    for (int i = 0; i < PLACES; i++) requests.list[i].state = FREE; // Nobody asks for these results.
}
