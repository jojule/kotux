// SPDX-License-Identifier: GPL-2.0-only
// One broker per kernel process. Linux retains only (epoch, id). The
// request/reply slots are never checkpointed and never point into RAM.
#include "Services.h"
#include <pthread.h>
#include <stdlib.h>
#include <time.h>
static pthread_mutex_t service_lock = PTHREAD_MUTEX_INITIALIZER;
// One PCM stream per direction. Track actual periods, including silence.
// STOP is best effort, so expire abandoned streams when a client stops responding.
struct audio_activity { uint64_t stream, until; };
static struct audio_activity capture_activity, playback_activity;
static atomic_uint_fast64_t duplex_until;

bool machine_audio_duplex(uint64_t now) {
    return now < atomic_load(&duplex_until);
}

// Serialized by service_lock. A delayed stop must not retire a newer stream.
static void audio_activity_update(unsigned op, uint64_t stream) {
    if (op == KOTUX_AUDIO_STOP) {
        if (capture_activity.stream == stream) capture_activity.until = 0;
        if (playback_activity.stream == stream) playback_activity.until = 0;
    } else {
        struct audio_activity *active = op == KOTUX_AUDIO_RECORD ? &capture_activity : &playback_activity;
        active->stream = stream;
        active->until = clock_gettime_nsec_np(CLOCK_UPTIME_RAW) + 3000000000ULL;
    }
    duplex_until = capture_activity.until < playback_activity.until ?
        capture_activity.until : playback_activity.until;
}

static unsigned service_mask;
static unsigned long long service_epoch, service_next;
enum service_phase { FREE, PENDING, DELIVERED, REPLIED, CANCELLED };
struct service_slot { enum service_phase state; struct kotux_service packet; };
static struct service_slot *services;
extern void kotux_service_notify(void);

// The app can read a live transfer by resource-relative offset. Never
// accept a RAM address from the app. Retain only bounded, validated copies
// of the guest driver's backing lists, and drop them on reset or detach.
enum { GPU_UNREF = 0x102, GPU_TRANSFER = 0x105, GPU_ATTACH = 0x106, GPU_DETACH = 0x107,
       GPU_OK = 0x1100, GPU_OOM = 0x1201, GPU_INVALID = 0x1205 };
struct gpu_extent { uint64_t offset; uint32_t size, padding; };
struct gpu_backing {
    uint64_t resource, bytes;
    unsigned count;
    struct gpu_extent extent[];
};
static struct gpu_backing *backings[64];

static void forget_backings(uint64_t resource) {
    for (unsigned i = 0; i < 64; i++) {
        if (!backings[i] || (resource && backings[i]->resource != resource)) continue;
        free(backings[i]);
        backings[i] = NULL;
    }
}

void kotux_gpu_unbind(void) {
    pthread_mutex_lock(&service_lock);
    forget_backings(0);
    pthread_mutex_unlock(&service_lock);
}

static uint32_t remember_backing(const struct kotux_service *p) {
    uint32_t count;
    if (!p->resource || p->size < 32) return GPU_INVALID;
    memcpy(&count, p->data + 28, 4);
    if (!count || count > (p->size - 32) / sizeof(struct gpu_extent)) return GPU_INVALID;
    unsigned slot = 64;
    for (unsigned i = 0; i < 64; i++) {
        if (backings[i] && backings[i]->resource == p->resource) return GPU_INVALID;
        if (!backings[i]) slot = i;
    }
    if (slot == 64) return GPU_OOM;
    size_t table = count * sizeof(struct gpu_extent);
    struct gpu_backing *b = calloc(1, sizeof(*b) + table);
    if (!b) return GPU_OOM;
    b->count = count;
    b->resource = p->resource;
    memcpy(b->extent, p->data + 32, table);
    for (unsigned i = 0; i < count; i++) {
        struct gpu_extent e = b->extent[i];
        if (!e.size || e.offset >= kotux_ram_bytes() || e.size > kotux_ram_bytes() - e.offset) {
            free(b);
            return GPU_INVALID;
        }
        b->bytes += e.size;
    }
    backings[slot] = b;
    return GPU_OK;
}

