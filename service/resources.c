// SPDX-License-Identifier: GPL-2.0-only
#include "resources.h"
#include "Machine.h"
#include <stdatomic.h>
#include <time.h>

#define MIB (1ULL << 20)
_Static_assert(KOTUX_MAX_MIB * MIB == MACHINE_MAX_RAM, "RAM limits must match");
struct machine_profile machine_profile;

struct machine_profile machine_select(struct kotux_device device) {
    struct machine_profile p = {1024, 2, 2};
    // Memory reported by the OS may be a little below the marketed capacity.
    // Identify compatible iPad apps on visionOS before testing the tablet tier.
    if (device.family == KOTUX_VISION) p = (struct machine_profile){2048, 2, 4};
    else if (device.family == KOTUX_PHONE || device.family == KOTUX_TABLET) {
        uint64_t mib = device.memory_bytes / MIB;
        bool tablet = device.family == KOTUX_TABLET;
        if (!mib) p = (struct machine_profile){1024, 2, 2};
        else if (mib < 5120) p = (struct machine_profile){768, 2, 2};
        else if (mib < 7168) p = (struct machine_profile){1024, 2, 3};
        else if (mib < 10240) p = tablet ? (struct machine_profile){2048, 3, 4}
                                         : (struct machine_profile){1536, 2, 3};
        else p = tablet ? (struct machine_profile){3072, 4, 6}
                        : (struct machine_profile){2048, 2, 4};
        if (device.prefer_4g && kotux_supports_4g(device)) p.ram_mib = 4096;
    }
    if (device.processors && device.processors < p.max_cpus) p.max_cpus = device.processors;
    if (p.normal_cpus > p.max_cpus) p.normal_cpus = p.max_cpus;
    return p;
}

bool machine_valid(struct machine_profile p) {
    if (!p.normal_cpus || p.normal_cpus > p.max_cpus || p.max_cpus > KOTUX_MAX_CPUS)
        return false;
    return p.ram_mib == 768 || p.ram_mib == 1024 || p.ram_mib == 1536 ||
           p.ram_mib == 2048 || p.ram_mib == 3072 || p.ram_mib == 4096;
}

unsigned long kotux_ram_bytes(void) {
    return machine_profile.ram_mib * MIB;
}

// All transient conditions belong to the host. Never restore an old device's
// power state, memory warning or boost window from guest RAM.
static atomic_uint cpu_cap, memory_pressure;
static atomic_uint_fast64_t warning_until;
static uint64_t seconds(void) {
    return clock_gettime_nsec_np(CLOCK_UPTIME_RAW) / 1000000000ULL;
}

void machine_pressure(void) {
    warning_until = seconds() + 30;
}

void kotux_conditions(unsigned thermal, int constrained, uint64_t available) {
    // App headroom is advisory. Use separate recovery thresholds to keep
    // workloads near a boundary from oscillating in and out of reclaim.
    unsigned old = memory_pressure;
    if (!available) memory_pressure = 0;
    else if (available < 256 * MIB || (old == 2 && available < 320 * MIB)) memory_pressure = 2;
    else if (available < 512 * MIB || (old && available < 640 * MIB)) memory_pressure = 1;
    else memory_pressure = 0;

    // ProcessInfo thermal levels: nominal, fair, serious, critical.
    // A fair reading disables boosting but leaves the normal budget alone.
    if (thermal >= 2) cpu_cap = 1;
    else if (constrained) cpu_cap = 2;
    else cpu_cap = thermal ? KOTUX_MAX_CPUS : 0;
}

// Is there any for work that nobody waits for?
bool machine_spare_power(void) {
    const unsigned cap = cpu_cap;
    return (!cap || cap > 2) && !memory_pressure && seconds() >= warning_until;
}

// Called by the single Linux resource reader every half second. Require
// sustained contention before widening the cpuset. Give the device time
// to cool before boosting again. A zero memory.high means "max".
unsigned kotux_budget(unsigned runnable, unsigned *high_mib) {
    static uint64_t boost_until, cool_until;
    static unsigned busy;
    uint64_t now = seconds();
    unsigned cap = cpu_cap, pressure = memory_pressure;
    if (now < warning_until) pressure = 2;
    unsigned cpus = machine_profile.normal_cpus;
    *high_mib = pressure ? machine_profile.ram_mib * (4 - pressure) / 4 : 0;
    if (*high_mib && *high_mib < 512) *high_mib = 512;
    if (cap || pressure) {
        busy = 0;
        boost_until = 0;
        cool_until = now + 60;
        if (pressure && (!cap || cap > 2)) cap = 2;
        if (cap < cpus) cpus = cap;
    } else if (now >= cool_until) {
        if (now < boost_until) return machine_profile.max_cpus;
        if (runnable <= cpus) busy = 0;
        else if (++busy >= 4) {
            boost_until = now + 30;
            busy = 0;
            return machine_profile.max_cpus;
        }
    }
    return cpus;
}
