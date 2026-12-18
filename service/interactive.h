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