static void new_epoch(void) {
    capture_activity = playback_activity = (struct audio_activity){0};
    duplex_until = 0;
    forget_backings(0);
    unsigned long long old = service_epoch;
    do arc4random_buf(&service_epoch, sizeof service_epoch); while (!service_epoch || old == service_epoch);
    service_next = 0;
    memset(services, 0, KOTUX_SERVICE_SLOTS * sizeof *services);
}

static int enable_services(unsigned mask) {
    // A failed START can retry on the same server before any Linux CPU runs.
    forget_backings(0);
    free(services);
    services = NULL;
    service_mask = 0;
    if (!mask) return 0;
    if (mask & ~KOTUX_SERVICES) return EINVAL;
    services = calloc(KOTUX_SERVICE_SLOTS, sizeof *services);
    if (!services) return ENOMEM;
    service_mask = mask;
    new_epoch();
    return 0;
}

unsigned kotux_service_features(void) { return service_mask; }

static struct service_slot *find_slot(struct kotux_service_token key) {
    if (!services || !key.id || key.epoch != service_epoch) return NULL;
    for (int i = 0; i < KOTUX_SERVICE_SLOTS; ++i)
        if (services[i].state && services[i].packet.id == key.id) return &services[i];
    return NULL;
}

static int service_gpu_read(struct kotux_service_token key, uint64_t at, char *dst, unsigned size) {
    int rc = ESTALE;
    pthread_mutex_lock(&service_lock);
    struct service_slot *s = find_slot(key);
    if (!s || s->state != DELIVERED || s->packet.kind != KOTUX_GPU ||
        s->packet.op != GPU_TRANSFER) goto done;
    rc = ENOENT;
    for (unsigned i = 0; i < 64; ++i) {
        const struct gpu_backing *b = backings[i];
        if (!b || b->resource != s->packet.resource) continue;
        rc = ERANGE;
        if (at > b->bytes || size > b->bytes - at) break;
        for (unsigned j = 0; size && j < b->count; j++) {
            struct gpu_extent e = b->extent[j];
            if (at >= e.size) { at -= e.size; continue; }
            unsigned n = e.size - at;
            if (n > size) n = size;
            memcpy(dst, (char *)kotux_ram + e.offset + at, n);
            dst += n;
            size -= n;
            at = 0;
        }
        if (!size) rc = 0;
        break;
    }
done:
    pthread_mutex_unlock(&service_lock);
    return rc;
}

// Called by Linux workers. Positive errno values never cross the guest ABI.
// Return 1 for queued, 0 for backpressure, -1 for unavailable.
int kotux_service_submit(unsigned kind, unsigned op, unsigned long long resource,
                          const void *bytes, unsigned size, unsigned capacity,
                          struct kotux_service_token *token) {
    if (!(kind & service_mask) || (kind & (kind-1)) || size > KOTUX_SERVICE_BYTES ||
        capacity > KOTUX_SERVICE_BYTES || (size && !bytes)) return -1;
    int result = 0;
    pthread_mutex_lock(&service_lock);
    // Reserve two queues per virtio device and a period per audio direction.
    unsigned limit = KOTUX_SERVICE_SLOTS;
    if (kind == KOTUX_MEDIA) limit -= (service_mask & KOTUX_AUDIO) ? 6 : 4;
    for (unsigned i = 0; i < limit; ++i) {
        struct service_slot *s = &services[i];
        if (s->state != FREE) continue;
        struct kotux_service *p = &s->packet;
        if (service_next == UINT64_MAX) break;
        p->epoch = service_epoch;
        p->id = ++service_next;
        if (kind == KOTUX_GPU && resource && (op == GPU_UNREF || op == GPU_DETACH))
            forget_backings(resource);
        p->version = KOTUX_SERVICE_VERSION;
        p->kind = kind;
        p->op = op;
        p->resource = resource;
        p->size = size;
        p->capacity = capacity;
        if (size) memcpy(p->data, bytes, size);
        *token = (struct kotux_service_token){p->epoch, p->id};
        if (kind == KOTUX_AUDIO && op == KOTUX_AUDIO_STOP)
            audio_activity_update(op, resource);
        s->state = PENDING;
        result = 1;
        break;
    }
    pthread_mutex_unlock(&service_lock);
    return result;
}

