// SPDX-License-Identifier: GPL-2.0-only
// A cacheless view of Files. The app knows the URLs and permissions. No native
// file handles are embedded in the Linux image, including across suspend.
#include <linux/fs.h>
#include <linux/fs_context.h>
#include <linux/init.h>
#include <linux/mount.h>
#include <linux/namei.h>
#include <linux/slab.h>
#include <linux/uio.h>
#include <linux/wait.h>
#include "Files.h"
#include "Safe.h"

extern int kotux_files_submit(struct ios_request *, const char *, const void *);
extern int kotux_files_ready(void);
extern int kotux_files_collect(struct ios_reply *, void *);
extern unsigned int kotux_safe_roots(void);

static DEFINE_MUTEX(channel);
static DECLARE_WAIT_QUEUE_HEAD(responses);
static const struct inode_operations ios_inodes, ios_regular;
static const struct file_operations ios_dirs, ios_files;

void ios_files_wake(void)
{
	wake_up(&responses);
}

// One request at a time. The errors above zero are for the kernel itself.
#define FILES_NONE 1 // there is no host to ask
#define FILES_LOST 2 // the machine was saved before the reply, and the host has ended
static int exchange(const struct ios_request *req, const char *name,
		    struct ios_reply *reply, void *bytes)
{
	struct ios_request sent = *req;

	if (!kotux_files_submit(&sent, name, bytes))
		return FILES_NONE;
	// The interrupt may have been suppressed during a checkpoint.
	while (!kotux_files_ready())
		wait_event_timeout(responses, kotux_files_ready(), HZ / 2);
	if (kotux_files_collect(reply, bytes))
		return reply->error <= MAX_ERRNO ? -(int)reply->error : -EIO;
	return FILES_LOST;
}

// Before a save with protected files, wait for a request that the host is working on.
// A program could otherwise hear that its login was not saved although it was. Give up
// after a second, because a host that is stuck must not prevent the save.
bool kotux_files_pause(void)
{
	for (int i = 0; kotux_safe_roots() && i < HZ; i++) {
		if (mutex_trylock(&channel))
			return true;
		schedule_timeout_interruptible(1);
	}
	return false;
}

void kotux_files_continue(void)
{
	mutex_unlock(&channel);
}

static int request(struct dentry *entry, struct ios_request req,
		   struct ios_reply *reply, void *bytes)
{
	char *buf, *name;
	int err;

	buf = kmalloc(IOS_PATH_SIZE, GFP_KERNEL);
	if (!buf)
		return -ENOMEM;
	name = dentry_path_raw(entry, buf, IOS_PATH_SIZE);
	if (IS_ERR(name)) {
		err = PTR_ERR(name);
		goto out;
	}
	req.path_bytes = strlen(name);
	if (d_inode(entry) && !IS_ROOT(entry))
		req.inode = d_inode(entry)->i_ino;
retry:
	err = mutex_lock_interruptible(&channel);
	if (err)
		goto out;
	err = exchange(&req, name, reply, bytes);
	if (err > 0) {
		const bool none = err == FILES_NONE;

		err = -EIO;
		if (none && IS_ROOT(entry) && req.operation == IOS_LIST) {
			reply->count = 0;
			err = 0;
		}
	}
	mutex_unlock(&channel);
	// Protected files share the channel. A host that has them can say that it needs
	// time instead of blocking it.
	if (err == -EAGAIN && reply->reserved == KOTUX_SAFE_WAIT && kotux_safe_roots()) {
		schedule_timeout_interruptible(HZ / 10);
		if (!signal_pending(current))
			goto retry;
		err = -ERESTARTSYS;
	}
out:
	kfree(buf);
	return err;
}

static void refresh(struct inode *inode, const struct ios_reply *info)
{
	inode->i_mode = info->mode;
	inode_set_mtime_to_ts(inode, ns_to_timespec64(info->modified_ns));
	inode_set_atime_to_ts(inode, inode_get_mtime(inode));
	inode_set_ctime_to_ts(inode, inode_get_mtime(inode));
	i_size_write(inode, info->size);
	inode->i_blocks = DIV_ROUND_UP(info->size, 512);
}

static struct inode *ios_inode(struct super_block *sb, const struct ios_reply *info)
{
	struct inode *inode = new_inode(sb);
	if (inode) {
		inode->i_ino = info->inode;
		inode->i_op = S_ISDIR(info->mode) ? &ios_inodes : &ios_regular;
		inode->i_fop = S_ISDIR(info->mode) ? &ios_dirs : &ios_files;
		inode->i_uid = KUIDT_INIT(1000);
		inode->i_gid = KGIDT_INIT(1000);
		refresh(inode, info);
	}
	return inode;
}

