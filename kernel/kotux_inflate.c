// SPDX-License-Identifier: GPL-2.0-only
/*
 * /dev/kotux-inflate decodes zlib streams with Linux's own inflater. The kernel
 * runs natively, so this can be faster than a library in the guest. Programs
 * that find no device, or get an error, use their library as before.
 */
#include <linux/fs.h>
#include <linux/miscdevice.h>
#include <linux/sched/signal.h>
#include <linux/slab.h>
#include <linux/uaccess.h>
#include <linux/zlib.h>
#include "kotux_inflate.h"

#define CHUNK 65536U

/* See persist.c. */
extern unsigned long kotux_moves;

/* Each open file has its own decoder, so that a caller whose memory is slow to
 * read holds up nobody else. Kernel memory can't be swapped, so limit them. */
static atomic_t room = ATOMIC_INIT(32);
struct decoder {
	struct mutex lock;
	void *workspace;
	u8 *input, *output;
};

static void dispose(struct decoder *d)
{
	if (d) {
		kfree(d->input);
		kfree(d->output);
		kfree(d->workspace);
		kfree(d);
	}
	atomic_inc(&room);
}

static int inflate_open(struct inode *inode, struct file *file)
{
	const gfp_t gfp = GFP_KERNEL_ACCOUNT | __GFP_NOWARN;
	struct decoder *d;

	if (atomic_dec_if_positive(&room) < 0)
		return -EBUSY;
	d = kzalloc(sizeof(*d), gfp);
	if (d) {
		mutex_init(&d->lock);
		d->input = kmalloc(CHUNK, gfp);
		d->output = kmalloc(CHUNK, gfp);
		d->workspace = kmalloc(zlib_inflate_workspacesize(), gfp);
		if (d->input && d->output && d->workspace) {
			file->private_data = d;
			return nonseekable_open(inode, file);
		}
	}
	dispose(d);
	return -ENOMEM;
}

static int inflate_release(struct inode *inode, struct file *file)
{
	dispose(file->private_data);
	return 0;
}

static int decode(struct decoder *d, struct kotux_inflate *r, unsigned long moves)
{
	z_stream z = { .workspace = d->workspace };
	u32 loaded = 0, produced = 0;
	int status;

	if (zlib_inflateInit(&z) != Z_OK)
		return -EINVAL;
	do {
		u32 space, n;

		if (!z.avail_in && loaded < r->length) {
			/* Callers may not know where the stream ends. So never
			 * read much more than it has used so far. */
			n = min3(CHUNK, r->length - loaded, max(loaded, 4096U));
			if (copy_from_user(d->input, u64_to_user_ptr(r->src + loaded), n))
				return -EFAULT;
			z.next_in = d->input;
			z.avail_in = n;
			loaded += n;
		}
		/* Offer one byte more than fits. It shows whether the stream
		 * goes on, and lets zlib finish one that fits exactly. */
		space = min(CHUNK, r->capacity - produced + 1);
		z.next_out = d->output;
		z.avail_out = space;
		/* A restore that moved the kernel has changed whatever looked
		 * like an address. zlib doesn't check its own tables again. */
		if (moves != READ_ONCE(kotux_moves))
			return -EAGAIN;
		status = zlib_inflate(&z, Z_NO_FLUSH);
		if (status != Z_OK && status != Z_STREAM_END)
			return status == Z_NEED_DICT ? -EOPNOTSUPP : -EBADMSG;
		n = space - z.avail_out;
		if (n > r->capacity - produced)
			return -ENOSPC;
		if (n && copy_to_user(u64_to_user_ptr(r->dst + produced), d->output, n))
			return -EFAULT;
		produced += n;
		cond_resched();
		if (fatal_signal_pending(current))
			return -EINTR;
	} while (status != Z_STREAM_END);
	r->consumed = loaded - z.avail_in;
	r->produced = produced;
	r->adler = z.adler;
	return 0;
}

static long inflate_ioctl(struct file *file, unsigned int cmd, unsigned long arg)
{
	const unsigned long moves = READ_ONCE(kotux_moves);
	struct decoder *d = file->private_data;
	void __user *p = (void __user *)arg;
	struct kotux_inflate r;
	int err;

	if (cmd != KOTUX_INFLATE)
		return -ENOTTY;
	if (copy_from_user(&r, p, sizeof(r)))
		return -EFAULT;
	if (r.flags || !r.length || r.length > KOTUX_INFLATE_MAX ||
	    r.capacity > KOTUX_INFLATE_MAX)
		return -EINVAL;
	if (!access_ok(u64_to_user_ptr(r.src), r.length) ||
	    !access_ok(u64_to_user_ptr(r.dst), r.capacity))
		return -EFAULT;
	if (r.src < r.dst + r.capacity && r.dst < r.src + r.length)
		return -EINVAL;
	if (mutex_lock_killable(&d->lock))
		return -EINTR;
	err = decode(d, &r, moves);
	mutex_unlock(&d->lock);
	if (!err && copy_to_user(p, &r, sizeof(r)))
		err = -EFAULT;
	if (!err && moves != READ_ONCE(kotux_moves))
		err = -EAGAIN;
	return err;
}

static const struct file_operations inflate_fops = {
	.owner = THIS_MODULE,
	.open = inflate_open,
	.release = inflate_release,
	.unlocked_ioctl = inflate_ioctl,
};
static struct miscdevice inflate_device = {
	.minor = MISC_DYNAMIC_MINOR,
	.name = "kotux-inflate",
	.fops = &inflate_fops,
	.mode = 0666,
};
builtin_misc_device(inflate_device);
