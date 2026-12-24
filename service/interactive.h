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

// Automatic saves rest after one that took this long, in nanoseconds. Under
// sustained load that leaves about a tenth of the time to saving, or more if a
// save takes over 3.3 seconds or the rest ends early.
static inline uint64_t save_rest(uint64_t took) {
    const uint64_t limit = 30000000000ULL;
    return took < limit / 9 ? took * 9 : limit;
}

// The rest is only for a guest that works. Finished work is saved soon: moved is
// the last poll that found the guest busy. Many changed pages end the rest too,
// before they outgrow the copy that a save makes in its pause.
static inline bool save_resting(uint64_t now, uint64_t rest, uint64_t moved, bool large) {
    return now < rest && !large && now - moved < 2000000000ULL;
}

// Host uptime, in nanoseconds. Applied only to an otherwise due automatic
// cut. Defer through a burst of input but never indefinitely under key repeat.
// The three seconds count from the cut, or from one second before the save was
// first due if that is later.
static inline bool desktop_save_deferred(uint64_t now, uint64_t cut, uint64_t from, uint64_t input) {
    const uint64_t second = 1000000000ULL;
    return input > cut && now >= from && now - from < 3 * second &&
        (input > now || now - input < 650000000ULL);
}

// A save in the first moments of a burst of work protects almost nothing, as
// the last cut holds everything from before it, and it stalls the command
// that the user is waiting for. Wait until the work pauses, for at most one
// second. A burst that was going on at the last cut started there, so saves
// under steady load keep their minimum spacing.
#define BURST_WORK 65536 // Instructions. Less is housekeeping.
struct burst {
    uint64_t start, work, moved; // moved is the last poll that found work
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
    if (moving) b->moved = now;
    b->cut = false;
    return active && moving && now - b->start < 1000000000ULL;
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
                                         uint64_t now, uint64_t cut, uint64_t from) {
    if (!cut || now < from || now - from >= 3000000000ULL) return 0;
    if (atomic_load(&s->policy) == KOTUX_FEEDBACK &&
        input_recent(now, cut, atomic_load(&s->response), 1800000000ULL)) return KOTUX_RESPONSE;
    if (input_recent(now, cut, atomic_load(&s->navigation), 650000000ULL)) return KOTUX_NAVIGATION;
    if (input_recent(now, cut, atomic_load(&s->typing), 200000000ULL)) return KOTUX_TYPING;
    return 0;
}
