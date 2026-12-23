// SPDX-License-Identifier: GPL-2.0-only
// Local virtual terminals. Keep printk and the rescue shell on tty1.
#include <linux/interrupt.h>
#include <linux/miscdevice.h>
#include <linux/reboot.h>
#include <linux/tty.h>
#include <linux/tty_flip.h>
#include <linux/uaccess.h>
#include <linux/workqueue.h>

#include "display.inc"
#ifdef CONFIG_ISH_VIRTUAL_DEVICES
#include "virtual.inc"
#endif

#define LOCAL_IRQ 4
#define SLOTS 18 /* KOTUX_CHANNELS. j-r are dev-only argv launches. */
static char login_profile;
extern void kotux_login_profile(int);
enum { OPEN = 1, CLOSE = 2, RESIZE = 4, DRAINED = 8, ROOT = 16 };
extern int kotux_terminal_events(int, unsigned short *, unsigned short *);
extern int kotux_terminal_pull(int, void *, int);
extern int kotux_terminal_push(int, const void *, int);
extern void kotux_terminal_status(int, int, int);

extern int kotux_launch_arguments(int, void *);
static char arguments[SLOTS][8192], *next_argument;
static int lengths[SLOTS], remaining;
static DEFINE_MUTEX(launch_mutex);

static struct tty_port ports[SLOTS];
static struct winsize sizes[SLOTS];
static unsigned long sessions, launches, closing, root_sessions;
static DECLARE_WAIT_QUEUE_HEAD(launch_wait);
static void pump(struct work_struct *);
static DECLARE_DELAYED_WORK(transfer, pump);

static int local_open(struct tty_struct *tty, struct file *file)
{
	int slot = tty->index;
	int ret = tty_port_open(ports + slot, tty, file);
	if (!ret) {
		tty_do_resize(tty, sizes + slot);
		schedule_delayed_work(&transfer, 0);
	}
	return ret;
}
static void local_close(struct tty_struct *tty, struct file *file)
{
	tty_port_close(ports + tty->index, tty, file);
}
static void local_hangup(struct tty_struct *tty)
{
	tty_port_hangup(ports + tty->index);
}
static int local_write(struct tty_struct *tty, const unsigned char *bytes, int count)
{
	return kotux_terminal_push(tty->index, bytes, count);
}
static unsigned int local_room(struct tty_struct *tty)
{
	return kotux_terminal_push(tty->index, NULL, 0);
}
static const struct tty_operations local_ops = {
	.open = local_open, .close = local_close, .hangup = local_hangup,
	.write = local_write, .write_room = local_room,
};
static const struct tty_port_operations port_ops = {};

static void pump(struct work_struct *work)
{
	int i;
	wake_up_interruptible(&display_wait);
#ifdef CONFIG_ISH_VIRTUAL_DEVICES
	kotux_device_pump();
#endif
	for (i = 0; i < SLOTS; ++i) {
		struct tty_port *port = ports + i;
		struct tty_struct *tty;
		struct winsize ws = {};
		int flags = kotux_terminal_events(i, &ws.ws_col, &ws.ws_row);
		if (flags & RESIZE)
			sizes[i] = ws;
		if (flags & OPEN) {
			lengths[i] = kotux_launch_arguments(i, arguments[i]);
			assign_bit(i, &root_sessions, flags & ROOT);
			set_bit(i, &sessions);
			/* Everything above must be visible to read_launch() when it
			 * finds the bit. */
			smp_mb__before_atomic();
			set_bit(i, &launches);
			wake_up_interruptible(&launch_wait);
		}
		if (flags & CLOSE)
			set_bit(i, &closing);
		if (!test_bit(i, &sessions))
			continue;
		tty = tty_port_tty_get(port);
		if (!tty)
			continue;
		if (test_bit(i, &closing)) {
			tty_vhangup(tty);
		} else {
			int sent = 0;
			if (flags & RESIZE)
				tty_do_resize(tty, &ws);
			if (flags & DRAINED)
				tty_wakeup(tty);
			while (sent < 8192) {
				unsigned char buf[512];
				int room = tty_buffer_request_room(port, sizeof(buf));
				int n;
				if (!room)
					break;
				n = kotux_terminal_pull(i, buf, room);
				if (!n)
					break;
				tty_insert_flip_string(port, buf, n);
				sent += n;
			}
			if (sent)
				tty_flip_buffer_push(port);
			if (sent >= 8192 || !tty_buffer_space_avail(port))
				schedule_delayed_work(&transfer, 1);
		}
		tty_kref_put(tty);
	}
}
extern void ios_files_wake(void);
static irqreturn_t local_irq(int irq, void *arg)
{
	ios_files_wake();
	schedule_delayed_work(&transfer, 0);
	return IRQ_HANDLED;
}

