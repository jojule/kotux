// SPDX-License-Identifier: GPL-2.0-only
// Bounded queues between UIKit and Linux. No native descriptor or Swift
// pointer enters checkpointed memory. Never wait for UIKit on a guest CPU.
#include "checkpoint.h"
#include "Machine.h"
#include "../kernel/display_frame.h"
#include <dispatch/dispatch.h>
#include <pthread.h>
#include <stdatomic.h>
#include <string.h>
#include <user/irq.h>

extern void kotux_irq_lock(void);
extern void kotux_irq_unlock(void);

struct queue {
    int head, used;
    unsigned char bytes[65536];
};
static struct channel {
    struct queue input, output;
    char command[8192];
    int length;
    int flags, columns, rows;
    int active, closing, full, root;
} channels[KOTUX_CHANNELS];
static atomic_int login_profile;
void kotux_login_profile(int profile) { atomic_store(&login_profile, profile); }
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static atomic_bool pending;
enum { OPEN = 1, CLOSE = 2, RESIZE = 4, DRAINED = 8, ROOT = 16 };

static void interrupt(void *unused) {
    kotux_irq_lock();
    atomic_store(&pending, 0);
    if (kotux_running() == 1 || kotux_running() == 3) trigger_irq(4);
    kotux_irq_unlock();
}
#if TARGET_OS_VISION
static dispatch_queue_t interrupts;
static dispatch_once_t once;
static void setup(void *unused) { interrupts = dispatch_queue_create("Linux.IRQ", NULL); }
static void reset(void *unused) {
    memset(channels, 0, sizeof channels);
    kotux_login_profile(0);
}
void machine_reset_terminals(void) {
    dispatch_once_f(&once, NULL, setup);
    dispatch_sync_f(interrupts, NULL, reset);
}
#endif
static void notify(void) {
#if TARGET_OS_VISION
    dispatch_once_f(&once, NULL, setup);
    if (!atomic_exchange(&pending, 1)) dispatch_async_f(interrupts, NULL, interrupt);
#else
    if (!atomic_exchange(&pending, 1))
        dispatch_async_f(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), NULL, interrupt);
