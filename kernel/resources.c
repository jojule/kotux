// SPDX-License-Identifier: GPL-2.0-only
// One blocking stream consumed by the local init script. The reader lives
// outside the workload cgroup so it can always relax a previous restriction.
#include <linux/fs.h>
#include <linux/miscdevice.h>
#include <linux/sched/signal.h>
#include <linux/sched/stat.h>

extern unsigned int kotux_budget(unsigned int runnable, unsigned int *high_mib);

static atomic_t opened = ATOMIC_INIT(0);
static unsigned int last_cpus, last_high;
static char line[48];
static size_t length;

static int budget_open(struct inode *inode, struct file *file)
{
	if (atomic_xchg(&opened, 1))
		return -EBUSY;
	last_cpus = length = 0;
	return nonseekable_open(inode, file);
}

static int budget_close(struct inode *inode, struct file *file)
{
	atomic_set(&opened, 0);
	return 0;
}

static ssize_t budget_read(struct file *file, char __user *buf, size_t n, loff_t *pos)
{
	unsigned int cpus, high, running;

	if (!n)
		return 0;
	while (*pos >= length) {
		if (last_cpus) {
			schedule_timeout_interruptible(HZ / 2);
			if (signal_pending(current))
				return -ERESTARTSYS;
		}
		running = nr_running();
		cpus = kotux_budget(running ? running - 1 : 0, &high);
		cpus = min(cpus, num_online_cpus());
		if (cpus == last_cpus && high == last_high)
			continue;
		last_cpus = cpus;
		last_high = high;
		*pos = 0;
		length = scnprintf(line, sizeof(line), "0-%u %u\n", cpus - 1, high);
	}
	return simple_read_from_buffer(buf, n, pos, line, length);
}

static const struct file_operations budget_ops = {
	.open = budget_open, .release = budget_close, .read = budget_read,
};
static struct miscdevice budget_node = {
	.minor = MISC_DYNAMIC_MINOR, .name = "kotux-resources", .fops = &budget_ops, .mode = 0400,
};

static int __init budget_init(void)
{
	return misc_register(&budget_node);
}
late_initcall(budget_init);
