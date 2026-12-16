// SPDX-License-Identifier: GPL-2.0-only
// A commit references a Linux shm fd, tightly packed XRGB and at most 16
// clipped rectangles. Read only their damaged spans before wl_buffer.release.
#include <linux/file.h>
#include <linux/version.h>
#if LINUX_VERSION_CODE < KERNEL_VERSION(6, 13, 0)
#define fd_file(descriptor) ((descriptor).file)
#endif
#include <linux/poll.h>
#include <linux/slab.h>
#include "display_size.h"
#include "display_frame.h"

extern int kotux_display_writable(void);
extern void kotux_display_post(const struct display_frame *);
extern void kotux_display_preferred(struct kotux_display_size *);
extern int kotux_display_event_read(struct kotux_display_event *);
static DECLARE_WAIT_QUEUE_HEAD(display_wait);
static DEFINE_MUTEX(display_lock);
static struct display_frame frames[2], *display_front;
static unsigned char *storage[2][KOTUX_DISPLAY_MAX_HEIGHT];
static bool display_opened;

static int display_open(struct inode *inode, struct file *file)
{
	int ret = 0;

	if (!mutex_trylock(&display_lock))
		return -EBUSY;
	if (display_opened)
		ret = -EBUSY;
	else
		display_opened = true;
	mutex_unlock(&display_lock);
	return ret;
}

static __poll_t display_poll(struct file *file, poll_table *wait)
{
	poll_wait(file, &display_wait, wait);
	return kotux_display_event_read(NULL) ? EPOLLIN | EPOLLRDNORM : 0;
}

static ssize_t display_read(struct file *file, char __user *data, size_t n, loff_t *off)
{
	struct kotux_display_size size;
	struct kotux_display_event event;

	if (n == sizeof(event)) {
		int ret = kotux_display_event_read(&event);

		if (ret <= 0)
			return ret ? -ECANCELED : -EAGAIN;
		return copy_to_user(data, &event, n) ? -EFAULT : n;
	}

	if (n != sizeof(size))
		return -EINVAL;
	kotux_display_preferred(&size);
	return copy_to_user(data, &size, n) ? -EFAULT : n;
}

// One span per row bounds work even for overlapping damage requests.
static int display_damage(struct display_frame *next, const struct display_commit *c)
{
	unsigned i, y;
	struct kotux_display_damage *d = &next->damage;

	memset(d, 0, sizeof(*d));
	d->size.width = c->width;
	d->size.height = c->height;
	d->kind = c->kind;
	if (c->kind > KOTUX_DESKTOP || (display_front && display_front->damage.kind != c->kind))
		return -EINVAL;
	for (i = 0; i < c->count; i++) {
		const typeof(c->rect[0]) *r = &c->rect[i];

		if (!r->w || !r->h || r->x >= c->width || r->y >= c->height ||
		    r->w > c->width - r->x || r->h > c->height - r->y)
			return -EINVAL;
		for (y = r->y; y < r->y + r->h; y++) {
			struct kotux_display_span *s = &d->row[y];

			s->left = s->right ? min_t(unsigned, s->left, r->x) : r->x;
			s->right = max_t(unsigned, s->right, r->x + r->w);
		}
	}
	if (!display_front || display_front->damage.size.width != c->width ||
	    display_front->damage.size.height != c->height) {
		for (y = 0; y < c->height; y++) {
			d->row[y].left = 0;
			d->row[y].right = c->width;
		}
	}
	return 0;
}

// Retain clean rows by reference. Build changed rows in the other allocation.
// Short reads and interrupted imports leave the published frame untouched.
static int display_import(struct display_frame *next, const struct display_commit *c, struct file *src)
{
	unsigned y, stride = c->width * 4;
	bool same_size = display_front && display_front->damage.size.width == c->width &&
			 display_front->damage.size.height == c->height;

	if (!(src->f_mode & FMODE_READ) || !S_ISREG(file_inode(src)->i_mode) ||
	    (loff_t)c->offset + stride * c->height > i_size_read(file_inode(src)))
		return -EINVAL;
	for (y = 0; y < c->height; y++) {
		struct kotux_display_span s = next->damage.row[y];
		unsigned char *old = display_front ? display_front->line[y] : NULL;
		unsigned slot = old == storage[0][y] ? 1 : 0;
		unsigned left = s.left * 4, right = s.right * 4;
		loff_t pos = (loff_t)c->offset + y * stride + left;
		unsigned char *dst;

		if (!right) {
			next->line[y] = old;
			continue;
		}
		dst = krealloc(storage[slot][y], stride, GFP_KERNEL);
		if (!dst)
			return -ENOMEM;
		storage[slot][y] = dst;
		if (kernel_read(src, dst + left, right - left, &pos) != right - left)
			return -EIO;
		/* A text edit can repaint every visible line. Keep unchanged
		 * rows by reference and omit them from the host transfer. */
		if (same_size && !memcmp(old + left, dst + left, right - left)) {
			next->damage.row[y] = (struct kotux_display_span){0};
			next->line[y] = old;
			continue;
		}
		if (left)
			memcpy(dst, old, left);
		if (right < stride)
			memcpy(dst + right, old + right, stride - right);
		next->line[y] = dst;
	}
	return 0;
}

static ssize_t display_write(struct file *file, const char __user *data, size_t n, loff_t *off)
{
	struct display_commit c;
	struct display_frame *next;
	struct fd src;
	int ret;

	if (n < offsetof(struct display_commit, rect) || n > sizeof(c))
		return -EINVAL;
	if (copy_from_user(&c, data, n))
		return -EFAULT;
	if (!kotux_display_valid(c.width, c.height) || c.count > ARRAY_SIZE(c.rect) ||
	    n != offsetof(struct display_commit, rect) + c.count * sizeof(c.rect[0]))
		return -EINVAL;
	ret = mutex_lock_interruptible(&display_lock);
	if (ret)
		return ret;
	if ((file->f_flags & O_NONBLOCK) && !kotux_display_writable()) {
		ret = -EAGAIN;
		goto out;
	}
	ret = wait_event_interruptible(display_wait, kotux_display_writable());
	if (ret)
		goto out;
	if (kotux_display_writable() < 0) {
		ret = -ECANCELED;
		goto out;
	}
	next = display_front == frames ? frames + 1 : frames;
	ret = display_damage(next, &c);
	if (ret)
		goto out;
	src = fdget(c.fd);
	if (!fd_file(src)) {
		ret = -EBADF;
		goto out;
	}
	ret = display_import(next, &c, fd_file(src));
	fdput(src);
	if (ret)
		goto out;
	display_front = next;
	kotux_display_post(next);
	ret = n;
out:
	mutex_unlock(&display_lock);
	return ret;
}

static int display_release(struct inode *inode, struct file *file)
{
	unsigned slot, y;

	mutex_lock(&display_lock);
	display_opened = false;
	display_front = NULL;
	kotux_display_post(NULL);
	for (slot = 0; slot < 2; slot++)
		for (y = 0; y < KOTUX_DISPLAY_MAX_HEIGHT; y++) {
			kfree(storage[slot][y]);
			storage[slot][y] = NULL;
		}
	memset(frames, 0, sizeof(frames));
	mutex_unlock(&display_lock);
	return 0;
}

static const struct file_operations display_ops = {
	.open = display_open, .read = display_read, .poll = display_poll,
	.write = display_write, .release = display_release,
};
static struct miscdevice display_node = {
	.minor = MISC_DYNAMIC_MINOR, .name = "kotux-display", .fops = &display_ops, .mode = 0600,
};
