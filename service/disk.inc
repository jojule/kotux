// SPDX-License-Identifier: GPL-2.0-only
// Included by checkpoint.c and tests/disk.c. A vCPU that waits for storage holds up
// every program with a timer or other work on it. Reads and most writes of the live
// disk image are over in microseconds. For anything that can take longer the guest's
// task sleeps in Linux, and a host thread waits.

extern void kotux_disk_wake(void); // Linux looks again whether it can go on
static atomic_int wakers;          // threads that may still call it, or use the disk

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
// covers all requests that came before it began. A thread makes them all: storage can
// stall for half a second even if the last thousand took microseconds.
static struct {
    pthread_mutex_t lock;
    pthread_cond_t request;
    bool started;
    atomic_uint_fast64_t wanted, begun, done;
    atomic_uint_fast64_t since; // when the one under way began, or 0
    pthread_mutex_t file;       // held during each fsync of the file, also for a save
    atomic_bool lost;           // Some data did not reach storage.
} flushes = {.lock = PTHREAD_MUTEX_INITIALIZER, .request = PTHREAD_COND_INITIALIZER, .file = PTHREAD_MUTEX_INITIALIZER};

// The threads that flush and make requests do little but wait for storage, and a guest task
// waits for them. So they come before the vCPUs. Otherwise they can wait up to a millisecond
// for a core. A thread without work sleeps at once.
// If it looked out for more, it would keep a core, and on a phone with two fast ones the vCPU
// that wants to go on would have to wait for it.
static bool start_thread(void *(*work)(void *), void *argument) {
    pthread_t thread;
    pthread_attr_t attributes;
    if (pthread_attr_init(&attributes)) return false;
    pthread_attr_set_qos_class_np(&attributes, QOS_CLASS_USER_INITIATED, 0);
    pthread_attr_setdetachstate(&attributes, PTHREAD_CREATE_DETACHED);
    const bool ok = !pthread_create(&thread, &attributes, work, argument);
    pthread_attr_destroy(&attributes);
    return ok;
}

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

// The small requests that vCPUs make themselves right now: when each began, or 0. If one takes
// more than a millisecond, storage has stalled. Then no other vCPU may begin one, or it gets
// stuck as well, and with two vCPUs that would be the whole guest. It can still happen if two
// begin within the same millisecond.
enum { CALLS = 32 }; // more than there are vCPUs
static atomic_uint_fast64_t calls_here[CALLS];

static int begin_here(int hint) {
    const uint64_t now = RAW_NOW();
    for (int i = hint % CALLS;; i = (i + 1) % CALLS) {
        uint64_t none = 0;
        if (!calls_here[i] && atomic_compare_exchange_strong(&calls_here[i], &none, now)) return i;
    }
}
static void end_here(int i) { calls_here[i] = 0; }

static bool any_since(const atomic_uint_fast64_t *calls, int n, uint64_t time) {
    const uint64_t now = RAW_NOW();
    for (int i = 0; i < n; i++) {
        const uint64_t since = calls[i];
        if (since && now > since + time) return true;
    }
    return false;
}

// Some data is not in storage, and nobody can tell whose. From now on no flush and no write
// succeeds, and no save is published.
static void lose_disk(void) {
    flushes.lost = true;
    machine_disk_failed();
}

// Every flush of the live disk goes through here. Darwin may report an error only once, to
// whoever flushes next. So it counts for everybody. Only one flush runs at a time, or the guest
// could learn of a success right before a save learns of the error. If storage is full, the
// data stays in memory, and a later flush stores it. Then a save can try again.
static int sync_disk(void) {
    int error;
    pthread_mutex_lock(&flushes.file);
    do error = fsync(kotux_disk_fd) ? errno : 0; while (error == EINTR);
    if (error && error != ENOSPC) lose_disk();
    pthread_mutex_unlock(&flushes.file);
    return error ? fail(error) : 0;
}

static void flush_once(uint64_t number) {
    flushes.since = RAW_NOW();
    // Linux doesn't try again, and may go on as if nothing had happened.
    if (sync_disk() && !flushes.lost) lose_disk();
    flushes.since = 0;
    flushes.done = number;
}

