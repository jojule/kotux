// SPDX-License-Identifier: MIT
#pragma once
#include <stdint.h>
#include "Files.h"

enum { KOTUX_REFERENCE, KOTUX_PHONE, KOTUX_TABLET, KOTUX_VISION };
struct kotux_device {
    int family;
    unsigned processors;
    uint64_t memory_bytes;
    int prefer_4g;
};
static inline int kotux_supports_4g(struct kotux_device device) {
    // Allow for hardware-reserved memory on nominal 12 GB devices.
    return (device.family == KOTUX_PHONE || device.family == KOTUX_TABLET) &&
           device.memory_bytes >= (11ULL << 30);
}

static inline int kotux_supports_desktop(struct kotux_device device) {
    if (device.family == KOTUX_VISION) return device.memory_bytes >= (7ULL << 30);
    // Nominal 8 GB iPads already get a 2 GiB guest, even with reserved memory.
    if (device.family == KOTUX_TABLET) return device.memory_bytes >= (7ULL << 30);
    return kotux_supports_4g(device);
}

struct kotux_port {
    uint64_t id;
    uint16_t number;
    char name[16];
};

enum { KOTUX_BACKUP, KOTUX_RESTORE, KOTUX_DISK, KOTUX_CLONE, KOTUX_GROW };

// 0...8 are numbered consoles. The private dev channels are only opened
// with an argv. The last channel runs the graphical login, never a console.
enum { KOTUX_TERMINALS = 9, KOTUX_DESKTOP_LOGIN = 17, KOTUX_CHANNELS = 18 };
// Extended TERMINALS poll. Older kernels return just the nine low bits.
enum { KOTUX_DESKTOP_CHANNELS = 1 << 24, KOTUX_LOGIN_READY = 1 << 25,
       KOTUX_GRAPHICAL_BOOT = 1 << 26 };
