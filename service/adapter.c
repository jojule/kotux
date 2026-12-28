// SPDX-License-Identifier: GPL-2.0-only
// Only this side of the boundary understands the Linux port's callback ABI.
#include <stdbool.h>
#include <emu/exec.h>
#include <emu/kernel.h>
#include <stdlib.h>
#include <unistd.h>
#include <string.h>
#include "checkpoint.h"
#include "Channel.h"
#include "invalidation.h"

extern void *kotux_translate(unsigned long, unsigned);
extern int get_smp_processor_id(void);
extern bool kotux_hold_program(void);
extern int kotux_slice_begin(void);
extern void kotux_slice_end(void);
extern int kotux_code_page(unsigned long, const void *, unsigned long *, char *, uint32_t *);
extern void kotux_nearby(unsigned long, uint32_t *);
struct machine *server_machine;
_Static_assert(KOTUX_MAX_CPUS == MACHINE_CPUS, "machine configuration");

void machine_code_write(void) { atomic_fetch_add(&server_machine->writes, 1); }
void emu_poke_cpu(int i) { atomic_store(&server_machine->cpu[i].irq, 1); }
// Only run_user hands the slot to the client. Bit 1 marks a waiter,
// so both 1 and 3 mean userspace. No slot payload is read by the timer.
int emu_cpu_in_user(int cpu) {
    return atomic_load_explicit(&server_machine->cpu[cpu].turn, memory_order_relaxed) & 1u;
}
void tlb_flush_all(void) { invalidate_pages(server_machine, get_smp_processor_id(), 0, 0); }
// Called with every CPU parked. A cached writable translation would
// otherwise let the client store after the cut without a new dirty bit.
void machine_expire_translations(void) {
    for (unsigned i = 0; i < server_machine->count; ++i) invalidate_pages(server_machine, i, 0, 0);
}
void emu_flush_tlb_local(struct emu_mm *m, unsigned long start, unsigned long end) {
    invalidate_pages(server_machine, get_smp_processor_id(), start, end);
}
void emu_switch_mm(struct emu *e, struct emu_mm *m) { tlb_flush_all(); }
void emu_mmu_init(struct emu_mm *m) {}
void emu_mmu_destroy(struct emu_mm *m) {}
void emu_finish_fork(struct emu *e) {}
void emu_destroy(struct emu *e) {}

bool machine_manual_snapshots(void) {
    return server_machine && atomic_load_explicit(&server_machine->manual_snapshots, memory_order_relaxed);
}

uint64_t machine_instructions(void) {
    uint64_t total = 0;
    if (server_machine)
        for (unsigned i = 0; i < MACHINE_CPUS; i++) total += atomic_load(&server_machine->cpu[i].retired);
    return total;
}

// Whose vector registers the slot of a CPU holds, and nobody else does. Most
// traps need only the general registers. Copying 512 bytes out and back in
// also moves their cache lines to this core and back. Each CPU uses its own.
static struct pt_regs *vectors[MACHINE_CPUS];
void emu_sync_vectors(struct pt_regs *r, bool release) {
    int id = get_smp_processor_id();
    if (vectors[id] != r) return;
    memcpy(r->v, server_machine->cpu[id].regs.simd, sizeof r->v);
    if (release) vectors[id] = NULL;
}
// Before another machine starts in this process. Its first task can have its registers at
// the same address as one of the last machine.
void machine_reset_vectors(void) { memset(vectors, 0, sizeof vectors); }

// Most programs come back for the pages around the one they ask for. Each
// question is a round trip between two host threads. So answer for all of them
// at once if the client can use it. The same rules hold as for one page: all
// these answers are true now and are dropped with the epoch. Offer a writable
// page only if the next save has to look at it anyway.
static bool nearby_wanted;
void machine_answer_nearby(bool wanted) { nearby_wanted = wanted; }
static uint32_t *describe_nearby(struct machine *m, int id, uint64_t address) {
    if (!nearby_wanted) return NULL;
    uint32_t *page = m->nearby[id].page;
    kotux_nearby(address, page);
    for (unsigned i = 0; i < KOTUX_NEARBY; i++)
        if (page[i] & WRITE_PAGE && !machine_ram_marked(page[i] & ~4095u)) page[i] &= ~WRITE_PAGE;
    return page;
}

// Interrupts stay off for the complete turn, including nested translation
// requests. A TLB flush by another CPU waits for its end. No machine pointer
// is kept on a saved stack across handle_cpu_trap (which can migrate to
// another host thread).
static __attribute__((noinline)) void run_user(int id, struct pt_regs *r) {
    struct machine *m = server_machine;
    struct processor *p = &m->cpu[id];
    struct registers *g = &p->regs;
    memcpy(g->x, r->x, sizeof g->x);
    if (vectors[id] != r) {
        memcpy(g->simd, r->v, sizeof g->simd);
        vectors[id] = r;
    }
    g->pc = r->ip;
    g->sp = r->sp;
    g->thread = r->tls;
    g->nzcv = r->flags;
    g->fpcr = r->fpcr;
    g->fpsr = r->fpsr;
    p->command = RUN_USER;
    p->clock_bias = kotux_clock_bias();
    for (;;) {
        handoff(p, 1);
        if (!acquire_turn(m, p, 1)) _exit(74);
        if (p->command == TRAP) break;
        unsigned perm = p->permission;
        if (perm != READ_PAGE && perm != WRITE_PAGE && perm != EXEC_PAGE) _exit(76);
        void *base = kotux_translate(p->address & ~4095ULL, perm);
        if (p->command == TRANSLATE) {
            uintptr_t off = (uintptr_t)base - (uintptr_t)kotux_ram;
            bool valid = base && off < kotux_ram_bytes();
            if (perm == WRITE_PAGE && valid) machine_ram_translation(off);
            if (valid) {
                uint32_t *nearby = describe_nearby(m, id, p->address);
                if (nearby && perm == EXEC_PAGE)
                    p->kind = kotux_code_page(p->address & ~4095ULL, base, NULL, NULL, nearby);
            }
            // The client polls next to this. Write the slot last and only once.
            p->offset = valid ? off : UINT64_MAX;
        } else if (p->command == IDENTIFY && perm == EXEC_PAGE) {
            memset(p->image, 0, sizeof p->image);
            unsigned long offset = 0;
            bool same = base && (uintptr_t)base - (uintptr_t)kotux_ram == p->offset;
            p->kind = same ? kotux_code_page(p->address, base, &offset, p->image,
                                             describe_nearby(m, id, p->address)) : 0;
            p->offset = offset;
        } else _exit(76);
    }
    memcpy(r->x, g->x, sizeof g->x);
    r->ip = g->pc;
    r->sp = g->sp;
    r->tls = g->thread;
    r->flags = g->nzcv;
    r->fpcr = g->fpcr;
    r->fpsr = g->fpsr;
    static const unsigned traps[] = {0x20, 0x80, 3, 6, 14, 17};
    if (p->reason >= sizeof traps / sizeof *traps) _exit(76);
    r->trap_nr = traps[p->reason];
    r->cr2 = p->address;
    r->error_code = p->permission == READ_PAGE ? 0 : p->permission;
}

void emu_run(struct emu *emu) {
    struct pt_regs *r = emu_pt_regs(emu);
    for (;;) {
        if (kotux_hold_program()) r->trap_nr = 0x20;
        else {
            run_user(kotux_slice_begin(), r);
            kotux_slice_end();
        }
        handle_cpu_trap(emu);
    }
}