#endif
}
void kotux_service_notify(void) { notify(); }
static int transfer(struct queue *q, void *bytes, int n, int append) {
    int size = sizeof q->bytes;
    int available = append ? size - q->used : q->used;
    if (n > available) n = available;
    if (n <= 0) return 0;
    int pos = (q->head + (append ? q->used : 0)) % size;
    int first = n < size - pos ? n : size - pos;
    if (append) {
        memcpy(q->bytes + pos, bytes, first);
        memcpy(q->bytes, (char *)bytes + first, n - first);
        q->used += n;
    } else {
        memcpy(bytes, q->bytes + pos, first);
        memcpy((char *)bytes + first, q->bytes, n - first);
        q->head = (pos + n) % size;
        q->used -= n;
    }
    return n;
}
unsigned kotux_terminal_poll(void) {
    unsigned mask = 0;
    pthread_mutex_lock(&lock);
    for (int i = 0; i < KOTUX_CHANNELS; i++)
        if (channels[i].active && !channels[i].closing) mask |= 1u << i;
    pthread_mutex_unlock(&lock);
    int profile = atomic_load(&login_profile);
    return mask | KOTUX_DESKTOP_CHANNELS | (profile ? KOTUX_LOGIN_READY : 0) |
           (profile == 'G' ? KOTUX_GRAPHICAL_BOOT : 0);
}
unsigned kotux_terminals(void) {
    return kotux_terminal_poll() & ((1u << KOTUX_TERMINALS) - 1);
}
static int open_terminal(int i, int cols, int rows, int root, const void *args, int length) {
    if ((unsigned)i >= (length ? KOTUX_CHANNELS : KOTUX_TERMINALS) ||
        (kotux_running() != 1 && kotux_running() != 3)) return 0;
    pthread_mutex_lock(&lock);
    struct channel *c = &channels[i];
    int ok = !c->active;
    if (ok) {
        memset(c, 0, sizeof *c);
        if (length) memcpy(c->command, args, length);
        c->length = length;
        c->active = 1;
        c->root = root;
        c->columns = cols;
        c->rows = rows;
        c->flags = OPEN | RESIZE | (root ? ROOT : 0);
    }
    pthread_mutex_unlock(&lock);
    if (ok) notify();
    return ok;
}
int kotux_terminal_open(int i, int cols, int rows) {
    return open_terminal(i, cols, rows, 0, NULL, 0);
}
int kotux_terminal_open_root(int i, int cols, int rows) {
    return open_terminal(i, cols, rows, 1, NULL, 0);
}
int kotux_terminal_command(int slot, const void *args, int length) {
    const char *p = args;
    if (length < 3 || length > 8192 || !p[0] || p[length-1] || p[length-2]) return 0;
    // Only the final separator may end the command. Reject extra selectors.
    for (int i = 1; i < length - 1; ++i)
        if (!p[i-1] && !p[i]) return 0;
    return open_terminal(slot, 80, 24, 0, args, length);
}
int kotux_launch_arguments(int i, void *out) {
    pthread_mutex_lock(&lock);
    int n = channels[i].length;
    memcpy(out, channels[i].command, n);
    channels[i].length = 0;
    pthread_mutex_unlock(&lock);
    return n;
}
int kotux_terminal_is_root(int i) {
    if ((unsigned)i >= KOTUX_CHANNELS) return 0;
    pthread_mutex_lock(&lock);
    int root = channels[i].active && !channels[i].closing && channels[i].root;
    pthread_mutex_unlock(&lock);
    return root;
}
void kotux_terminal_close(int i) {
    if ((unsigned)i >= KOTUX_CHANNELS) return;
    pthread_mutex_lock(&lock);
    if (channels[i].active) {
        channels[i].closing = 1;
        channels[i].flags |= CLOSE;
    }
    pthread_mutex_unlock(&lock);
    notify();
}
void kotux_terminal_resize(int i, int cols, int rows) {
    if ((unsigned)i >= KOTUX_CHANNELS) return;
    pthread_mutex_lock(&lock);
    channels[i].columns = cols;
    channels[i].rows = rows;
    channels[i].flags |= RESIZE;
    pthread_mutex_unlock(&lock);
    notify();
}
int kotux_terminal_write(int i, const void *bytes, int count) {
    if ((unsigned)i >= KOTUX_CHANNELS) return 0;
    pthread_mutex_lock(&lock);
    struct channel *c = &channels[i];
    int n = c->active && !c->closing ? transfer(&c->input, (void *)bytes, count, 1) : 0;
    pthread_mutex_unlock(&lock);
    if (n) {
        if (i >= KOTUX_TERMINALS && i < KOTUX_DESKTOP_LOGIN) machine_desktop_input();
        else machine_input();
        notify();
    }
    return n;
}
int kotux_terminal_read(int i, void *bytes, int count) {
    if ((unsigned)i >= KOTUX_CHANNELS) return 0;
    pthread_mutex_lock(&lock);
    struct channel *c = &channels[i];
    int n = transfer(&c->output, bytes, count, 0);
    int wake = n && c->full;
    if (wake) { c->full = 0; c->flags |= DRAINED; }
    pthread_mutex_unlock(&lock);
    if (wake) notify();
    return n;
}

// Called from the Linux driver.
void kotux_terminal_status(int i, int active, int root) {
    pthread_mutex_lock(&lock);
    channels[i].active = active;
    channels[i].root = root;
    channels[i].closing = 0;
    // On cold restore the old host queue is gone. A Linux writer may still
    // be sleeping on that full queue. Wake it on the first resize/input IRQ.
    if (active) channels[i].flags |= DRAINED;
    pthread_mutex_unlock(&lock);
}
int kotux_terminal_events(int i, unsigned short *cols, unsigned short *rows) {
    pthread_mutex_lock(&lock);
    struct channel *c = &channels[i];
    int flags = c->flags;
    c->flags = 0;
    *cols = c->columns;
    *rows = c->rows;
    pthread_mutex_unlock(&lock);
    return flags;
}
int kotux_terminal_pull(int i, void *bytes, int count) {
    pthread_mutex_lock(&lock);
    int n = transfer(&channels[i].input, bytes, count, 0);
    pthread_mutex_unlock(&lock);
    return n;
}
int kotux_terminal_push(int i, const void *bytes, int count) {
    pthread_mutex_lock(&lock);
    struct channel *c = &channels[i];
    int n = bytes ? transfer(&c->output, (void *)bytes, count, 1)
                  : (int)sizeof c->output.bytes - c->output.used;
    if (!n || (bytes && n < count)) c->full = 1;
    pthread_mutex_unlock(&lock);
    return n;
}

// A pointer is valid only inside this service. Linux keeps the published
// allocation immutable until it replaces or removes it under display_lock.
// No address enters the client or the checkpoint from this side.
extern struct machine *server_machine;
static pthread_mutex_t display_lock = PTHREAD_MUTEX_INITIALIZER;
static const struct display_frame *published;
static struct kotux_display_size preferred = {320, 180};
static uint64_t serial, first;
static atomic_bool waiting, cancelled;
static struct kotux_display_event events[128];
static unsigned head, count;
static bool resized;

