// SPDX-License-Identifier: MIT
#pragma once
#include <stdint.h>
#include <stdatomic.h>

// Optional ATTACH extension. Uptime is CLOCK_UPTIME_RAW in nanoseconds.
// No characters, pointer positions or guest data enter the trace.
enum kotux_input_policy { KOTUX_LEGACY, KOTUX_CLASSIFIED, KOTUX_FEEDBACK };
enum kotux_interaction_kind { KOTUX_TYPING = 1, KOTUX_NAVIGATION, KOTUX_RESPONSE };
enum kotux_checkpoint_event {
    KOTUX_TRACE_INPUT = 1, KOTUX_ACCEPTED, KOTUX_PRESENTED, KOTUX_DEFERRED,
    KOTUX_SYNC, KOTUX_PARK, KOTUX_SKIPPED, KOTUX_CAPTURE,
    KOTUX_RAM_SYNC, KOTUX_RAM_CLONE, KOTUX_DISK_SYNC, KOTUX_DISK_CLONE,
    KOTUX_ROTATE, KOTUX_RELEASE, KOTUX_RUNNING, KOTUX_PUBLISHED, KOTUX_FAILED,
    KOTUX_PREFLUSH
};
struct kotux_checkpoint_sample {
    uint64_t uptime, id;
    uint32_t event, detail;
};
#define KOTUX_TRACE_COUNT 128u
struct kotux_interaction {
    _Atomic uint64_t typing, navigation, response;
    _Atomic uint32_t policy, preflush, tracing;
    // Best effort. Never wait for a stopped peer, even during capture.
    _Atomic uint32_t busy, dropped;
    uint32_t head, tail;
    struct kotux_checkpoint_sample samples[KOTUX_TRACE_COUNT];
};

static inline void kotux_record(struct kotux_interaction *s, uint64_t now,
                                uint64_t id, uint32_t event, uint32_t detail) {
    if (!atomic_load_explicit(&s->tracing, memory_order_relaxed)) return;
    if (atomic_exchange_explicit(&s->busy, 1, memory_order_acquire)) {
        atomic_fetch_add(&s->dropped, 1);
        return;
    }
    if (s->head - s->tail < KOTUX_TRACE_COUNT) {
        s->samples[s->head++ % KOTUX_TRACE_COUNT] =
            (struct kotux_checkpoint_sample){now, id, event, detail};
    } else atomic_fetch_add(&s->dropped, 1);
    atomic_store_explicit(&s->busy, 0, memory_order_release);
}
