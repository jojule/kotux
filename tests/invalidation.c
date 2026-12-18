// SPDX-License-Identifier: GPL-2.0-only
#include "invalidation.h"
#include <assert.h>
#include <stdio.h>

static struct machine m;

int main(void) {
    struct kotux_tlb_span *s = m.tlb[1].spans;
    assert(KOTUX_FEATURES & KOTUX_FEATURE_TLB_RANGES);
    invalidate_pages(&m, 1, 4096, 4097); // flush_tlb_page passes a one-byte range
    assert(s[0].first == 1 && s[0].limit == 2);
    invalidate_pages(&m, 1, 0x1fffff, 0x201000);
    assert(s[1].first == 511 && s[1].limit == 513);
    invalidate_pages(&m, 1, 0, 0);
    invalidate_pages(&m, 1, 0, 1ULL << 39);
    invalidate_pages(&m, 1, 1, UINT64_MAX);
    assert(!s[2].limit && !s[3].limit && !s[4].limit);
    for (unsigned i = 5; i <= KOTUX_TLB_SLOTS; ++i)
        invalidate_pages(&m, 1, i * 4096, (i + 1) * 4096);
    assert(s[0].first == KOTUX_TLB_SLOTS && s[1].first == 511);
    assert(!m.cpu[0].translations && m.cpu[1].translations == KOTUX_TLB_SLOTS + 1);
    // Exercise both ends of the adjacent optional areas in the same mapping.
    assert(KOTUX_FEATURES & KOTUX_FEATURE_INTERACTION);
    m.interaction.typing = 123;
    m.interaction.tracing = 1;
    m.display[0] = 42;
    unsigned cpu = MACHINE_CPUS - 1;
    for (unsigned i = 0; i < KOTUX_TLB_SLOTS; ++i)
        invalidate_pages(&m, cpu, 4096, 8192);
    for (unsigned i = 0; i < KOTUX_TRACE_COUNT; ++i)
        kotux_record(&m.interaction, i, 1, KOTUX_CAPTURE, 0);
    assert(m.interaction.typing == 123 && m.display[0] == 42);
    assert(m.interaction.head == KOTUX_TRACE_COUNT);
    assert(m.tlb[cpu].spans[KOTUX_TLB_SLOTS - 1].limit == 2);
    puts("PASS translation ranges, full invalidation and per-CPU rollover");
}
