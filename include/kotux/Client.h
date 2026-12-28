// SPDX-License-Identifier: MIT
#pragma once
#include "Protocol.h"
#include "Services.h"

struct kotux_client {
    struct machine *control;
    unsigned char *ram;
    uint64_t bytes, features;
    uint32_t version, services;
};

// All functions return zero or an errno value. The caller owns all descriptors.
// Serialize socket calls. Zero-initialize before first use. Stop workers before unmapping.
int kotux_map(struct kotux_client *client, int control, int ram);
// With KOTUX_FEATURE_RAM_PARTS, "part" is value 0 of ATTACH and "ram" lists its other files.
int kotux_map_parts(struct kotux_client *client, int control, const int *ram, unsigned count, uint64_t part);
void kotux_unmap(struct kotux_client *client);
int kotux_status(int socket, unsigned *state, uint64_t *generation);
// Start a local disk. The optional callback starts CPU workers before ATTACH is acknowledged.
// On failure close the connection, stop any workers and release any successful mapping.
int kotux_start(struct kotux_client *client, int socket, const char *disk, int input, int output,
                struct kotux_device device, unsigned services, int (*ready)(struct kotux_client *));
// Call during a RUN_USER turn. On EFAULT, return PAGE_FAULT to Linux at the faulting address.
int kotux_translate_page(struct kotux_client *client, struct processor *cpu, uint64_t address,
                         unsigned permission, unsigned char **page);