static int revalidate(struct inode *dir, const struct qstr *name,
		      struct dentry *d, unsigned int flags)
{
	struct ios_reply info;
	int err;
	if (flags & LOOKUP_RCU)
		return -ECHILD;
	if (IS_ROOT(d))
		return 1;
	if (!d_inode(d))
		return 0;
	err = request(d, (struct ios_request){IOS_STAT}, &info, NULL);
	if (err == -ENOENT || err == -ESTALE)
		return 0;
	if (err)
		return err;
	if (info.inode != d_inode(d)->i_ino)
		return 0;
	refresh(d_inode(d), &info);
	return 1;
}

static struct dentry *lookup(struct inode *dir, struct dentry *d, unsigned int flags)
{
	struct ios_reply info;
	struct inode *inode = NULL;
	int err = request(d, (struct ios_request){IOS_STAT}, &info, NULL);
	if (!err) {
		inode = ios_inode(dir->i_sb, &info);
		if (!inode)
			return ERR_PTR(-ENOMEM);
	} else if (err != -ENOENT) {
		return ERR_PTR(err);
	}
	d_add(d, inode);
	return NULL;
}

static int ios_getattr(struct mnt_idmap *idmap, const struct path *path,
		       struct kstat *stat, u32 mask, unsigned int flags)
{
	struct inode *inode = d_inode(path->dentry);
	if (!IS_ROOT(path->dentry)) {
		int rc = revalidate(NULL, NULL, path->dentry, 0);
		if (rc <= 0)
			return rc ? rc : -ESTALE;
	}
	generic_fillattr(idmap, mask, inode, stat);
	return 0;
}

static int make_entry(struct inode *dir, struct dentry *d, int op)
{
	struct ios_reply info;
	struct inode *inode;
	int err = request(d, (struct ios_request){op}, &info, NULL);
	if (err)
		return err;
	inode = ios_inode(dir->i_sb, &info);
	if (!inode)
		return -ENOMEM;
	d_instantiate(d, inode);
	return 0;
}

static int ios_create(struct mnt_idmap *idmap, struct inode *dir, struct dentry *d,
		      umode_t mode, bool excl)
{
	return make_entry(dir, d, IOS_CREATE);
}

static struct dentry *ios_mkdir(struct mnt_idmap *idmap, struct inode *dir, struct dentry *d, umode_t mode)
{
	return ERR_PTR(make_entry(dir, d, IOS_MKDIR));
}

static int remove_entry(struct inode *dir, struct dentry *d)
{
	struct ios_reply info;
	return request(d, (struct ios_request){d_is_dir(d) ? IOS_RMDIR : IOS_UNLINK}, &info, NULL);
}

static int ios_rename(struct mnt_idmap *idmap, struct inode *dir, struct dentry *src,
		      struct inode *parent, struct dentry *dest, unsigned int flags)
{
	char *buf, *to;
	struct ios_reply info;
	int err;
	if (flags & ~RENAME_NOREPLACE)
		return -EINVAL;
	buf = kmalloc(IOS_PATH_SIZE, GFP_KERNEL);
	if (!buf)
		return -ENOMEM;
	to = dentry_path_raw(dest, buf, IOS_PATH_SIZE);
	err = IS_ERR(to) ? PTR_ERR(to) :
		request(src, (struct ios_request){IOS_RENAME, .count = strlen(to),
						 .flags = flags}, &info, to);
	kfree(buf);
	return err;
}

static int ios_setattr(struct mnt_idmap *idmap, struct dentry *d, struct iattr *attr)
{
	struct ios_reply info;
	int err = setattr_prepare(idmap, d, attr);
	if (err)
		return err;
	if (attr->ia_valid & (ATTR_UID | ATTR_GID | ATTR_MODE | ATTR_MTIME_SET | ATTR_ATIME_SET))
		return -EOPNOTSUPP;
	if (attr->ia_valid & ATTR_SIZE) {
		err = request(d, (struct ios_request){IOS_TRUNCATE, .offset = attr->ia_size}, &info, NULL);
		if (!err)
			refresh(d_inode(d), &info);
	}
	return err;
}