int kotux_display_input(uint64_t revision, unsigned type, unsigned a, unsigned b) {
    if (type < KOTUX_FOCUS || type == KOTUX_SIZE || type > KOTUX_NEXT_WINDOW ||
        a > 65535 || b > 65535 || (type == KOTUX_SCROLL && (!a || b > 1)) ||
        (type == KOTUX_KEY && (a > 255 || b > 7))) return -1;
    pthread_mutex_lock(&display_lock);
    int result = -1;
    if (published && published->damage.kind && revision >= first && revision <= serial &&
        (type <= KOTUX_SCROLL || published->damage.kind == KOTUX_DESKTOP) &&
        !atomic_load(&cancelled)) {
        const unsigned capacity = sizeof events / sizeof events[0];
        unsigned last = (head + count + capacity - 1) % capacity;
        if (type == KOTUX_MOTION && count && events[last].type == type) count--;
        result = count < capacity;
        if (result) {
            events[(head + count++) % capacity] = (struct kotux_display_event){type, a, b};
            // Ignore hover, focus, resizes and rejected or coalesced events.
            if (published->damage.kind == KOTUX_DESKTOP &&
                (type == KOTUX_KEY || type == KOTUX_DOWN || type == KOTUX_RIGHT_DOWN ||
                 type == KOTUX_SCROLL || type == KOTUX_CLOSE || type == KOTUX_NEXT_WINDOW))
                machine_desktop_input();
        }
    }
    pthread_mutex_unlock(&display_lock);
    if (result == 1) notify();
    return result;
}

// Poll and read share the same lock. The IRQ wakes an idle Qt application
// even if it hasn't made a frame callback request or submitted any damage.
int kotux_display_event_read(struct kotux_display_event *event) {
    pthread_mutex_lock(&display_lock);
    int result = atomic_load(&cancelled) ? -1 : (resized || count);
    if (event && result == 1) {
        if (resized) {
            *event = (struct kotux_display_event){KOTUX_SIZE, preferred.width, preferred.height};
            resized = false;
        } else {
            *event = events[head];
            head = (head + 1) % (sizeof events / sizeof events[0]);
            count--;
        }
    }
    pthread_mutex_unlock(&display_lock);
    return result;
}

int kotux_display_configure(unsigned width, unsigned height) {
    if (!kotux_display_valid(width, height)) return 0;
    pthread_mutex_lock(&display_lock);
    preferred = (struct kotux_display_size){width, height};
    resized = published && published->damage.kind;
    bool wake = resized;
    pthread_mutex_unlock(&display_lock);
    if (wake) notify();
    return 1;
}

void kotux_display_preferred(struct kotux_display_size *size) {
    pthread_mutex_lock(&display_lock);
    *size = preferred;
    pthread_mutex_unlock(&display_lock);
}

// A negative result wakes even a writer sleeping behind a hidden desktop.
int kotux_display_writable(void) {
    return atomic_load(&cancelled) ? -1 : !atomic_load(&waiting);
}

int kotux_display_close(uint64_t revision) {
    pthread_mutex_lock(&display_lock);
    bool current = published && revision >= first && revision <= serial;
    if (current) atomic_store(&cancelled, true);
    pthread_mutex_unlock(&display_lock);
    if (current) notify();
    return current;
}

void kotux_display_post(const struct display_frame *pixels) {
    pthread_mutex_lock(&display_lock);
    if (!published && pixels) first = serial + 1;
    if (!pixels) {
        atomic_store(&cancelled, false);
        count = head = 0;
        resized = false;
    }
    published = pixels;
    atomic_store(&waiting, pixels != NULL);
    atomic_store(&server_machine->display_revision, pixels ? ++serial : 0);
    pthread_mutex_unlock(&display_lock);
}

uint64_t kotux_display_stage(uint64_t previous) {
    if (!server_machine) return 0;
    pthread_mutex_lock(&display_lock);
    uint64_t revision = published ? serial : 0;
    bool changed = revision && revision != previous;
    if (changed) {
        struct kotux_display_damage *d = &server_machine->damage;
        *d = published->damage;
        // Only a reader with the immediately preceding image can apply a delta.
        bool full = revision == first || previous != revision - 1;
        unsigned width = d->size.width;
        for (unsigned y = 0; y < d->size.height; y++) {
            struct kotux_display_span *s = &d->row[y];
            if (full) *s = (struct kotux_display_span){0, width};
            if (s->right > s->left)
                memcpy(server_machine->display + 4 * (y * width + s->left),
                       published->line[y] + 4 * s->left, 4 * (s->right - s->left));
        }
        atomic_store(&waiting, false);
    }
    pthread_mutex_unlock(&display_lock);
    if (changed) notify();
    return revision;
}
