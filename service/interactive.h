// SPDX-License-Identifier: GPL-2.0-only
#pragma once
#include <stdbool.h>
#include <stdint.h>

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
