// SPDX-License-Identifier: MIT
// Local little-endian ARM64 ABI. Never transmit native addresses or kernel structures.
#pragma once
#include <stdint.h>
#include <stdatomic.h>

#include "Display.h"
// The legacy terminal machine is an identical CPU/control prefix. No
// display operations or device extensions are legal on this wire format.
#define MACHINE_TERMINAL_ABI 0x54580101u
#define MACHINE_ABI 0x54580105u
// ATTACH values 3 and 4 are read-only offers. Ignore unknown feature bits.
#define KOTUX_ABI_MAJOR 1u
#define KOTUX_ABI_MINOR 0u
#define KOTUX_ABI_VERSION ((KOTUX_ABI_MAJOR << 16) | KOTUX_ABI_MINOR)
#define KOTUX_FEATURE_DESKTOP (1ULL << 0)
#define KOTUX_FEATURE_DUPLEX (1ULL << 1)
#define KOTUX_FEATURES (KOTUX_FEATURE_DESKTOP | KOTUX_FEATURE_DUPLEX)
#define MACHINE_CPUS 6
#define MACHINE_MAX_RAM (4ULL << 30)
#define MACHINE_PAGE 4096
enum machine_operation { RUN_USER = 1, TRANSLATE, IDENTIFY, TRAP };
enum machine_exit { TIMESLICE, SYSCALL, BREAKPOINT, UNDEFINED, PAGE_FAULT, ALIGNMENT };
enum machine_permission { READ_PAGE = 1, WRITE_PAGE = 2, EXEC_PAGE = 4 };

struct registers {
    uint64_t x[31], sp, pc, thread, simd[64];
    uint32_t nzcv, fpcr, fpsr;
};
struct processor {
    // Bit zero selects the owner (0 OS, 1 processor), bit one denotes a waiter.
    _Alignas(128) _Atomic uint32_t turn;
    _Atomic uint32_t irq;
    uint64_t translations, clock_bias;
    _Atomic uint64_t retired;
    uint32_t command, reason;
    struct registers regs;
    uint64_t address, offset;
    uint32_t permission, kind;
    char image[32];
};
struct machine {
    uint32_t abi, count;
    uint64_t bytes;
    _Atomic uint64_t writes;
    _Atomic uint32_t closed;
    struct processor cpu[MACHINE_CPUS];
    // The server writes staging only during a serialized DISPLAY request.
    // The client finishes copying before another request or a detach.
    _Atomic uint64_t display_revision;
    struct kotux_display_damage damage;
    _Alignas(16384) unsigned char display[KOTUX_DISPLAY_BYTES];
};
_Static_assert(ATOMIC_LLONG_LOCK_FREE == 2 && ATOMIC_INT_LOCK_FREE == 2, "shared atomics");
#define MACHINE_BYTES (16384 + KOTUX_DISPLAY_BYTES)
_Static_assert(sizeof(struct machine) <= MACHINE_BYTES, "control mapping overflow");
