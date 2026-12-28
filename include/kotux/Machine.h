// SPDX-License-Identifier: MIT
// Local little-endian ARM64 ABI. Never transmit native addresses or kernel structures.
#pragma once
#include <stdint.h>
#include <stdatomic.h>

#include "Display.h"
#include "Interaction.h"
#include "Nearby.h"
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
#define KOTUX_FEATURE_INITIAL_HOSTNAME (1ULL << 2)
#define KOTUX_FEATURE_MANUAL_SNAPSHOTS (1ULL << 3)
#define KOTUX_FEATURE_CAPTURE_WAIT (1ULL << 4)
// Bit 5 identified two incompatible development layouts. Never offer it.
#define KOTUX_FEATURE_TLB_RANGES (1ULL << 6)
#define KOTUX_FEATURE_INTERACTION (1ULL << 7)
#define KOTUX_FEATURE_NEARBY (1ULL << 8)
// Guest RAM may arrive as several files. A client asks for it in START.
#define KOTUX_FEATURE_RAM_PARTS (1ULL << 9)
#define KOTUX_FEATURES (KOTUX_FEATURE_DESKTOP | KOTUX_FEATURE_DUPLEX | KOTUX_FEATURE_INITIAL_HOSTNAME | \
                        KOTUX_FEATURE_MANUAL_SNAPSHOTS | KOTUX_FEATURE_CAPTURE_WAIT | \
                        KOTUX_FEATURE_TLB_RANGES | KOTUX_FEATURE_INTERACTION | KOTUX_FEATURE_NEARBY | \
                        KOTUX_FEATURE_RAM_PARTS)
#define KOTUX_RAM_PARTS_MAX 64
#define KOTUX_START_PARTS 1u // in the reserved word of START
#define KOTUX_HOSTNAME_BYTES 64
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
// At RUN_USER, epoch n -> n+1 invalidates the half-open guest page
// interval in slot n % KOTUX_TLB_SLOTS. A zero limit forces a full reset.
// "limit" is the exclusive end, in 4 KiB pages.
#define KOTUX_TLB_SLOTS 64
struct kotux_tlb_span { uint32_t first, limit; };
struct kotux_tlb_log {
    _Alignas(128) struct kotux_tlb_span spans[KOTUX_TLB_SLOTS];
};
struct kotux_nearby { _Alignas(128) uint32_t page[KOTUX_NEARBY]; };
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
    // In existing padding. With INITIAL_HOSTNAME the client may fill this
    // before acknowledging ATTACH. An empty string selects the default.
    char initial_hostname[KOTUX_HOSTNAME_BYTES];
    // MANUAL_SNAPSHOTS lets the client disable timer-driven checkpoints.
    // Zero keeps the default schedule. Explicit and lifecycle saves always run.
    _Atomic uint32_t manual_snapshots;
    // Optional per-CPU invalidations fit entirely in the ABI 1.0 padding.
    struct kotux_tlb_log tlb[MACHINE_CPUS];
    struct kotux_interaction interaction;
    // NEARBY, also in former padding. A client that wants these answers stores 1
    // here before acknowledging ATTACH. Linux writes them before it hands over.
    uint32_t nearby_wanted;
    struct kotux_nearby nearby[MACHINE_CPUS];
    _Alignas(16384) unsigned char display[KOTUX_DISPLAY_BYTES];
};
_Static_assert(ATOMIC_LLONG_LOCK_FREE == 2 && ATOMIC_INT_LOCK_FREE == 2, "shared atomics");
// One ASCII DNS label, or empty. Check a private copy of the shared field.
static inline int kotux_valid_initial_hostname(const char *name) {
    for (unsigned i = 0; i < KOTUX_HOSTNAME_BYTES; ++i) {
        unsigned char c = name[i];
        if (!c) return !i || name[i - 1] != '-';
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
            (c >= '0' && c <= '9') || (i && c == '-')) continue;
        return 0;
    }
    return 0;
}
#define MACHINE_BYTES (16384 + KOTUX_DISPLAY_BYTES)
_Static_assert(sizeof(struct machine) <= MACHINE_BYTES, "control mapping overflow");