// After a process restart, the restored Linux sessions are authoritative.
// No native pointers or descriptor numbers need fixing up.
void kotux_terminal_rebind(void)
{
	int i;
	kotux_login_profile(login_profile);
#ifdef CONFIG_ISH_VIRTUAL_DEVICES
	kotux_device_rebind();
#endif
	if (display_front)
		kotux_display_post(display_front);
	for (i = 0; i < SLOTS; ++i)
		kotux_terminal_status(i, test_bit(i, &sessions), test_bit(i, &root_sessions));
}

// PID 1 reads a build-matched script even on disks from older versions.
static const unsigned char script[] = {
#include "local_init.h"
};
static ssize_t read_script(struct file *f, char __user *buf, size_t n, loff_t *pos)
{
	return simple_read_from_buffer(buf, n, pos, script, sizeof(script));
}
static ssize_t read_launch(struct file *f, char __user *buf, size_t n, loff_t *pos)
{
	int i, ret;
	if (!n)
		return 0;
	if (remaining) {
		size_t amount = min_t(size_t, n, remaining);
		if (copy_to_user(buf, next_argument, amount))
			return -EFAULT;
		next_argument += amount;
		remaining -= amount;
		return amount;
	}
	for (;;) {
		ret = wait_event_interruptible(launch_wait, READ_ONCE(launches));
		if (ret)
			return ret;
		i = find_first_bit(&launches, SLOTS);
		if (i < SLOTS && test_and_clear_bit(i, &launches)) {
			/* Lowercase selectors carry a NUL-delimited argv for dev. */
			char request = (test_bit(i, &root_sessions) ? 'A' : '0') + i;
			if (lengths[i]) {
				next_argument = arguments[i];
				remaining = lengths[i];
				request = 'a' + i;
			}
			return put_user(request, buf) ? -EFAULT : 1;
		}
	}
}
static ssize_t next_slot(struct file *f, char __user *buf, size_t n, loff_t *pos)
{
	ssize_t ret;
	if (mutex_lock_interruptible(&launch_mutex))
		return -ERESTARTSYS;
	ret = read_launch(f, buf, n, pos);
	mutex_unlock(&launch_mutex);
	return ret;
}
static ssize_t end_slot(struct file *f, const char __user *buf, size_t n, loff_t *pos)
{
	char slot;
	int i;
	if (n != 1 || get_user(slot, buf))
		return -EINVAL;
	/* The root-only supervisor has synced the disk. Cloud images do
	 * not require a particular init system or BusyBox for shutdown. */
	if (slot == 'H' && capable(CAP_SYS_BOOT)) {
		kernel_power_off();
		return 1;
	}
	/* Only the init supervisor can write this device. Persist its
	 * selection with the guest so a restore never reprobes by name. */
	if ((slot == 'G' || slot == 'T') && capable(CAP_SYS_ADMIN)) {
		login_profile = slot;
		kotux_login_profile(slot);
		return 1;
	}
	if (slot >= 'j' && slot <= 'r')
		i = slot - 'a';
	else if (slot >= '0' && slot <= '8')
		i = slot - '0';
	else
		return -EINVAL;
	if ((unsigned)i >= SLOTS)
		return -EINVAL;
	clear_bit(i, &sessions);
	clear_bit(i, &closing);
	clear_bit(i, &root_sessions);
	kotux_terminal_status(i, 0, 0);
	return 1;
}
static const struct file_operations init_ops = { .read = read_script };
static const struct file_operations launch_ops = { .read = next_slot, .write = end_slot };
static struct miscdevice init_node = {
	.minor = MISC_DYNAMIC_MINOR, .name = "kotux-init", .fops = &init_ops, .mode = 0400,
};
static struct miscdevice launch_node = {
	.minor = MISC_DYNAMIC_MINOR, .name = "kotux-launch", .fops = &launch_ops, .mode = 0600,
};

static int __init local_init(void)
{
	int i, ret;
	struct tty_driver *driver = tty_alloc_driver(SLOTS, TTY_DRIVER_REAL_RAW |
							 TTY_DRIVER_RESET_TERMIOS);
	if (IS_ERR(driver))
		return PTR_ERR(driver);
	driver->driver_name = "kotux";
	driver->name = "ttyP";
	driver->type = TTY_DRIVER_TYPE_SERIAL;
	driver->init_termios = tty_std_termios;
	tty_set_operations(driver, &local_ops);
	for (i = 0; i < SLOTS; ++i) {
		tty_port_init(ports + i);
		ports[i].ops = &port_ops;
		tty_port_link_device(ports + i, driver, i);
	}
	ret = tty_register_driver(driver);
	if (!ret)
		ret = misc_register(&init_node);
	if (!ret)
		ret = misc_register(&launch_node);
	if (!ret)
		ret = misc_register(&display_node);
	if (!ret)
		ret = request_irq(LOCAL_IRQ, local_irq, 0, "kotux-tty", ports);
	return ret;
}
late_initcall(local_init);
