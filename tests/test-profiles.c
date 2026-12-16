// SPDX-License-Identifier: GPL-2.0-only
#include "resources.h"
#include <assert.h>

#define GIB (1ULL << 30)

static void check(int family, unsigned gib, unsigned processors, unsigned ram, int normal, int max) {
    struct kotux_device device = {family, processors, gib * GIB - (128 << 20), 0};
    struct machine_profile p = machine_select(device);
    assert(machine_valid(p) && p.ram_mib == ram && p.normal_cpus == normal && p.max_cpus == max);
    int desktop = ((family == KOTUX_TABLET || family == KOTUX_VISION) && gib >= 8) ||
                  (family == KOTUX_PHONE && gib >= 12);
    assert(kotux_supports_desktop(device) == desktop);
    device.prefer_4g = 1;
    int eligible = gib >= 12 && (family == KOTUX_PHONE || family == KOTUX_TABLET);
    assert(kotux_supports_4g(device) == eligible);
    assert(kotux_supports_desktop(device) == desktop);
    p = machine_select(device);
    assert(machine_valid(p) && p.ram_mib == (eligible ? 4096 : ram));
    assert(p.normal_cpus == normal && p.max_cpus == max);
}

int main(void) {
    check(KOTUX_PHONE, 4, 6, 768, 2, 2);
    check(KOTUX_PHONE, 6, 6, 1024, 2, 3);
    check(KOTUX_PHONE, 8, 6, 1536, 2, 3);
    check(KOTUX_PHONE, 12, 6, 2048, 2, 4);
    check(KOTUX_TABLET, 6, 8, 1024, 2, 3);
    check(KOTUX_TABLET, 8, 9, 2048, 3, 4);
    check(KOTUX_TABLET, 12, 8, 3072, 4, 6);
    check(KOTUX_TABLET, 16, 10, 3072, 4, 6);
    check(KOTUX_TABLET, 16, 3, 3072, 3, 3);
    check(KOTUX_VISION, 16, 8, 2048, 2, 4);
    check(KOTUX_REFERENCE, 16, 8, 1024, 2, 2);
    struct kotux_device tablet = {KOTUX_TABLET, 9, 7 * GIB - 1, 1};
    assert(!kotux_supports_desktop(tablet));
    tablet.memory_bytes++;
    assert(kotux_supports_desktop(tablet) && !kotux_supports_4g(tablet));
    assert(machine_select(tablet).ram_mib == 2048);
    struct kotux_device phone = {KOTUX_PHONE, 6, 11 * GIB - 1, 1};
    assert(!kotux_supports_4g(phone) && machine_select(phone).ram_mib == 2048);
    phone.memory_bytes++;
    assert(kotux_supports_4g(phone));
    machine_profile = machine_select(phone);
    assert(kotux_ram_bytes() == 4 * GIB);
    assert(!machine_valid((struct machine_profile){4097, 2, 4}));
    assert(!machine_valid((struct machine_profile){999, 2, 4}));
    assert(!machine_valid((struct machine_profile){2048, 6, 4}));
    assert(!machine_valid((struct machine_profile){2048, 2, 7}));
}