// -1 invalidated, 0 still pending, 1 completed. Only the caller's Linux
// context copies the reply into its own memory, under dirty-page tracking.
int kotux_service_collect(struct kotux_service_token key, void *bytes,
                           unsigned *size, int discard) {
    int result = -1;
    pthread_mutex_lock(&service_lock);
    struct service_slot *s = find_slot(key);
    if (s) {
        if (discard || s->state == CANCELLED) s->state = FREE;
        else if (s->state != REPLIED) result = 0;
        else {
            if (size && *size >= s->packet.size) {
                *size = s->packet.size;
                // A stalled PCM client can validate a period and drop its samples.
                if (*size && bytes) memcpy(bytes, s->packet.data, *size);
                result = 1;
            }
            s->state = FREE;
        }
    }
    pthread_mutex_unlock(&service_lock);
    return result;
}

static int service_take(void *out, unsigned *bytes) {
    if (!services) return ENOTSUP;
    pthread_mutex_lock(&service_lock);
    struct service_slot *next = NULL;
    for (int i = 0; i < KOTUX_SERVICE_SLOTS; ++i) {
        struct service_slot *s = &services[i];
        if (s->state == PENDING && (!next || s->packet.id < next->packet.id)) next = s;
    }
    if (next) {
        *bytes = offsetof(struct kotux_service, data) + next->packet.size;
        memcpy(out, &next->packet, *bytes);
        next->state = DELIVERED;
    }
    pthread_mutex_unlock(&service_lock);
    return next ? 0 : EAGAIN;
}

static int service_reply(struct kotux_service_token key, const void *data, unsigned n, int cancel) {
    int rc = ESTALE;
    pthread_mutex_lock(&service_lock);
    struct service_slot *s = find_slot(key);
    if (s && s->state == DELIVERED) {
        if (n > s->packet.capacity || (cancel && n)) rc = EMSGSIZE;
        else {
            uint32_t code = 0;
            if (s->packet.kind == KOTUX_GPU && s->packet.op == GPU_ATTACH && n == 24) {
                memcpy(&code, data, sizeof code);
                if (code == GPU_OK) code = remember_backing(&s->packet);
            }
            if (n) memcpy(s->packet.data, data, n);
            if (code) memcpy(s->packet.data, &code, sizeof code);
            if (s->packet.kind == KOTUX_AUDIO &&
                (s->packet.op == KOTUX_AUDIO_PLAY || s->packet.op == KOTUX_AUDIO_RECORD))
                audio_activity_update(cancel ? KOTUX_AUDIO_STOP : s->packet.op, s->packet.resource);
            s->packet.size = n;
            s->state = cancel ? CANCELLED : REPLIED;
            rc = 0;
        }
    }
    pthread_mutex_unlock(&service_lock);
    if (!rc) kotux_service_notify();
    return rc;
}

static int service_reset(void) {
    if (!services) return ENOTSUP;
    pthread_mutex_lock(&service_lock);
    new_epoch();
    pthread_mutex_unlock(&service_lock);
    kotux_service_notify();
    return 0;
}

int kotux_service_ready(struct kotux_service_token key) {
    pthread_mutex_lock(&service_lock);
    struct service_slot *s = find_slot(key);
    int ready = !s || s->state == REPLIED || s->state == CANCELLED;
    pthread_mutex_unlock(&service_lock);
    return ready;
}