static int ios_iterate(struct file *file, struct dir_context *ctx)
{
	char *buf;
	int err = 0;
	if (!dir_emit_dots(file, ctx))
		return 0;
	buf = kmalloc(IOS_IO_SIZE, GFP_KERNEL);
	if (!buf)
		return -ENOMEM;
	for (;;) {
		struct ios_reply info;
		char *name = buf;
		err = request(file->f_path.dentry, (struct ios_request){
			IOS_LIST, .offset = ctx->pos - 2, .count = IOS_IO_SIZE}, &info, buf);
		if (err || !info.count)
			break;
		while (name < buf + info.count) {
			size_t left = buf + info.count - name;
			size_t n = strnlen(name, left);
			if (!n || n == left || n > NAME_MAX || memchr(name, '/', n)) {
				err = -EIO;
				goto out;
			}
			if (!dir_emit(ctx, name, n, ctx->pos + 1, DT_UNKNOWN))
				goto out;
			name += n + 1;
			ctx->pos++;
		}
	}
out:
	kfree(buf);
	return err;
}

static ssize_t ios_io(struct kiocb *iocb, struct iov_iter *iter)
{
	struct file *file = iocb->ki_filp;
	bool write = iov_iter_rw(iter) == WRITE;
	ssize_t done = 0;
	int err = 0;
	char *buf = kmalloc(IOS_IO_SIZE, GFP_KERNEL);
	if (!buf)
		return -ENOMEM;
	while (iov_iter_count(iter)) {
		struct ios_reply info;
		unsigned int n = min_t(size_t, iov_iter_count(iter), IOS_IO_SIZE);
		if (write && !copy_from_iter_full(buf, n, iter)) {
			err = -EFAULT;
			break;
		}
		err = request(file->f_path.dentry, (struct ios_request){
			write ? IOS_WRITE : IOS_READ, .offset = iocb->ki_pos,
			.count = n, .flags = !!(file->f_flags & O_APPEND)}, &info, buf);
		if (err || !info.count)
			break;
		if (!write && copy_to_iter(buf, info.count, iter) != info.count) {
			err = -EFAULT;
			break;
		}
		refresh(file_inode(file), &info);
		done += info.count;
		if (write && (file->f_flags & O_APPEND))
			iocb->ki_pos = info.size;
		else
			iocb->ki_pos += info.count;
		if (info.count < n)
			break;
	}
	kfree(buf);
	return done ? done : err;
}

static int ios_sync(struct file *file, loff_t start, loff_t end, int datasync)
{
	struct ios_reply info;
	return request(file->f_path.dentry, (struct ios_request){IOS_SYNC}, &info, NULL);
}

static const struct inode_operations ios_regular = {
	.getattr = ios_getattr, .setattr = ios_setattr,
};
static const struct inode_operations ios_inodes = {
	.lookup = lookup, .getattr = ios_getattr, .setattr = ios_setattr,
	.create = ios_create, .mkdir = ios_mkdir, .unlink = remove_entry,
	.rmdir = remove_entry, .rename = ios_rename,
};
static const struct file_operations ios_files = {
	.read_iter = ios_io, .write_iter = ios_io, .llseek = generic_file_llseek,
	.splice_read = copy_splice_read, .fsync = ios_sync,
};
static const struct file_operations ios_dirs = {
	.iterate_shared = ios_iterate, .llseek = generic_file_llseek, .fsync = noop_fsync,
};
static const struct dentry_operations ios_dentries = { .d_revalidate = revalidate };
static const struct super_operations ios_super = { .statfs = simple_statfs };

static int ios_fill(struct super_block *sb, struct fs_context *fc)
{
	struct ios_reply root = {.inode = 1, .mode = S_IFDIR | 0555};
	sb->s_magic = 0x696f7366;
	sb->s_op = &ios_super;
	set_default_d_op(sb, &ios_dentries);
	sb->s_maxbytes = MAX_LFS_FILESIZE;
	sb->s_root = d_make_root(ios_inode(sb, &root));
	return sb->s_root ? 0 : -ENOMEM;
}

static int ios_get_tree(struct fs_context *fc)
{
	return get_tree_nodev(fc, ios_fill);
}

static const struct fs_context_operations ios_context = { .get_tree = ios_get_tree };

static int ios_init_context(struct fs_context *fc)
{
	fc->ops = &ios_context;
	return 0;
}

static struct file_system_type ios_type = {
	.name = "iosfiles", .init_fs_context = ios_init_context, .kill_sb = kill_litter_super,
};

#include "safe.inc"

static int __init iosfs_init(void)
{
	if (kotux_safe_roots()) {
		int err = register_filesystem(&safe_type);

		if (err)
			return err;
	}
	return register_filesystem(&ios_type);
}
late_initcall(iosfs_init);
