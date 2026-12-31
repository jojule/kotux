// SPDX-License-Identifier: GPL-2.0-only
#pragma once
#include "Operations.h"
#include <stdbool.h>

#define KOTUX_MAX_CPUS 6
#define KOTUX_MAX_MIB 4096

// Part of the authenticated checkpoint ABI. Only cold boots choose a new profile.
struct machine_profile {
    uint32_t ram_mib;
    uint16_t normal_cpus, max_cpus;
};
extern struct machine_profile machine_profile;
struct machine_profile machine_select(struct kotux_device device);
bool machine_valid(struct machine_profile profile);
unsigned long kotux_ram_bytes(void);
unsigned kotux_budget(unsigned runnable, unsigned *high_mib);
void machine_pressure(void);
bool machine_spare_power(void);
