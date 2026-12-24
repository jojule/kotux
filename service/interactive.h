// SPDX-License-Identifier: GPL-2.0-only
#pragma once
#include <stdbool.h>
#include <stdint.h>
#include "Interaction.h"

// Called only for otherwise eligible automatic saves, after manual mode,
// the minimum spacing and writer backoff. A stop or expiry ends deferral.
static inline bool duplex_save_deferred(uint64_t now, uint64_t cut, bool duplex) {
    return duplex && now >= cut && now - cut < 30ULL * 1000000000;
}

// Host uptime, in nanoseconds. Applied only to an otherwise due automatic
// cut. Defer through a burst of input but never indefinitely under key repeat.
static inline bool desktop_save_deferred(uint64_t now, uint64_t cut, uint64_t input) {
    const uint64_t second = 1000000000ULL;
    return input > cut && now >= cut && now - cut < 3 * second &&
        (input > now || now - input < 650000000ULL);
}

// A save in the first moments of a burst of work protects almost nothing, as
// the last cut holds everything from before it, and it stalls the command
// that the user is waiting for. Wait until the work pauses, for at most one
// second. A burst that was going on at the last cut started there, so saves
// under steady load keep their minimum spacing.
#define BURST_WORK 65536 // Instructions. Less is housekeeping.
struct burst {
    uint64_t start, work;
    bool cut; // No poll since the last cut
};

// Call on every poll. Active means input or work since the last cut.
static inline bool burst_save_deferred(struct burst *b, uint64_t now, uint64_t cut,
                                       uint64_t work, bool active) {
    bool moving = work - b->work >= BURST_WORK;
    // The save can keep the first poll after it waiting. Work seen by that
    // poll has been running since the cut.
    if (!active) b->start = 0;
    else if (!b->start) b->start = b->cut ? cut : now;
    b->work = work;
    b->cut = false;
    return active && moving && now - b->start < 1000000000ULL;
}

// If too much RAM has changed to copy it, a save writes it to storage with the
// vCPUs parked. An automatic save may stop the guest for that for a second, plus a
// twentieth of the time since the last cut. So longer stops take about 5% of the
// time at most. The length of the stop is an estimate, and storage can stay slow.
// A crash costs everything since the last save, so after two minutes one goes ahead
// in any case.
static inline bool slow_save_deferred(uint64_t now, uint64_t cut, uint64_t pause) {
    const uint64_t second = 1000000000ULL;
    return now >= cut && now - cut < 120 * second && pause > second + (now - cut) / 20;
}

static inline bool interaction_enabled(const struct kotux_interaction *s) {
    unsigned policy = atomic_load(&s->policy);
    return policy == KOTUX_CLASSIFIED || policy == KOTUX_FEEDBACK;
}

// Bound all user activity against the same *published* cut. A failed save
// or a new process must get a successful cut before earning more deferral.
static inline bool input_recent(uint64_t now, uint64_t cut, uint64_t input, uint64_t ns) {
    return input > cut && (input > now || now - input < ns);
}

static inline unsigned interaction_delay(const struct kotux_interaction *s,
                                         uint64_t now, uint64_t cut) {
    if (!cut || now < cut || now - cut >= 3000000000ULL) return 0;
    if (atomic_load(&s->policy) == KOTUX_FEEDBACK &&
        input_recent(now, cut, atomic_load(&s->response), 1800000000ULL)) return KOTUX_RESPONSE;
    if (input_recent(now, cut, atomic_load(&s->navigation), 650000000ULL)) return KOTUX_NAVIGATION;
    if (input_recent(now, cut, atomic_load(&s->typing), 200000000ULL)) return KOTUX_TYPING;
    return 0;
}
