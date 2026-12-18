// SPDX-License-Identifier: GPL-2.0-only
#pragma once
#include "Machine.h"

// Linux calls on the owning CPU or with all CPUs parked. Publication
// uses the normal RUN_USER release. Never index using a client address.
static inline void invalidate_pages(struct machine *m, unsigned cpu, uint64_t start, uint64_t end) {
    uint64_t epoch = m->cpu[cpu].translations;
    struct kotux_tlb_span span = {0};
    if (start < end && end <= (1ULL << 39) && end - start < (1ULL << 39)) {
        span.first = start / MACHINE_PAGE;
        span.limit = (end - 1) / MACHINE_PAGE + 1;
    }
    m->tlb[cpu].spans[epoch % KOTUX_TLB_SLOTS] = span;
    m->cpu[cpu].translations = epoch + 1;
}
