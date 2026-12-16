// SPDX-License-Identifier: MIT
#pragma once
#include "Machine.h"
#include <stdbool.h>
#include <os/os_sync_wait_on_address.h>
#include <time.h>

// Single writer per turn. The peer must observe the payload before reusing the slot.
// Don't burn a core waiting for an idle machine. Short traps often return immediately.
static inline void handoff(struct processor *p, unsigned to) {
    unsigned old = atomic_exchange_explicit(&p->turn, to, memory_order_release);
    if (old & 2) os_sync_wake_by_address_any(&p->turn, 4, OS_SYNC_WAKE_BY_ADDRESS_SHARED);
}
static inline bool acquire_turn(struct machine *m, struct processor *p, uint32_t owner) {
    if (atomic_load_explicit(&p->turn, memory_order_acquire) == owner) {
        uint64_t end = clock_gettime_nsec_np(CLOCK_UPTIME_RAW) + 12000;
        do {
            for (int j = 0; j < 32; j++)
                if (atomic_load_explicit(&p->turn, memory_order_acquire) != owner)
                    return !atomic_load(&m->closed);
        } while (clock_gettime_nsec_np(CLOCK_UPTIME_RAW) < end);
        uint32_t current = owner;
        if (atomic_compare_exchange_strong(&p->turn, &current, owner | 2)) {
            while (atomic_load_explicit(&p->turn, memory_order_acquire) == (owner | 2)) {
                if (atomic_load(&m->closed)) return false;
                os_sync_wait_on_address(&p->turn, owner | 2, 4, OS_SYNC_WAIT_ON_ADDRESS_SHARED);
            }
        }
    }
    return !atomic_load(&m->closed);
}
static inline void disconnect_machine(struct machine *m) {
    atomic_store(&m->closed, 1);
    for (int i = 0; i < MACHINE_CPUS; i++) {
        atomic_store(&m->cpu[i].irq, 1);
        atomic_store(&m->cpu[i].turn, 0);
        os_sync_wake_by_address_all(&m->cpu[i].turn, 4, OS_SYNC_WAKE_BY_ADDRESS_SHARED);
    }
}