static void *flush_disk(void *unused) {
    (void)unused;
    for (;;) {
        pthread_mutex_lock(&flushes.lock);
        while (flushes.wanted == flushes.begun) pthread_cond_wait(&flushes.request, &flushes.lock);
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
    if (!flushes.started) flushes.started = start_thread(flush_disk, NULL);
    // One that has begun can miss the last writes.
    const uint64_t number = flushes.wanted = flushes.begun + 1;
    if (flushes.started) pthread_cond_signal(&flushes.request);
    else flush_once(flushes.begun = number); // one after the other
    pthread_mutex_unlock(&flushes.lock);
    doze(&flushes.done, number);
    return number;
}

// 1 if the flush is over, 0 if not. -1 if data was lost, in this flush or before.
int kotux_disk_flushed(uint64_t number) {
    if (flushes.done < number) return 0;
    return flushes.lost ? -1 : 1;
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
    uint64_t first, last;            // and the end of those not begun, in the order they came
    int order[PLACES];
    atomic_int begun;                // and not over
    atomic_uint_fast64_t since[HANDS]; // when each thread began the one that it makes, or 0
    atomic_uint_fast64_t slow;       // when one last took more than a millisecond
    struct request list[PLACES];
} requests = {.lock = PTHREAD_MUTEX_INITIALIZER, .request = PTHREAD_COND_INITIALIZER};

static bool make_request(const struct request *r) {
    const uint64_t start = RAW_NOW();
    ssize_t n;
    if (r->write && flushes.lost) return false;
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
    pthread_mutex_lock(&requests.lock);
    for (;;) {
        while (requests.first == requests.last) {
            requests.idle++;
            pthread_cond_wait(&requests.request, &requests.lock);
            requests.idle--;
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
        pthread_mutex_lock(&requests.lock);
    }
    return NULL;
}

// Could this request hold up its vCPU? A large one can at any time, and for that one a thread
// costs little. A small one is over in microseconds, but on a phone the thread can wait up to a
// millisecond for a core. So only hand it over during a save, or if storage was slow within the
// last tenth of a second, or holds up a thread or another vCPU right now.
static bool may_wait(size_t size) {
    if (size >= 128 << 10 || storage_busy() || any_since(&flushes.since, 1, MOMENT)) return true;
    return RAW_NOW() < requests.slow + SECOND / 10 ||
        any_since(requests.since, HANDS, SECOND / 1000) || any_since(calls_here, CALLS, SECOND / 1000);
}

static bool hand_over(int place) {
    pthread_mutex_lock(&requests.lock);
    const int waiting = requests.last - requests.first;
    if (waiting >= requests.idle && requests.threads < HANDS) {
        if (start_thread(serve_disk, &requests.since[requests.threads])) requests.threads++;
    }
    const bool ok = requests.threads;
    if (ok) {
        requests.list[place].state = WANTED;
        requests.order[requests.last % PLACES] = place;
        requests.last++;
        wakers++;
        pthread_cond_signal(&requests.request);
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
    // The OS holds up a write during a flush that stalls. So wait until the flush is over. That
    // costs nothing if the write has to be flushed as well, because this flush can miss it. If
    // it has taken long already, may_wait() knows that.
    bool stalls = false;
    if (write && r->size < 128 << 10 && !any_since(&flushes.since, 1, MOMENT)) {
        const uint64_t number = flushes.begun;
        doze(&flushes.done, number);
        stalls = flushes.done < number; // even if its thread has not noted yet when it began
    }
    // Without a thread the caller makes the request.
    if (!(stalls || may_wait(r->size)) || !hand_over(place)) {
        const int call = begin_here(place);
        const bool ok = make_request(r);
        end_here(call);
        r->state = ok ? DONE : FAILED;
    } else if (requests.begun < HANDS) doze(&r->state, DONE);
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

// What the guest will write next. If the OS has the pages around it in memory, it needn't read
// them from storage first. Nobody waits for this, but the call can wait for the file like any
// other. So it has a thread of its own, and only the last wish counts.
enum { AHEAD = 256 << 10 };
static struct {
    pthread_mutex_t lock;
    pthread_cond_t request;
    bool started;
    off_t offset; // or 0
} ahead = {.lock = PTHREAD_MUTEX_INITIALIZER, .request = PTHREAD_COND_INITIALIZER};

static void *read_ahead(void *unused) {
    (void)unused;
    pthread_mutex_lock(&ahead.lock);
    for (;;) {
        while (!ahead.offset) pthread_cond_wait(&ahead.request, &ahead.lock);
        struct radvisory range = {.ra_offset = ahead.offset, .ra_count = AHEAD};
        ahead.offset = 0;
        pthread_mutex_unlock(&ahead.lock);
        (void)fcntl(kotux_disk_fd, F_RDADVISE, &range);
        wakers--;
        pthread_mutex_lock(&ahead.lock);
    }
    return NULL;
}

void kotux_disk_read_ahead(off_t offset) {
    pthread_mutex_lock(&ahead.lock);
    if (!ahead.started) ahead.started = start_thread(read_ahead, NULL);
    if (ahead.started) {
        if (!ahead.offset) wakers++;
        ahead.offset = offset;
        pthread_cond_signal(&ahead.request);
    }
    pthread_mutex_unlock(&ahead.lock);
}

// When the vCPUs have stopped for good: no thread uses the disk or wakes Linux after this.
void machine_finish_disk(void) {
    while (disk_state & (READ_ONLY | CLOSED) || flushes.done != flushes.wanted || wakers) usleep(1000);
    for (int i = 0; i < PLACES; i++) requests.list[i].state = FREE; // Nobody asks for these results.
}
