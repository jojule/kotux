// SPDX-License-Identifier: GPL-2.0-only
#include <linux/kthread.h>
#include <linux/stop_machine.h>
#include <linux/init.h>
#include <linux/mm.h>
#include <linux/sched/task_stack.h>
#include <linux/syscalls.h>
#include <linux/timekeeping.h>
#include <asm/current.h>
#include <asm/irq.h>
#include <user/irq.h>
#include <user/setjmp.h>
#include <user/user.h>
#include "threads_user.h"
#include "irq_user.h"
#include "time_user.h"

extern long kotux_image_offset;
extern char kotux_image_note[];
extern bool kotux_setting_up(void);
extern bool kotux_files_pause(void);
extern void kotux_files_continue(void);
extern void kotux_alive(void);
extern int kotux_requested(void);
extern int kotux_capture(void);
extern int kotux_after_sync(void);
extern bool kotux_suspending(void);
extern void kotux_unparked(void);
extern void kotux_woke(void);
extern void kotux_console_rebind(void);
extern void kotux_terminal_rebind(void);
extern void kotux_disk_rebind(void);
extern void kotux_net_rebind(void);
extern void kotux_relay_rebind(void);
extern void kotux_ports_rebind(void);
extern void kotux_clock_resume(unsigned long);
extern void kotux_park_secondary(void);
extern void kotux_wait_secondary(unsigned int);
extern void kotux_release_secondary(void);
static struct task_struct *saved_task[NR_CPUS];
static kjmp_buf saved_regs[NR_CPUS];
static bool mounted;
static unsigned long clock_at_save;
/* How often a restore has found the kernel at another address. It then corrects
 * the old addresses in kernel memory, and data that only looks like one. */
unsigned long kotux_moves;

/* Never interpret user memory or file contents as native pointers. A bit is
 * set only for kernel storage that may contain a relocated image reference. */
void kotux_kernel_pages(unsigned char *bits)
{
	unsigned long i;

	for (i = 0; i < (ish_phys_size >> PAGE_SHIFT); i++) {
		struct page *p = pfn_to_page(i);
		/* Page-table entries contain guest physical addresses, not native
		 * pointers. Above 4 GiB, their values can overlap the host image.
		 */
		if (PageTable(p))
			continue;
		/* A private copy of a protected file. It has no mapping either. */
		if (PageChecked(p) && !PageSlab(p) && !compound_head(p)->mapping)
			continue;
		if (PageSlab(p) || PageReserved(p) ||
		    (!compound_head(p)->mapping))
			bits[i >> 3] |= 1 << (i & 7);
	}
}

void kotux_root_mounted(int error)
{
	if (error)
		pr_err("Kotux disk resize failed (%d)\n", error);
	smp_store_release(&mounted, true);
}

/* All stop threads have disabled interrupts and switched to their own
 * guest stacks. No user instruction can straddle the snapshot. A bio can: its
 * task may sleep until a host thread has read, written or flushed for it. The
 * service waits for what has begun before it captures anything, and after a
 * restore the task asks for the same again. */
static int capture_cpu(void *arg)
{
	int cpu = smp_processor_id();
	int *woke = arg;

	saved_task[cpu] = current;
	if (ksetjmp(saved_regs[cpu])) {
		if (!cpu) {
			*woke = 1;
			kotux_woke();
		}
	} else if (cpu) {
		kotux_park_secondary();
	} else {
		if (num_online_cpus() > 1)
			kotux_wait_secondary(num_online_cpus() - 1);
		clock_at_save = host_monotonic_nanos();
		*woke = kotux_capture();
		if (num_online_cpus() > 1)
			kotux_release_secondary();
	}
	return 0;
}

/* Called before a program returns to user code. It holds no lock there, and no
 * part of a save needs a program. As for a stopped process, signals wait, but
 * SIGKILL works. If this returns true, look for signals before asking again.
 */
bool kotux_hold_program(void)
{
	/* The programs of the setup have to go on, because the save waits for them. */
	bool held = kotux_suspending() && !kotux_setting_up();

	while (kotux_suspending() && !kotux_setting_up() && !fatal_signal_pending(current))
		schedule_timeout_killable(HZ / 20);
	return held;
}

static int checkpoint_loop(void *unused)
{
	for (;;) {
		int woke = 0, ready;
		bool paused;

		schedule_timeout_interruptible(HZ / 10);
		if (!smp_load_acquire(&mounted))
			continue;
		if (kotux_setting_up()) {
			kotux_alive();
			continue;
		}
		if (!kotux_requested())
			continue;
		ksys_sync();
		/* The host still has to wait for storage. Sleep meanwhile, or
		 * every task with a timer or other work on this CPU waits too.
		 */
		while ((ready = kotux_after_sync()) < 0)
			schedule_timeout_interruptible(1);
		if (!ready)
			continue;
		paused = kotux_files_pause();
		stop_machine(capture_cpu, &woke, cpu_online_mask);
		if (paused)
			kotux_files_continue();
		kotux_unparked();
		if (woke) {
			struct timespec64 now = ns_to_timespec64(host_unix_nanos());
			do_settimeofday64(&now);
		}
	}
	return 0;
}

static int __init start_checkpoint(void)
{
	/* Zero if the host had no room at the fixed address. */
	pr_info("Kotux image offset %#lx%s\n", kotux_image_offset, kotux_image_note);
	return PTR_ERR_OR_ZERO(kthread_run(checkpoint_loop, NULL, "checkpoint"));
}
late_initcall(start_checkpoint);

/* Called with host interrupt injection serialized against capture. An
 * idle CPU needs a timer IRQ to re-evaluate its one-shot deadline. */
void kotux_wake_timers(void)
{
	int cpu;

	for_each_online_cpu(cpu)
		trigger_irq_on_cpu(TIMER_IRQ, cpu);
}

static void resume_cpu(void *arg)
{
	unsigned int other;
	long cpu = (long)arg;

	__set_current(saved_task[cpu]);
	user_setup_thread();
	if (!cpu) {
		user_init_IRQ();
		kotux_disk_rebind();
		kotux_relay_rebind();
		kotux_ports_rebind();
		kotux_console_rebind();
		kotux_terminal_rebind();
		kotux_net_rebind();
		timer_start_thread();
		kotux_wake_timers();
		for_each_online_cpu(other) {
			if (other && start_cpu_thread(other, resume_cpu, (void *)(long)other, NULL, 0))
				panic("Cannot restore CPU %u", other);
		}
	}
	klongjmp(saved_regs[cpu], 1);
}

/* Called from a fresh host thread, before the first per-CPU access. */
int kotux_resume_kernel(long slide)
{
	int cpu;
	for (cpu = 0; cpu < NR_CPUS; cpu++)
		__per_cpu_offset[cpu] -= slide;
	if (slide)
		kotux_moves++;
	kotux_clock_resume(clock_at_save);
	setup_current();
	return start_cpu_thread(0, resume_cpu, NULL, NULL, 0);
}
