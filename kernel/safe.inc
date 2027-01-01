// SPDX-License-Identifier: GPL-2.0-only
// Included by iosfs.c. Protected files live on the host and never on the Linux
// disk. A mount covers one directory. Either all of it is on the host, or only
// the names that match the host's rules are, and everything else is passed on to
// the ext4 directory underneath. Nothing ever moves from one side to the other.
//
// The guard at the end keeps the protected names off the disk, whichever mount,
// namespace or open directory somebody uses. See docs/protected-files.md.
#include <linux/backing-file.h>
#include <linux/bitfield.h>
#include <linux/fs_stack.h>
#include <linux/fs_struct.h>
#include <linux/magic.h>
#include <linux/sched/signal.h>
#include <linux/statfs.h>
#include <linux/task_work.h>
#include <linux/xattr.h>
#include "Safe.h"
#include "safe_rules.inc"
#include "safe_origin.inc"

struct safe_mount {
	struct path lower;           // on ext4, without the mounts on top of it
	// Held for writing in a rename, until the dentry here has followed, and for reading
	// while a request depends on a path. Otherwise that could be wrong for a moment
	// for everything below a directory that is being renamed.
	struct rw_semaphore renames;
	struct list_head guards;
	unsigned int id, kind, rule_bytes;
	kuid_t uid;
	kgid_t gid;
	char *rules;
	u64 capacity;
	bool ready;                  // everything has worked
};

extern unsigned int kotux_safe_roots(void);
static struct file_system_type safe_type;
static const struct inode_operations plain_directory, plain_regular, plain_symlink;
static const struct inode_operations host_directory, host_regular, host_symlink;
static const struct file_operations plain_dirs, plain_files, host_dirs, host_files;

// Saved with the guest, then advanced before a vCPU goes on. A file that was open
// in the previous host process must not get access again by accident, so each handle
// carries the epoch of its time. Inodes stay, and with them locks, watches and mounts.
#define SAFE_EPOCH GENMASK_ULL(62, 40)
#define SAFE_WRITTEN 63 // not a part of the handle, the bit is only in the open file
static u64 safe_epoch = 1;
void kotux_safe_resume_epoch(void)
{
	safe_epoch = FIELD_GET(SAFE_EPOCH, FIELD_PREP(SAFE_EPOCH, safe_epoch + 1)) ?: 1;
}

static u64 safe_handle(void)
{
	static atomic64_t handles = ATOMIC64_INIT(0);

	return FIELD_PREP(SAFE_EPOCH, safe_epoch) |
		(atomic64_inc_return(&handles) & GENMASK_ULL(39, 0));
}

static bool safe_stale(u64 handle)
{
	return handle && FIELD_GET(SAFE_EPOCH, handle) != safe_epoch;
}

static struct safe_mount *safe_state(const struct super_block *sb)
{
	return sb->s_fs_info;
}

static bool reserved_name(const struct safe_mount *state, const char *name, size_t len)
{
	return state->kind == KOTUX_SAFE_TREE ||
		safe_matches(state->rules, state->rule_bytes, name, len);
}

// Entries on ext4 have the dentry underneath. The root of a tree has none, even
// if it covers a directory.
static struct dentry *plain(const struct dentry *d)
{
	return d->d_fsdata;
}

static struct path lower_path(const struct dentry *d)
{
	return (struct path){ .mnt = safe_state(d->d_sb)->lower.mnt, .dentry = plain(d) };
}

// ---- Requests to the host

static void safe_exited(u64 serial)
{
	struct kotux_safe_origin origin = {.version = KOTUX_SAFE_V3, .identity = serial};
	struct ios_request req = {
		KOTUX_SAFE_EXIT, .path_bytes = sizeof(origin), .flags = KOTUX_SAFE_REQUEST,
	};
	struct ios_reply reply;

	if (!serial)
		return;
	mutex_lock(&channel);
	exchange(&req, (char *)&origin, &reply, NULL);
	mutex_unlock(&channel);
}

static void safe_reap(struct work_struct *work)
{
	struct safe_identity *slot;
	bool more = false;

	for (slot = identities; slot < identities + ARRAY_SIZE(identities); slot++) {
		u64 serial = 0;

		mutex_lock(&identity_lock);
		if (slot->group) {
			if (safe_ended(slot))
				serial = safe_forget(slot);
			else
				more = true;
		}
		mutex_unlock(&identity_lock);
		safe_exited(serial);
	}
	if (more)
		schedule_delayed_work(&safe_reaper, SAFE_REAP_DELAY);
}

static void safe_pause(struct callback_head *work)
{
	kfree(work);
	schedule_timeout_killable(HZ / 10);
}

// The owner may take a minute to answer. Don't hold the locks of a directory for so
// long, or nobody can use the other files in it. Nothing has happened yet, so leave
// the system call, wait there and run it again.
static int safe_restart(void)
{
	struct callback_head *work = kmalloc(sizeof(*work), GFP_KERNEL);

	if (!work)
		return -ENOMEM;
	init_task_work(work, safe_pause);
	if (task_work_add(current, work, TWA_RESUME)) {
		kfree(work);
		return -EACCES;
	}
	return restart_syscall();
}

static bool changes_names(unsigned int op)
{
	return op == IOS_CREATE || op == IOS_MKDIR || op == IOS_UNLINK || op == IOS_RMDIR ||
		op == IOS_RENAME || op == KOTUX_SAFE_LINK || op == KOTUX_SAFE_NODE;
}

// Nobody can tell whether the host has done it if the reply got lost in a suspend. A second
// time could undo what another disk has changed since. An open file needs no such care,
// because its handle is stale by then.
static bool happens_once(unsigned int op, u64 handle)
{
	return changes_names(op) || (!handle && (op == IOS_TRUNCATE ||
		op == KOTUX_SAFE_MODE || op == KOTUX_SAFE_TIME));
}

// Linux has locked a directory, or the file that somebody else may want to replace.
static bool holds_lock(unsigned int op)
{
	return changes_names(op) || op == IOS_STAT || op == IOS_LIST || op == IOS_TRUNCATE ||
		op == KOTUX_SAFE_MODE || op == KOTUX_SAFE_TIME;
}

// Never trust the shape of a reply. There are no devices and no special bits.
static bool safe_valid(const struct ios_reply *reply)
{
	const umode_t type = reply->mode & S_IFMT;

	return reply->inode > 1 && reply->size <= MAX_LFS_FILESIZE &&
		(type == S_IFREG || type == S_IFDIR || type == S_IFLNK || type == S_IFSOCK ||
		 type == S_IFIFO) && !(reply->mode & (S_ISUID | S_ISGID | S_ISVTX));
}

static void host_refresh(struct inode *inode, const struct ios_reply *info)
{
	umode_t mode = info->mode & (S_IFMT | 0777);

	// Protected names in a directory are data, never programs. A whole tree keeps
	// the bits, and its mount doesn't execute anything.
	if (safe_state(inode->i_sb)->kind == KOTUX_SAFE_NAMES)
		mode &= ~0111;
	spin_lock(&inode->i_lock);
	inode->i_mode = mode;
	inode_set_mtime_to_ts(inode, ns_to_timespec64(info->modified_ns));
	inode_set_atime_to_ts(inode, inode_get_mtime(inode));
	inode_set_ctime_to_ts(inode, inode_get_mtime(inode));
	i_size_write(inode, info->size);
	inode->i_blocks = DIV_ROUND_UP(info->size, 512);
	set_nlink(inode, info->mode >> 16);
	spin_unlock(&inode->i_lock);
}

// The host numbers what is in the directory. The directory itself has no number.
static u64 host_number(const struct dentry *d)
{
	return IS_ROOT(d) ? 0 : d_inode(d)->i_ino;
}

static bool host_same(const struct dentry *d, const struct ios_reply *info)
{
	const struct inode *inode = d_inode(d);

	return inode && !inode->i_private && (IS_ROOT(d) || info->inode == inode->i_ino) &&
		!((info->mode ^ inode->i_mode) & S_IFMT);
}

// For the kernel itself, in flags. A file that this open() has created must not stay
// behind when a signal ends it, or a second attempt finds it. So don't let one
// interrupt such an open. The other one is for a read that holds a lock.
#define SAFE_CREATED 0x40000000U
#define SAFE_LEAVES 0x20000000U

static int safe_request(struct dentry *d, u64 handle, struct ios_request req,
			struct ios_reply *reply, void *bytes)
{
	const bool leaves = holds_lock(req.operation) || (req.flags & SAFE_LEAVES);
	const bool patient = (req.flags & SAFE_CREATED) || req.operation == IOS_SYNC;
	const bool waits = req.operation != IOS_SYNC || (handle && !(req.flags & KOTUX_SAFE_CLOSE));
	// None of these waits in here for long. The two operations with a second path
	// have the lock already.
	const bool named = holds_lock(req.operation) && req.operation != IOS_RENAME &&
		req.operation != KOTUX_SAFE_LINK;
	struct rw_semaphore *renames = &safe_state(d->d_sb)->renames;
	struct kotux_safe_origin origin = {
		.version = KOTUX_SAFE_V3, .mount_id = safe_state(d->d_sb)->id, .handle = handle,
	};
	const bool object = req.operation != KOTUX_SAFE_HELLO && req.operation != IOS_LIST;
	// access() looks up a path with other credentials, and that needs the targets of links.
	const bool lookup = req.operation == IOS_STAT ||
		(req.operation == IOS_READ && !handle && current_cred() != current_real_cred());
	u64 forgotten = 0;
	char *buf, *name;
	int err;

	buf = kmalloc(IOS_PATH_SIZE, GFP_KERNEL);
	if (!buf)
		return -ENOMEM;
	if (named)
		down_read(renames);
	name = dentry_path_raw(d, buf, IOS_PATH_SIZE);
	if (IS_ERR(name)) {
		err = PTR_ERR(name);
		goto out;
	}
	req.path_bytes = strlen(name) + sizeof(origin);
	err = -ENAMETOOLONG;
	if (name - buf < sizeof(origin))
		goto out;
	// The children of a program that close its files must not push others out of the
	// table of processes.
	err = safe_origin(&origin, !lookup && (req.operation != IOS_SYNC ||
					       !(req.flags & KOTUX_SAFE_CLOSE)), &forgotten);
	safe_exited(forgotten);
	if (err)
		goto out;
	name -= sizeof(origin);
	memcpy(name, &origin, sizeof(origin));
	req.flags = (req.flags & ~(SAFE_CREATED | SAFE_LEAVES)) | KOTUX_SAFE_REQUEST;

	for (;;) {
		// Others keep the channel only for a moment. A signal must not end this, or
		// programs would get errors and half of what they read or write.
		err = -EINTR;
		if (mutex_lock_killable(&channel))
			goto out;
		// The machine can have been suspended at any time before this. The host
		// doesn't know the handles of that time any more.
		err = safe_stale(handle) ? -ESTALE : exchange(&req, name, reply, bytes);
		if (!err && (reply->reserved != KOTUX_SAFE_V3 ||
			     (object && !(IS_ROOT(d) ? S_ISDIR(reply->mode) && reply->size <= MAX_LFS_FILESIZE :
					  safe_valid(reply)))))
			err = -EPROTO;
		// Before somebody else gets a newer reply.
		if (!err && object && host_same(d, reply))
			host_refresh(d_inode(d), reply);
		mutex_unlock(&channel);
		// The machine was saved before the reply came. Ask the new host, unless the
		// old one can have done something that must not be done twice.
		if (err == FILES_LOST && !happens_once(req.operation, handle))
			continue;
		// The numbers above are for the kernel itself.
		if (err > 0 || err < -EHWPOISON)
			err = -EIO;
		if (err != -EAGAIN || reply->reserved != KOTUX_SAFE_WAIT || reply->count)
			break;
		if (!waits) {
			err = -EIO;
			break;
		}
		if (leaves) {
			err = safe_restart();
			break;
		}
		// Nothing has happened yet, so start over after a signal.
		err = -ERESTARTSYS;
		if (patient)
			schedule_timeout_killable(HZ / 10);
		else
			schedule_timeout_interruptible(HZ / 10);
		if (patient ? fatal_signal_pending(current) : signal_pending(current))
			break;
	}
out:
	if (named)
		up_read(renames);
	kfree(buf);
	return err;
}

// ---- Files on the host

static int host_test(struct inode *inode, void *data)
{
	const struct ios_reply *info = data;

	return !inode->i_private && inode->i_ino == info->inode &&
		!((inode->i_mode ^ info->mode) & S_IFMT);
}

static int host_set(struct inode *inode, void *data)
{
	const struct ios_reply *info = data;

	inode->i_ino = info->inode;
	inode->i_mode = info->mode & S_IFMT; // for host_test() until the rest is there
	return 0;
}

static struct inode *host_inode(struct super_block *sb, struct ios_reply *info)
{
	struct inode *inode;

	if (safe_state(sb)->kind == KOTUX_SAFE_NAMES && !S_ISREG(info->mode))
		return ERR_PTR(-EPROTO);
	inode = iget5_locked(sb, info->inode, host_test, host_set, info);
	if (!inode)
		return ERR_PTR(-ENOMEM);
	if (inode_state_read_once(inode) & I_NEW) {
		inode->i_uid = safe_state(sb)->uid;
		inode->i_gid = safe_state(sb)->gid;
		// Programs take this as the best size for a read or write.
		inode->i_blkbits = ilog2(IOS_IO_SIZE);
		host_refresh(inode, info);
		inode->i_op = &host_regular;
		if (S_ISDIR(info->mode)) {
			inode->i_op = &host_directory;
			inode->i_fop = &host_dirs;
		} else if (S_ISREG(info->mode)) {
			inode->i_fop = &host_files;
		} else if (S_ISLNK(info->mode)) {
			inode->i_op = &host_symlink;
		} else {
			init_special_inode(inode, inode->i_mode, 0);
		}
		unlock_new_inode(inode);
	}
	return inode;
}

static int host_revalidate(struct dentry *d)
{
	struct ios_reply info;
	int err;

	if (!d_inode(d))
		return 0;
	// By name, without an inode.
	err = safe_request(d, 0, (struct ios_request){IOS_STAT}, &info, NULL);
	if (err && err != -ENOENT)
		return err;
	return !err && host_same(d, &info);
}

static struct dentry *host_lookup(struct inode *dir, struct dentry *d)
{
	struct ios_reply info;
	struct inode *inode = NULL;
	int err;

	if (d->d_name.len > NAME_MAX)
		return ERR_PTR(-ENAMETOOLONG);
	err = safe_request(d, 0, (struct ios_request){IOS_STAT}, &info, NULL);
	if (!err)
		inode = host_inode(dir->i_sb, &info);
	else if (err != -ENOENT)
		return ERR_PTR(err);
	// Don't keep a missing name, because nobody could rely on it. And if somebody else
	// looked it up while a program creates it, the new file would lose its path.
	return inode ? d_splice_alias(inode, d) : NULL;
}

// Requests for an object that is known, also by an open file or a name that is gone.
static int host_change_with(struct dentry *d, u64 handle, struct ios_request req, void *bytes)
{
	struct ios_reply info;
	int err;

	req.inode = host_number(d);
	err = safe_request(d, handle, req, &info, bytes);
	return err ? err : host_same(d, &info) ? 0 : -EPROTO;
}

static int host_change(struct dentry *d, u64 handle, struct ios_request req)
{
	return host_change_with(d, handle, req, NULL);
}

static void host_lost_name(struct inode *inode, bool all)
{
	spin_lock(&inode->i_lock);
	if (inode->i_nlink) {
		if (all)
			clear_nlink(inode);
		else
			drop_nlink(inode);
	}
	spin_unlock(&inode->i_lock);
}

static int host_getattr(struct mnt_idmap *idmap, const struct path *path,
			struct kstat *stat, u32 mask, unsigned int flags)
{
	struct dentry *d = path->dentry;
	int err = host_change(d, 0, (struct ios_request){IOS_STAT});

	// The host forgets what has no name and no handle. Somebody can still be in a
	// directory that is gone.
	if (err == -ESTALE && !IS_ROOT(d) && d_unhashed(d)) {
		host_lost_name(d_inode(d), true);
		err = 0;
	}
	if (err)
		return err;
	generic_fillattr(idmap, mask, d_inode(d), stat);
	return 0;
}

static u64 file_handle(const struct file *file)
{
	return (unsigned long)file->private_data & ~BIT(SAFE_WRITTEN);
}

static int host_setattr(struct mnt_idmap *idmap, struct dentry *d, struct iattr *attr)
{
	// open() with O_TRUNC needs the permission to write, but not a file that is open for it.
	const u64 handle = attr->ia_valid & ATTR_FILE && attr->ia_file->f_mode & FMODE_WRITE ?
		file_handle(attr->ia_file) : 0;
	const struct inode *inode = d_inode(d);
	int err = setattr_prepare(idmap, d, attr);

	if (err)
		return err;
	// Programs that copy files set the owner that it has already.
	if (((attr->ia_valid & ATTR_UID) &&
	     !vfsuid_eq_kuid(attr->ia_vfsuid, inode->i_uid)) ||
	    ((attr->ia_valid & ATTR_GID) &&
	     !vfsgid_eq_kgid(attr->ia_vfsgid, inode->i_gid)))
		return -EPERM;
	if ((attr->ia_valid & ATTR_MODE) && !(attr->ia_valid & (ATTR_KILL_SUID | ATTR_KILL_SGID))) {
		if (attr->ia_mode & (S_ISUID | S_ISGID | S_ISVTX))
			return -EPERM;
		err = host_change(d, handle, (struct ios_request){
			KOTUX_SAFE_MODE, .flags = attr->ia_mode & 0777});
	}
	if (!err && (attr->ia_valid & ATTR_SIZE))
		err = host_change(d, handle, (struct ios_request){
			IOS_TRUNCATE, .offset = attr->ia_size});
	// There is no time of the last access. A change of the size sets the other one.
	else if (!err && (attr->ia_valid & ATTR_MTIME)) {
		const s64 ns = timespec64_to_ns(&attr->ia_mtime);

		err = ns < 0 ? -EINVAL : host_change(d, handle, (struct ios_request){
			KOTUX_SAFE_TIME, .offset = ns});
	}
	return err;
}

static int host_make(struct inode *dir, struct dentry *d, int op, umode_t mode, char *target)
{
	const umode_t type = op == KOTUX_SAFE_NODE ? mode & S_IFMT : op == IOS_MKDIR ? S_IFDIR : S_IFREG;
	struct ios_reply info;
	struct inode *inode;
	int err;

	// Beside files of ext4 Linux leaves this to the file system, see safe_fill(). There are no
	// access control lists here. Links have no permissions.
	if (type != S_IFLNK)
		mode &= ~current_umask();
	err = safe_request(d, 0, (struct ios_request){
		op, .flags = (mode & 0777) | (op == KOTUX_SAFE_NODE ? type : 0),
		.count = target ? strlen(target) : 0}, &info, target);
	if (!err && (info.mode & S_IFMT) != type)
		err = -EPROTO;
	if (err)
		return err;
	inode = host_inode(dir->i_sb, &info);
	if (IS_ERR(inode))
		return PTR_ERR(inode);
	// Two names for one directory would lock it twice, and that never ends.
	if (type == S_IFDIR && !hlist_empty(&inode->i_dentry)) {
		iput(inode);
		return -EPROTO;
	}
	d_add(d, inode);
	return 0;
}

// Somebody else can be faster, for example another device. Then open() without O_EXCL
// wants the file that is there, and looks it up again.
static int safe_exists(int err, bool excl)
{
	return err == -EEXIST && !excl ? -ESTALE : err;
}

static int host_create(struct mnt_idmap *idmap, struct inode *dir, struct dentry *d,
		       umode_t mode, bool excl)
{
	return safe_exists(host_make(dir, d, IOS_CREATE, mode, NULL), excl);
}

static int host_mknod(struct mnt_idmap *idmap, struct inode *dir, struct dentry *d,
		      umode_t mode, dev_t device)
{
	if (S_ISREG(mode))
		return host_make(dir, d, IOS_CREATE, mode, NULL);
	if (!S_ISSOCK(mode) && !S_ISFIFO(mode))
		return -EPERM;
	return host_make(dir, d, KOTUX_SAFE_NODE, mode, NULL);
}

static int host_make_symlink(struct mnt_idmap *idmap, struct inode *dir, struct dentry *d,
			     const char *target)
{
	return host_make(dir, d, KOTUX_SAFE_NODE, S_IFLNK | 0777, (char *)target);
}

static const char *host_get_link(struct dentry *d, struct inode *inode, struct delayed_call *done)
{
	struct ios_reply info;
	char *target;
	int err;

	if (!d)
		return ERR_PTR(-ECHILD);
	target = kzalloc(PATH_MAX, GFP_KERNEL);
	if (!target)
		return ERR_PTR(-ENOMEM);
	err = safe_request(d, 0, (struct ios_request){
		IOS_READ, .count = PATH_MAX - 1, .inode = inode->i_ino}, &info, target);
	if (!err && (!host_same(d, &info) || !info.count || info.count >= PATH_MAX ||
		     strlen(target) != info.count))
		err = -EIO;
	if (err) {
		kfree(target);
		return ERR_PTR(err);
	}
	set_delayed_call(done, kfree_link, target);
	return target;
}

static struct dentry *host_mkdir(struct mnt_idmap *idmap, struct inode *dir,
				 struct dentry *d, umode_t mode)
{
	return ERR_PTR(host_make(dir, d, IOS_MKDIR, mode, NULL));
}

static int host_remove(struct inode *dir, struct dentry *d)
{
	return host_change(d, 0, (struct ios_request){d_is_dir(d) ? IOS_RMDIR : IOS_UNLINK});
}

static int host_two_names(struct dentry *src, struct dentry *dst, struct ios_request req)
{
	char *buf, *to;
	int err;

	buf = kmalloc(IOS_PATH_SIZE, GFP_KERNEL);
	if (!buf)
		return -ENOMEM;
	to = dentry_path_raw(dst, buf, IOS_PATH_SIZE);
	err = PTR_ERR_OR_ZERO(to);
	if (!err) {
		req.count = strlen(to);
		err = host_change_with(src, 0, req, to);
	}
	kfree(buf);
	return err;
}

static int host_rename(struct mnt_idmap *idmap, struct inode *old_dir, struct dentry *src,
		       struct inode *new_dir, struct dentry *dst, unsigned int flags)
{
	struct safe_mount *state = safe_state(src->d_sb);
	struct inode *replaced = d_inode(dst);
	int err;

	if (flags & ~RENAME_NOREPLACE)
		return -EINVAL;
	down_write(&state->renames);
	err = host_two_names(src, dst, (struct ios_request){IOS_RENAME, .flags = flags});
	if (!err) {
		// Whoever watches the replaced file hears that it is gone only without names.
		if (replaced && replaced != d_inode(src))
			host_lost_name(replaced, S_ISDIR(replaced->i_mode));
		d_move(src, dst);
	}
	up_write(&state->renames);
	return err;
}

static int host_link(struct dentry *old, struct inode *dir, struct dentry *d)
{
	struct rw_semaphore *renames = &safe_state(d->d_sb)->renames;
	int err;

	down_read(renames);
	err = host_two_names(old, d, (struct ios_request){KOTUX_SAFE_LINK});
	up_read(renames);
	if (!err) {
		ihold(d_inode(old));
		d_add(d, d_inode(old));
	}
	return err;
}

static int host_open(struct inode *inode, struct file *file)
{
	u64 handle;
	int err;

	do {
		handle = safe_handle();
		err = host_change(file->f_path.dentry, handle, (struct ios_request){
			KOTUX_SAFE_OPEN, .flags = (file->f_flags & (O_ACCMODE | O_APPEND | O_TRUNC)) |
				(file->f_mode & FMODE_CREATED ? SAFE_CREATED : 0)});
		// A resume in between is not the fault of the program.
	} while (err == -ESTALE && safe_stale(handle));
	if (!err)
		file->private_data = (void *)(unsigned long)handle;
	return err;
}

// The last user can be a process that has no memory left, so this names nobody. The
// host has forgotten the handles of the time before a resume.
static int host_release(struct inode *inode, struct file *file)
{
	struct {
		struct kotux_safe_origin origin;
		char path[2];
	} name = {
		.origin = {
			.version = KOTUX_SAFE_V3, .mount_id = safe_state(inode->i_sb)->id,
			.handle = file_handle(file),
		},
		.path = "/",
	};
	struct ios_request req = {
		KOTUX_SAFE_RELEASE, .path_bytes = sizeof(name.origin) + 1,
		.flags = KOTUX_SAFE_REQUEST, .inode = inode->i_ino,
	};
	struct ios_reply reply;

	mutex_lock(&channel);
	if (!safe_stale(name.origin.handle))
		exchange(&req, (char *)&name, &reply, NULL);
	mutex_unlock(&channel);
	return 0;
}

static int host_sync_with(struct file *file, unsigned int flags)
{
	return host_change(file->f_path.dentry, file_handle(file), (struct ios_request){
		IOS_SYNC, .flags = flags});
}

static int host_sync(struct file *file, loff_t start, loff_t end, int datasync)
{
	return host_sync_with(file, 0);
}

// Tell a program that closes a file if the host has no room for it. Most of them don't
// call fsync(). A child that closes its copy looks at nothing, so each close asks. One
// that is about to end has no memory left and can't be told.
static int host_flush(struct file *file, fl_owner_t id)
{
	if (!current->mm || !test_bit(SAFE_WRITTEN, (unsigned long *)&file->private_data))
		return 0;
	return host_sync_with(file, KOTUX_SAFE_CLOSE);
}

static ssize_t host_io(struct kiocb *iocb, struct iov_iter *iter)
{
	struct file *file = iocb->ki_filp;
	struct inode *inode = file_inode(file);
	const bool write = iov_iter_rw(iter) == WRITE;
	const bool append = write && (iocb->ki_flags & IOCB_APPEND);
	ssize_t done = 0;
	int err = 0;
	char *buf;

	if (iocb->ki_flags & IOCB_NOWAIT)
		return -EAGAIN;
	buf = kmalloc(IOS_IO_SIZE, GFP_KERNEL);
	if (!buf)
		return -ENOMEM;
	if (write) {
		// Lines that several programs append must not get mixed. The lock of the inode
		// would also stop those who want to replace the file, for as long as the host
		// waits for its owner. Without mmap() of the file itself nobody uses this one.
		err = down_write_killable(&inode->i_mapping->invalidate_lock);
		if (!err) {
			done = generic_write_checks(iocb, iter);
			if (done <= 0) {
				up_write(&inode->i_mapping->invalidate_lock);
				err = done;
			}
			done = 0;
		}
		if (err || !iov_iter_count(iter)) {
			kfree(buf);
			return err;
		}
	}
	while (iov_iter_count(iter)) {
		const unsigned int n = min_t(size_t, iov_iter_count(iter), IOS_IO_SIZE);
		struct ios_reply info;

		if (write && !copy_from_iter_full(buf, n, iter)) {
			err = -EFAULT;
			break;
		}
		err = safe_request(file->f_path.dentry, file_handle(file), (struct ios_request){
			write ? IOS_WRITE : IOS_READ, .offset = iocb->ki_pos, .count = n,
			.flags = append, .inode = inode->i_ino}, &info, buf);
		if (!err && (!host_same(file->f_path.dentry, &info) || info.count > n ||
			     (write && !info.count)))
			err = -EPROTO;
		if (err || !info.count)
			break;
		if (!write && copy_to_iter(buf, info.count, iter) != info.count) {
			err = -EFAULT;
			break;
		}
		if (write)
			set_bit(SAFE_WRITTEN, (unsigned long *)&file->private_data);
		done += info.count;
		iocb->ki_pos = append ? info.size : iocb->ki_pos + info.count;
		if (info.count < n)
			break;
	}
	kfree_sensitive(buf);
	if (write) {
		up_write(&inode->i_mapping->invalidate_lock);
		if (done && iocb_is_dsync(iocb))
			err = host_sync_with(file, 0);
		if (done && iocb_is_dsync(iocb) && err)
			return err;
	}
	return done ? done : err;
}

// An open directory. The names from the host stay the same until the program starts
// again from the beginning, so it can delete what it has read without missing others.
// Linux lets only one thread at a time read an open directory.
struct safe_dir {
	struct file *lower;     // on ext4, if there is one
	char *names;            // each ends with a zero
	size_t bytes;
	bool read;              // the names are there,
	u64 reader;             // and this process has asked for them
	loff_t next;            // the position that lower has reached
};
#define SAFE_LISTING SZ_1M
#define SAFE_LOWER_ENTRIES (1LL << 32)

static int host_names(struct file *file, struct safe_dir *dir)
{
	struct dentry *d = file->f_path.dentry;
	u64 count = 0;
	int err = 0;
	char *buf;

	kvfree(dir->names);
	dir->names = NULL;
	dir->bytes = 0;
	dir->read = false;
	buf = kmalloc(IOS_IO_SIZE, GFP_KERNEL);
	if (!buf)
		return -ENOMEM;
	for (;;) {
		struct ios_reply info;
		char *name = buf, *names;

		err = safe_request(d, 0, (struct ios_request){
			IOS_LIST, .offset = count, .count = IOS_IO_SIZE,
			.inode = host_number(d)}, &info, buf);
		if (err || !info.count) {
			dir->read = !err;
			dir->reader = safe_identity(false, NULL);
			break;
		}
		err = -EIO;
		if (info.count > IOS_IO_SIZE || dir->bytes + info.count > SAFE_LISTING)
			break;
		while (name < buf + info.count) {
			const size_t left = buf + info.count - name;
			const size_t n = strnlen(name, left);

			if (!n || n == left || n > NAME_MAX || memchr(name, '/', n))
				goto out;
			name += n + 1;
			count++;
		}
		err = -ENOMEM;
		names = kvmalloc(dir->bytes + info.count, GFP_KERNEL);
		if (!names)
			break;
		if (dir->bytes)
			memcpy(names, dir->names, dir->bytes);
		memcpy(names + dir->bytes, buf, info.count);
		kvfree(dir->names);
		dir->names = names;
		dir->bytes += info.count;
	}
out:
	kfree(buf);
	return err;
}

// Whoever gets the open directory from another process has to ask for itself. So does one
// that the table of processes has no room for any more.
static bool host_reads(const struct safe_dir *dir, loff_t pos)
{
	return !pos || !dir->read || !dir->reader || dir->reader != safe_identity(false, NULL);
}

// Returns whether all of them fit. A position is a byte in the list.
static bool host_emit(struct dir_context *ctx, const struct safe_dir *dir)
{
	while (ctx->pos - 2 < dir->bytes) {
		const size_t at = ctx->pos - 2;
		const size_t n = strnlen(dir->names + at, dir->bytes - at);

		// Nobody knows the inode without asking for each name. A program can seek
		// anywhere, and then gets the end of a name or nothing.
		if (n && !dir_emit(ctx, dir->names + at, n, ctx->pos + 1, DT_UNKNOWN))
			return false;
		ctx->pos += n + 1;
	}
	return true;
}

static int host_iterate(struct file *file, struct dir_context *ctx)
{
	struct safe_dir *dir = file->private_data;

	if (host_reads(dir, ctx->pos)) {
		int err = host_names(file, dir);

		if (err)
			return err;
	}
	if (dir_emit_dots(file, ctx))
		host_emit(ctx, dir);
	return 0;
}

static int host_open_dir(struct inode *inode, struct file *file)
{
	file->private_data = kzalloc(sizeof(struct safe_dir), GFP_KERNEL);
	return file->private_data ? 0 : -ENOMEM;
}

static int safe_release_dir(struct inode *inode, struct file *file)
{
	struct safe_dir *dir = file->private_data;

	if (dir->lower)
		fput(dir->lower);
	kvfree(dir->names);
	kfree(dir);
	return 0;
}

static int host_sync_dir(struct file *file, loff_t start, loff_t end, int datasync)
{
	return host_change(file->f_path.dentry, 0, (struct ios_request){IOS_SYNC});
}

// A program that maps a file privately, such as Git for its settings, gets a copy of
// its own, as if it had read the file. So nothing protected is in the page cache. A
// shared mapping would have to follow the file, and isn't possible.
struct safe_copy {
	refcount_t users;
	pgoff_t first;
	unsigned long count;
	struct page *pages[];
};
#define SAFE_COPY_PAGES (SZ_64M >> PAGE_SHIFT)

static void copy_put(struct safe_copy *copy)
{
	if (!refcount_dec_and_test(&copy->users))
		return;
	for (unsigned long i = 0; i < copy->count; i++) {
		if (!copy->pages[i])
			continue;
		if (page_count(copy->pages[i]) == 1)
			clear_highpage(copy->pages[i]);
		put_page(copy->pages[i]);
	}
	kvfree(copy);
}

static void copy_open(struct vm_area_struct *vma)
{
	struct safe_copy *copy = vma->vm_private_data;

	refcount_inc(&copy->users);
}

static void copy_close(struct vm_area_struct *vma)
{
	copy_put(vma->vm_private_data);
}

static vm_fault_t copy_fault(struct vm_fault *vmf)
{
	const struct safe_copy *copy = vmf->vma->vm_private_data;
	const pgoff_t at = vmf->pgoff - copy->first;

	if (vmf->pgoff < copy->first || at >= copy->count)
		return VM_FAULT_SIGBUS;
	vmf->page = copy->pages[at];
	get_page(vmf->page);
	return 0;
}

static const struct vm_operations_struct copy_operations = {
	.open = copy_open, .close = copy_close, .fault = copy_fault,
};

static int host_mmap(struct file *file, struct vm_area_struct *vma)
{
	struct dentry *d = file->f_path.dentry;
	struct ios_request req = {IOS_READ, .flags = SAFE_LEAVES, .inode = host_number(d)};
	struct safe_copy *copy = NULL;
	struct ios_reply info;
	unsigned long count, done = 0;
	loff_t size;
	char *buf;
	int err;

	if (vma->vm_flags & (VM_SHARED | VM_MAYSHARE))
		return -ENODEV;
	if (vma->vm_flags & VM_EXEC)
		return -EACCES;
	buf = kmalloc(IOS_IO_SIZE, GFP_KERNEL);
	if (!buf)
		return -ENOMEM;
	// The host decides whether this program may still read. That tells the size too.
	err = safe_request(d, file_handle(file), req, &info, buf);
	if (!err && !host_same(d, &info))
		err = -EPROTO;
	if (err)
		goto out;
	size = info.size;
	count = DIV_ROUND_UP_ULL(size, PAGE_SIZE);
	count = count > vma->vm_pgoff ? min(count - vma->vm_pgoff, vma_pages(vma)) : 0;
	err = -ENOMEM;
	if (count > SAFE_COPY_PAGES)
		goto out;
	copy = kvzalloc(struct_size(copy, pages, count), GFP_KERNEL_ACCOUNT);
	if (!copy)
		goto out;
	refcount_set(&copy->users, 1);
	copy->first = vma->vm_pgoff;
	copy->count = count;
	while (done < count) {
		req.offset = (u64)(copy->first + done) << PAGE_SHIFT;
		req.count = min((count - done) << PAGE_SHIFT, (unsigned long)IOS_IO_SIZE);
		err = safe_request(d, file_handle(file), req, &info, buf);
		// Only the end of the file may be zeros, and not what the host has left out.
		if (!err && (!host_same(d, &info) || info.count > req.count ||
			     (info.count < req.count && req.offset + info.count < info.size)))
			err = -EPROTO;
		if (err)
			goto out;
		for (unsigned int at = 0; at < req.count; at += PAGE_SIZE) {
			struct page *page = alloc_page(GFP_KERNEL_ACCOUNT | __GFP_ZERO);

			err = -ENOMEM;
			if (!page)
				goto out;
			SetPageChecked(page); // for kotux_kernel_pages()
			copy->pages[done++] = page;
			// The file can have become shorter. The rest reads as zeros.
			if (at < info.count)
				memcpy_to_page(page, 0, buf + at,
					       min_t(unsigned int, info.count - at, PAGE_SIZE));
		}
	}
	err = 0;
	vma->vm_private_data = copy;
	vma->vm_ops = &copy_operations;
	vm_flags_mod(vma, VM_DONTEXPAND | VM_DONTDUMP, VM_MAYEXEC);
	copy = NULL;
out:
	if (copy)
		copy_put(copy);
	kfree_sensitive(buf);
	return err;
}

static const struct file_operations host_files = {
	.open = host_open, .release = host_release, .flush = host_flush,
	.llseek = generic_file_llseek, .read_iter = host_io, .write_iter = host_io,
	.splice_read = copy_splice_read, .splice_write = iter_file_splice_write,
	.mmap = host_mmap, .fsync = host_sync,
};
static const struct file_operations host_dirs = {
	.open = host_open_dir, .release = safe_release_dir, .read = generic_read_dir,
	.iterate_shared = host_iterate, .llseek = generic_file_llseek, .fsync = host_sync_dir,
};
static const struct inode_operations host_regular = {
	.getattr = host_getattr, .setattr = host_setattr,
};
static const struct inode_operations host_symlink = {
	.get_link = host_get_link, .getattr = host_getattr, .setattr = host_setattr,
};

static struct dentry *host_dir_lookup(struct inode *dir, struct dentry *d, unsigned int flags)
{
	return host_lookup(dir, d);
}
static const struct inode_operations host_directory = {
	.lookup = host_dir_lookup, .getattr = host_getattr, .setattr = host_setattr,
	.create = host_create, .mkdir = host_mkdir, .mknod = host_mknod,
	.symlink = host_make_symlink, .link = host_link, .unlink = host_remove,
	.rmdir = host_remove, .rename = host_rename,
};

// ---- Everything else in a directory with protected names

static void copy_attributes(struct inode *inode, struct inode *lower)
{
	// Several can do this at once, and the number of names must not change halfway.
	spin_lock(&inode->i_lock);
	fsstack_copy_attr_all(inode, lower);
	// The guard is for the directory underneath. This side asks the host.
	inode->i_flags &= ~S_KOTUX_NAMES;
	fsstack_copy_inode_size(inode, lower);
	spin_unlock(&inode->i_lock);
}

static int plain_test(struct inode *inode, void *lower)
{
	return inode->i_private == lower;
}

static int plain_set(struct inode *inode, void *data)
{
	struct inode *lower = data;

	ihold(lower);
	inode->i_private = lower;
	inode->i_ino = lower->i_ino;
	return 0;
}

// All names of a file share one inode, because locks and pipes belong to that.
static struct inode *plain_inode(struct super_block *sb, struct inode *lower)
{
	struct inode *inode = iget5_locked(sb, (unsigned long)lower, plain_test, plain_set, lower);

	if (!inode)
		return ERR_PTR(-ENOMEM);
	if (inode_state_read_once(inode) & I_NEW) {
		copy_attributes(inode, lower);
		if (S_ISDIR(lower->i_mode)) {
			inode->i_op = &plain_directory;
			inode->i_fop = &plain_dirs;
		} else if (S_ISLNK(lower->i_mode)) {
			inode->i_op = &plain_symlink;
		} else {
			inode->i_op = &plain_regular;
			inode->i_fop = &plain_files;
			if (!S_ISREG(lower->i_mode))
				init_special_inode(inode, lower->i_mode, lower->i_rdev);
		}
		unlock_new_inode(inode);
	}
	return inode;
}

static int plain_permission(struct mnt_idmap *idmap, struct inode *inode, int mask)
{
	return inode_permission(&nop_mnt_idmap, inode->i_private, mask);
}

static int plain_getattr(struct mnt_idmap *idmap, const struct path *path,
			 struct kstat *stat, u32 mask, unsigned int flags)
{
	const struct path lower = lower_path(path->dentry);

	// They are on the disk, and say so. Programs like Git stop where the device
	// changes, and take files for the same if device and inode are.
	return vfs_getattr(&lower, stat, mask, flags);
}

static int plain_setattr(struct mnt_idmap *idmap, struct dentry *d, struct iattr *attr)
{
	const struct path lower = lower_path(d);
	struct inode *inode = d_inode(lower.dentry);
	struct iattr copy = *attr;
	int err = setattr_prepare(idmap, d, attr);

	if (err)
		return err;
	copy.ia_valid &= ~(ATTR_FILE | ATTR_OPEN);
	if (copy.ia_valid & (ATTR_KILL_SUID | ATTR_KILL_SGID))
		copy.ia_valid &= ~ATTR_MODE;
	err = mnt_want_write(lower.mnt);
	if (err)
		return err;
	if (copy.ia_valid & ATTR_SIZE) {
		err = get_write_access(inode);
		if (err)
			goto out;
	}
	inode_lock(inode);
	err = notify_change(&nop_mnt_idmap, lower.dentry, &copy, NULL);
	if (!err)
		copy_attributes(d_inode(d), inode);
	inode_unlock(inode);
	if (copy.ia_valid & ATTR_SIZE)
		put_write_access(inode);
out:
	mnt_drop_write(lower.mnt);
	return err;
}

static ssize_t plain_listxattr(struct dentry *d, char *list, size_t size)
{
	return vfs_listxattr(plain(d), list, size);
}

static const char *plain_get_link(struct dentry *d, struct inode *inode, struct delayed_call *done)
{
	return d ? vfs_get_link(plain(d), done) : ERR_PTR(-ECHILD);
}

static int plain_open(struct inode *inode, struct file *file)
{
	const struct path path = lower_path(file->f_path.dentry);
	int flags = file->f_flags & ~(O_CREAT | O_EXCL | O_TRUNC | O_NOCTTY);
	struct file *lower;

	// Each write says whether it appends, and a program can change its mind.
	if (!IS_APPEND(d_inode(path.dentry)))
		flags &= ~O_APPEND;
	lower = backing_file_open(file, flags, &path, current_cred());
	if (IS_ERR(lower))
		return PTR_ERR(lower);
	file->f_mode |= lower->f_mode & FMODE_CAN_ODIRECT;
	file->private_data = lower;
	return 0;
}

static int plain_release(struct inode *inode, struct file *file)
{
	fput(file->private_data);
	return 0;
}

// A program can turn direct I/O on and off while a file is open.
static struct file *plain_file(const struct file *file)
{
	struct file *lower = file->private_data;

	if (unlikely((file->f_flags ^ lower->f_flags) & O_DIRECT)) {
		spin_lock(&lower->f_lock);
		lower->f_flags = (lower->f_flags & ~O_DIRECT) | (file->f_flags & O_DIRECT);
		lower->f_iocb_flags = iocb_flags(lower);
		spin_unlock(&lower->f_lock);
	}
	return lower;
}

static void plain_written(struct kiocb *io, ssize_t result)
{
	copy_attributes(file_inode(io->ki_filp), file_inode(io->ki_filp->private_data));
}

static ssize_t plain_read(struct kiocb *io, struct iov_iter *iter)
{
	struct backing_file_ctx ctx = { .cred = current_cred() };

	return backing_file_read_iter(plain_file(io->ki_filp), iter, io, io->ki_flags, &ctx);
}

static ssize_t plain_write(struct kiocb *io, struct iov_iter *iter)
{
	struct backing_file_ctx ctx = { .cred = current_cred(), .end_write = plain_written };
	struct inode *inode = file_inode(io->ki_filp);
	ssize_t result;

	inode_lock(inode);
	copy_attributes(inode, inode->i_private);
	result = backing_file_write_iter(plain_file(io->ki_filp), iter, io, io->ki_flags, &ctx);
	inode_unlock(inode);
	return result;
}

static ssize_t plain_splice_read(struct file *in, loff_t *pos, struct pipe_inode_info *pipe,
				 size_t len, unsigned int flags)
{
	struct backing_file_ctx ctx = { .cred = current_cred() };
	struct kiocb io;
	ssize_t result;

	init_sync_kiocb(&io, in);
	io.ki_pos = *pos;
	result = backing_file_splice_read(plain_file(in), &io, pipe, len, flags, &ctx);
	*pos = io.ki_pos;
	return result;
}

static ssize_t plain_splice_write(struct pipe_inode_info *pipe, struct file *out, loff_t *pos,
				  size_t len, unsigned int flags)
{
	struct file *lower = plain_file(out);
	ssize_t result;

	if (lower->f_flags & O_APPEND)
		return -EINVAL;
	// This waits for the pipe as long as another program likes. So don't hold the lock
	// that somebody needs to replace this file. ext4 takes its own for each write.
	file_start_write(lower);
	result = iter_file_splice_write(pipe, lower, pos, len, flags);
	file_end_write(lower);
	copy_attributes(file_inode(out), file_inode(lower));
	return result;
}

static int plain_mmap(struct file *file, struct vm_area_struct *vma)
{
	struct backing_file_ctx ctx = { .cred = current_cred() };

	return backing_file_mmap(file->private_data, vma, &ctx);
}

static loff_t plain_llseek(struct file *file, loff_t offset, int whence)
{
	struct file *lower = file->private_data;
	struct inode *inode = file_inode(file);
	loff_t result;

	inode_lock(inode);
	lower->f_pos = file->f_pos;
	result = vfs_llseek(lower, offset, whence);
	file->f_pos = lower->f_pos;
	inode_unlock(inode);
	return result;
}

static long plain_fallocate(struct file *file, int mode, loff_t offset, loff_t len)
{
	struct inode *inode = file_inode(file);
	int err;

	inode_lock(inode);
	copy_attributes(inode, inode->i_private);
	err = file_remove_privs(file);
	if (!err)
		err = vfs_fallocate(file->private_data, mode, offset, len);
	copy_attributes(inode, inode->i_private);
	inode_unlock(inode);
	return err;
}

static int plain_sync(struct file *file, loff_t start, loff_t end, int datasync)
{
	return vfs_fsync_range(file->private_data, start, end, datasync);
}

static const struct inode_operations plain_regular = {
	.permission = plain_permission, .getattr = plain_getattr, .setattr = plain_setattr,
	.listxattr = plain_listxattr,
};
static const struct inode_operations plain_symlink = {
	.get_link = plain_get_link, .getattr = plain_getattr, .setattr = plain_setattr,
	.listxattr = plain_listxattr,
};
static const struct file_operations plain_files = {
	.open = plain_open, .release = plain_release, .llseek = plain_llseek,
	.read_iter = plain_read, .write_iter = plain_write, .mmap = plain_mmap,
	.splice_read = plain_splice_read, .splice_write = plain_splice_write,
	.fallocate = plain_fallocate, .fsync = plain_sync,
};

// The names of dentries can change at any time, so compare copies.
static bool same_name(const struct qstr *want, struct dentry *d)
{
	struct name_snapshot name;
	bool same;

	take_dentry_name_snapshot(&name, d);
	same = want->len == name.name.len && !memcmp(want->name, name.name.name, name.name.len);
	release_dentry_name_snapshot(&name);
	return same;
}

// The directory can also be changed without this mount. Then an entry that was
// renamed there still has its dentry here, under the old name.
static bool plain_in_place(struct dentry *d)
{
	struct dentry *lower = plain(d);
	struct name_snapshot name;
	bool same;

	take_dentry_name_snapshot(&name, d);
	rcu_read_lock();
	same = READ_ONCE(lower->d_parent) == plain(READ_ONCE(d->d_parent)) &&
		same_name(&name.name, lower);
	rcu_read_unlock();
	release_dentry_name_snapshot(&name);
	return same;
}

// Lock the directory underneath and check that the entry is still where it was.
static int plain_begin(struct dentry *d)
{
	struct dentry *lower = plain(d), *parent = plain(d->d_parent);
	int err = mnt_want_write(safe_state(d->d_sb)->lower.mnt);

	if (err)
		return err;
	inode_lock_nested(d_inode(parent), I_MUTEX_PARENT);
	if (lower->d_parent == parent && !d_unhashed(lower) && plain_in_place(d))
		return 0;
	inode_unlock(d_inode(parent));
	mnt_drop_write(safe_state(d->d_sb)->lower.mnt);
	return -ESTALE;
}

static void plain_end(struct inode *dir, struct dentry *d)
{
	struct inode *parent = d_inode(plain(d->d_parent));

	copy_attributes(dir, parent);
	inode_unlock(parent);
	mnt_drop_write(safe_state(d->d_sb)->lower.mnt);
}

struct plain_new {
	umode_t mode;
	bool excl;
	dev_t device;
	const char *target;
	struct dentry *link;
};

static int plain_make(struct inode *dir, struct dentry *d, const struct plain_new *new)
{
	struct dentry *lower = plain(d);
	struct inode *parent = d_inode(plain(d->d_parent)), *inode;
	int err = plain_begin(d);

	if (err)
		return err;
	if (new->link)
		err = vfs_link(plain(new->link), &nop_mnt_idmap, parent, lower, NULL);
	else if (new->target)
		err = vfs_symlink(&nop_mnt_idmap, parent, lower, new->target);
	else if (S_ISDIR(new->mode)) {
		struct dentry *made = vfs_mkdir(&nop_mnt_idmap, parent, dget(lower), new->mode & 07777);

		err = PTR_ERR_OR_ZERO(made);
		if (!err) {
			if (made != lower)
				err = -ESTALE;
			dput(made);
		}
	} else if (S_ISREG(new->mode))
		err = vfs_create(&nop_mnt_idmap, parent, lower, new->mode, new->excl);
	else
		err = vfs_mknod(&nop_mnt_idmap, parent, lower, new->mode, new->device);
	if (!err) {
		inode = plain_inode(d->d_sb, d_inode(lower));
		err = PTR_ERR_OR_ZERO(inode);
		if (!err) {
			copy_attributes(inode, d_inode(lower));
			d_add(d, inode);
		}
	}
	plain_end(dir, d);
	return err;
}

// Some programs only look at the time of the directory to notice a login or logout. The
// directory is on ext4, which knows nothing of it. This is no reason to fail.
static int plain_touch(struct inode *dir, struct dentry *d, int err)
{
	struct inode *parent = d_inode(plain(d->d_parent));

	if (err || mnt_want_write(safe_state(d->d_sb)->lower.mnt))
		return err;
	inode_lock_nested(parent, I_MUTEX_PARENT);
	inode_set_mtime_to_ts(parent, inode_set_ctime_current(parent));
	mark_inode_dirty(parent);
	plain_end(dir, d);
	return err;
}

static int safe_create(struct mnt_idmap *idmap, struct inode *dir, struct dentry *d,
		       umode_t mode, bool excl)
{
	const struct plain_new new = {.mode = (mode & 07777) | S_IFREG, .excl = excl};

	return safe_exists(plain(d) ? plain_make(dir, d, &new) :
			   plain_touch(dir, d, host_make(dir, d, IOS_CREATE, mode, NULL)), excl);
}

// Only files have protected names. A directory would need rules for what is in it.
static struct dentry *safe_mkdir(struct mnt_idmap *idmap, struct inode *dir,
				 struct dentry *d, umode_t mode)
{
	return ERR_PTR(!plain(d) ? -EACCES :
		       plain_make(dir, d, &(struct plain_new){.mode = (mode & 07777) | S_IFDIR}));
}

static int safe_mknod(struct mnt_idmap *idmap, struct inode *dir, struct dentry *d,
		      umode_t mode, dev_t device)
{
	if (!plain(d))
		return S_ISREG(mode) ? safe_create(idmap, dir, d, mode, true) : -EACCES;
	return plain_make(dir, d, &(struct plain_new){.mode = mode, .device = device});
}

static int safe_symlink(struct mnt_idmap *idmap, struct inode *dir, struct dentry *d,
			const char *target)
{
	return plain(d) ? plain_make(dir, d, &(struct plain_new){.target = target}) : -EACCES;
}

static int safe_link(struct dentry *old, struct inode *dir, struct dentry *d)
{
	if (!plain(old) != !plain(d))
		return -EACCES;
	return plain(d) ? plain_make(dir, d, &(struct plain_new){.link = old}) :
		plain_touch(dir, d, host_link(old, dir, d));
}

static int safe_remove(struct inode *dir, struct dentry *d)
{
	struct inode *parent;
	struct dentry *lower;
	int err;

	if (!plain(d))
		return plain_touch(dir, d, host_remove(dir, d));
	err = plain_begin(d);
	if (err)
		return err;
	parent = d_inode(plain(d->d_parent));
	// Without a second reference the dentry underneath would lose its inode, while a
	// process can still be in this directory or look at this file.
	lower = dget(plain(d));
	err = d_is_dir(d) ? vfs_rmdir(&nop_mnt_idmap, parent, lower) :
		vfs_unlink(&nop_mnt_idmap, parent, lower, NULL);
	dput(lower);
	copy_attributes(d_inode(d), d_inode(d)->i_private);
	// Otherwise Linux keeps this dentry for a while, and it keeps the one underneath,
	// which still has the file with all its blocks.
	if (!err)
		d_drop(d);
	plain_end(dir, d);
	return err;
}

static int safe_rename(struct mnt_idmap *idmap, struct inode *old_dir, struct dentry *src,
		       struct inode *new_dir, struct dentry *dst, unsigned int flags)
{
	struct vfsmount *mnt = safe_state(src->d_sb)->lower.mnt;
	struct renamedata rd = {
		.mnt_idmap = &nop_mnt_idmap, .flags = flags,
		.old_parent = plain(src->d_parent), .old_dentry = plain(src),
		.new_parent = plain(dst->d_parent), .new_dentry = plain(dst),
	};
	struct rw_semaphore *renames = &safe_state(src->d_sb)->renames;
	struct dentry *trap;
	int err;

	// A name on one side can't become one on the other. With EXDEV programs would
	// make a copy, and the unprotected one has reached the disk already.
	if (!rd.old_dentry != !rd.new_dentry)
		return -EACCES;
	if (!rd.old_dentry)
		return plain_touch(new_dir, dst, host_rename(idmap, old_dir, src, new_dir, dst, flags));
	if (flags & ~(RENAME_NOREPLACE | RENAME_EXCHANGE | RENAME_WHITEOUT))
		return -EINVAL;
	err = mnt_want_write(mnt);
	if (err)
		return err;
	down_write(renames);
	trap = lock_rename(rd.old_parent, rd.new_parent);
	if (IS_ERR(trap)) {
		err = PTR_ERR(trap);
		goto out;
	}
	err = -ESTALE;
	if (!d_unhashed(rd.old_dentry) && !d_unhashed(rd.new_dentry) &&
	    plain_in_place(src) && plain_in_place(dst) &&
	    !d_inode(dst) == !d_inode(rd.new_dentry) && d_inode(rd.old_dentry) &&
	    trap != rd.old_dentry && trap != rd.new_dentry)
		err = vfs_rename(&rd);
	copy_attributes(old_dir, d_inode(rd.old_parent));
	copy_attributes(new_dir, d_inode(rd.new_parent));
	unlock_rename(rd.old_parent, rd.new_parent);
	if (d_inode(dst))
		copy_attributes(d_inode(dst), d_inode(dst)->i_private);
	if (!err) {
		if (flags & RENAME_EXCHANGE)
			d_exchange(src, dst);
		else
			d_move(src, dst);
	}
out:
	up_write(renames);
	mnt_drop_write(mnt);
	return err;
}

static struct dentry *safe_lookup(struct inode *dir, struct dentry *d, unsigned int flags)
{
	struct qstr q = QSTR_INIT(d->d_name.name, d->d_name.len);
	struct inode *inode = NULL;
	struct dentry *lower;

	if (IS_ROOT(d->d_parent) && reserved_name(safe_state(dir->i_sb), q.name, q.len))
		return host_lookup(dir, d);
	lower = lookup_one_unlocked(&nop_mnt_idmap, &q, plain(d->d_parent));
	if (IS_ERR(lower))
		return lower;
	d->d_fsdata = lower;
	if (d_inode(lower))
		inode = plain_inode(dir->i_sb, d_inode(lower));
	return inode ? d_splice_alias(inode, d) : NULL; // as in host_lookup()
}

static int safe_revalidate(struct inode *dir, const struct qstr *name,
			   struct dentry *d, unsigned int flags)
{
	struct rw_semaphore *renames = &safe_state(d->d_sb)->renames;
	struct dentry *lower = plain(d);

	if (flags & LOOKUP_RCU)
		return -ECHILD;
	if (IS_ROOT(d))
		return 1;
	if (!lower)
		return host_revalidate(d);
	// A name that was missing can exist by now.
	if (!d_inode(d) || d_unhashed(lower) || d_inode(lower) != d_inode(d)->i_private)
		return 0;
	if (!plain_in_place(d)) {
		// A rename through this mount changes both sides together. If they still
		// differ then, somebody has renamed it underneath.
		bool same;

		down_read(renames);
		same = plain_in_place(d);
		up_read(renames);
		if (!same)
			return 0;
	}
	copy_attributes(d_inode(d), d_inode(lower));
	return 1;
}

static void safe_release_dentry(struct dentry *d)
{
	dput(d->d_fsdata);
}

static const struct dentry_operations safe_dentries = {
	.d_revalidate = safe_revalidate, .d_release = safe_release_dentry,
};

// Below the root all entries are on ext4, with its own positions. In the root the
// names from the host come first. The entries on ext4 are counted after that, because
// their own positions can use all 63 bits. A program that goes on where it was
// continues on ext4 as well, so it doesn't miss anything that it has not deleted.
struct safe_listing {
	struct dir_context ctx;
	struct dir_context *out;
	const struct safe_mount *state;
	loff_t next;
	bool found;
};

static bool emit_plain(struct dir_context *ctx, const char *name, int len,
		       loff_t offset, u64 ino, unsigned int type)
{
	struct safe_listing *list = container_of(ctx, struct safe_listing, ctx);

	if ((len == 1 && name[0] == '.') || (len == 2 && !memcmp(name, "..", 2)))
		return true;
	if (reserved_name(list->state, name, len)) {
		list->found = true;
		return list->out;
	}
	if (!list->out || list->next < list->out->pos) {
		list->next++;
		return true;
	}
	if (!dir_emit(list->out, name, len, ino, type))
		return false;
	list->next++;
	list->out->pos++;
	return true;
}

static int plain_iterate(struct file *file, struct dir_context *ctx)
{
	struct safe_dir *dir = file->private_data;
	struct safe_listing list = {
		.ctx.actor = emit_plain, .out = ctx, .next = SAFE_LOWER_ENTRIES,
		.state = safe_state(file_inode(file)->i_sb),
	};
	int err;

	if (!IS_ROOT(file->f_path.dentry)) {
		dir->lower->f_pos = ctx->pos;
		return iterate_dir(dir->lower, ctx);
	}
	if (!ctx->pos || (ctx->pos < SAFE_LOWER_ENTRIES && host_reads(dir, ctx->pos))) {
		// Without the host the other files are still there.
		err = host_names(file, dir);
		if (err == -ENOMEM || err <= -ERESTARTSYS)
			return err;
	}
	if (ctx->pos < SAFE_LOWER_ENTRIES) {
		if (!dir_emit_dots(file, ctx) || !host_emit(ctx, dir))
			return 0;
		ctx->pos = SAFE_LOWER_ENTRIES;
		dir->next = 0;
	}
	if (ctx->pos == dir->next)
		list.next = dir->next;
	else if (vfs_llseek(dir->lower, 0, SEEK_SET) < 0)
		return -EIO;
	err = iterate_dir(dir->lower, &list.ctx);
	dir->next = ctx->pos;
	return err;
}

static int plain_open_dir(struct inode *inode, struct file *file)
{
	struct safe_dir *dir = kzalloc(sizeof(*dir), GFP_KERNEL);
	int err;

	if (!dir)
		return -ENOMEM;
	err = plain_open(inode, file);
	if (err) {
		kfree(dir);
		return err;
	}
	dir->lower = file->private_data;
	file->private_data = dir;
	return 0;
}

// Positions on ext4 can be larger than any file.
static loff_t plain_dir_llseek(struct file *file, loff_t offset, int whence)
{
	struct safe_dir *dir = file->private_data;
	loff_t result;

	if (IS_ROOT(file->f_path.dentry))
		return generic_file_llseek(file, offset, whence);
	dir->lower->f_pos = file->f_pos;
	result = vfs_llseek(dir->lower, offset, whence);
	file->f_pos = dir->lower->f_pos;
	return result;
}

static int safe_store(struct super_block *sb)
{
	struct ios_reply info;

	return safe_request(sb->s_root, 0, (struct ios_request){IOS_SYNC}, &info, NULL);
}

static int plain_dir_sync(struct file *file, loff_t start, loff_t end, int datasync)
{
	struct safe_dir *dir = file->private_data;
	int err = vfs_fsync_range(dir->lower, start, end, datasync);

	return err || !IS_ROOT(file->f_path.dentry) ? err :
		safe_store(file_inode(file)->i_sb);
}

static const struct file_operations plain_dirs = {
	.open = plain_open_dir, .release = safe_release_dir, .read = generic_read_dir,
	.llseek = plain_dir_llseek,
	.iterate_shared = plain_iterate, .fsync = plain_dir_sync,
};
static const struct inode_operations plain_directory = {
	.lookup = safe_lookup, .permission = plain_permission, .getattr = plain_getattr,
	.setattr = plain_setattr, .listxattr = plain_listxattr, .create = safe_create,
	.mkdir = safe_mkdir, .mknod = safe_mknod, .symlink = safe_symlink, .link = safe_link,
	.unlink = safe_remove, .rmdir = safe_remove, .rename = safe_rename,
};

static int plain_get_xattr(const struct xattr_handler *handler, struct dentry *d,
			   struct inode *inode, const char *name, void *value, size_t size)
{
	return plain(d) ? vfs_getxattr(&nop_mnt_idmap, plain(d), name, value, size) : -EOPNOTSUPP;
}

static int plain_set_xattr(const struct xattr_handler *handler, struct mnt_idmap *idmap,
			   struct dentry *d, struct inode *inode, const char *name,
			   const void *value, size_t size, int flags)
{
	struct vfsmount *mnt = safe_state(d->d_sb)->lower.mnt;
	int err;

	if (!plain(d))
		return -EOPNOTSUPP;
	err = mnt_want_write(mnt);
	if (err)
		return err;
	err = value ? vfs_setxattr(&nop_mnt_idmap, plain(d), name, value, size, flags) :
		vfs_removexattr(&nop_mnt_idmap, plain(d), name);
	copy_attributes(inode, inode->i_private);
	mnt_drop_write(mnt);
	return err;
}

static const struct xattr_handler safe_xattr = {
	.prefix = "", .get = plain_get_xattr, .set = plain_set_xattr,
};
static const struct xattr_handler * const safe_xattrs[] = {&safe_xattr, NULL};

// ---- Mounts

static void safe_evict(struct inode *inode)
{
	truncate_inode_pages_final(&inode->i_data);
	clear_inode(inode);
	iput(inode->i_private);
}

static int safe_statfs(struct dentry *d, struct kstatfs *stats)
{
	struct safe_mount *state = safe_state(d->d_sb);
	int err;

	if (state->kind == KOTUX_SAFE_NAMES)
		return vfs_statfs(&state->lower, stats);
	// The host decides how much fits. Some programs refuse to write to a file
	// system that seems to be full.
	err = simple_statfs(d, stats);
	stats->f_blocks = stats->f_bfree = stats->f_bavail = state->capacity / stats->f_bsize;
	return err;
}

static int safe_sync(struct super_block *sb, int wait)
{
	struct safe_mount *state = safe_state(sb);
	struct super_block *lower;
	int err = 0, stored;

	// The kernel's own sync before a save has no process to ask for, and the host
	// knows when it saves. A mount that has failed has nothing to store, and one that
	// goes away has no root any more.
	if (!wait || !current->mm || !state->ready || !sb->s_root)
		return 0;
	// The files on ext4 have nothing to do with an error of the host.
	if (state->kind == KOTUX_SAFE_NAMES) {
		lower = state->lower.mnt->mnt_sb;
		down_read(&lower->s_umount);
		err = sync_filesystem(lower);
		up_read(&lower->s_umount);
	}
	stored = safe_store(sb);
	return err ? err : stored;
}

static const struct super_operations safe_super = {
	.evict_inode = safe_evict, .drop_inode = inode_just_drop,
	.statfs = safe_statfs, .sync_fs = safe_sync,
};

// Two marks on inodes of ext4, which stay in memory because the mount holds on to
// them. In a directory with S_KOTUX_NAMES nobody can create a protected name.
// Directories with S_KOTUX_FIXED lead to it. Nobody can rename, remove or replace
// them, or a program would find an ordinary directory in their place. The checks are
// in fs/namei.c and fs/namespace.c and cost one test of a flag without them.
//
// For a mount, `place` is where it goes or is.
bool kotux_protects(const struct vfsmount *mnt, const struct dentry *place)
{
	const struct super_block *sb = mnt->mnt_sb;
	const struct inode *lower, *inode = d_inode(place);

	// Only the whole mount, at the directory that it protects. That can be inside
	// another protected one, but not on top of itself.
	if (!(sb->s_iflags & SB_I_KOTUX_FIXED) || mnt->mnt_root != sb->s_root ||
	    place->d_sb == sb)
		return false;
	lower = d_inode(safe_state(sb)->lower.dentry);
	return inode == lower || (place->d_sb->s_type == &safe_type && inode->i_private == lower);
}

// Is this a directory that leads to protected files, or something on the host?
bool kotux_fixed(const struct dentry *place)
{
	return (d_inode(place)->i_flags & S_KOTUX_FIXED) ||
		(place->d_sb->s_iflags & SB_I_KOTUX_FIXED && !place->d_fsdata);
}

static LIST_HEAD(guards);
static DEFINE_SPINLOCK(guards_lock);
static DEFINE_MUTEX(guards_change);

int kotux_protected_name(const struct inode *dir, const struct dentry *child)
{
	struct safe_mount *state;
	int err = 0;

	// The caller has locked the directory, so the name can't change.
	spin_lock(&guards_lock);
	list_for_each_entry(state, &guards, guards)
		if (d_inode(state->lower.dentry) == dir &&
		    reserved_name(state, child->d_name.name, child->d_name.len)) {
			err = -EACCES;
			break;
		}
	spin_unlock(&guards_lock);
	return err;
}

static void safe_fix(const struct safe_mount *state, unsigned int flag)
{
	struct dentry *d, *parent;

	for (d = dget(state->lower.dentry);; d = parent) {
		inode_set_flags(d_inode(d), flag, S_KOTUX_FIXED);
		parent = IS_ROOT(d) ? NULL : dget_parent(d);
		dput(d);
		if (!parent)
			break;
	}
}

// Only for a mount that has failed. The setup script can try it again.
static void safe_unguard(struct safe_mount *state)
{
	mutex_lock(&guards_change);
	spin_lock(&guards_lock);
	list_del_init(&state->guards);
	spin_unlock(&guards_lock);
	inode_set_flags(d_inode(state->lower.dentry), 0, S_KOTUX_NAMES);
	safe_fix(state, 0);
	// Others can share a part of the way. Only this mutex changes the list.
	list_for_each_entry(state, &guards, guards)
		safe_fix(state, S_KOTUX_FIXED);
	mutex_unlock(&guards_change);
}

static int safe_guard(struct safe_mount *state)
{
	struct safe_listing check = { .ctx.actor = emit_plain, .state = state };
	struct inode *dir = d_inode(state->lower.dentry);
	struct safe_mount *other;
	struct file *file;
	int err = 0;

	mutex_lock(&guards_change);
	spin_lock(&guards_lock);
	list_for_each_entry(other, &guards, guards)
		if (d_inode(other->lower.dentry) == dir)
			err = -EBUSY;
	if (!err)
		list_add(&state->guards, &guards);
	spin_unlock(&guards_lock);
	if (!err) {
		inode_lock(dir);
		inode_set_flags(dir, S_KOTUX_NAMES, S_KOTUX_NAMES);
		inode_unlock(dir);
		safe_fix(state, S_KOTUX_FIXED);
	}
	mutex_unlock(&guards_change);
	if (err)
		return err;

	// From now on nothing new can appear. Refuse to hide what is there already. It is
	// up to the setup script to move it to the host first.
	file = dentry_open(&state->lower, O_RDONLY | O_DIRECTORY, current_cred());
	if (IS_ERR(file))
		return PTR_ERR(file);
	err = iterate_dir(file, &check.ctx);
	fput(file);
	return check.found ? -EEXIST : err;
}

// Look only at the root file system, not at what is mounted in it. One protected
// directory can be inside another one, in either order.
static int safe_lower(struct safe_mount *state, const char *name)
{
	struct vfsmount *mnt;
	struct inode *inode;
	struct path root;
	int err;

	get_fs_root(current->fs, &root);
	mnt = clone_private_mount(&root);
	path_put(&root);
	if (IS_ERR(mnt))
		return PTR_ERR(mnt);
	err = vfs_path_lookup(mnt->mnt_root, mnt, name + 1,
			      LOOKUP_DIRECTORY | LOOKUP_NO_SYMLINKS | LOOKUP_NO_XDEV, &state->lower);
	if (err) {
		kern_unmount(mnt);
		return err;
	}
	mntput(mnt); // The path has its own reference. safe_kill() drops that.
	inode = d_inode(state->lower.dentry);
	if (inode->i_sb->s_magic != EXT4_SUPER_MAGIC || state->lower.dentry == mnt->mnt_root ||
	    !uid_eq(inode->i_uid, state->uid) || (inode->i_mode & 0022))
		return -EPERM;
	return 0;
}

// What a program has read from a protected file could reach the disk through swap.
static bool safe_swap;
bool kotux_refuses_swap(void)
{
	return kotux_safe_roots() && !safe_swap;
}

static int safe_hello(struct super_block *sb, struct ios_reply *reply)
{
	struct safe_mount *state = safe_state(sb);
	struct kotux_safe_root *root;
	const char *path;
	int err;

	root = kzalloc(IOS_IO_SIZE + 1, GFP_KERNEL);
	if (!root)
		return -ENOMEM;
	err = safe_request(sb->s_root, 0, (struct ios_request){
		KOTUX_SAFE_HELLO, .count = IOS_IO_SIZE}, reply, root);
	if (err)
		goto out;
	err = -EPROTO;
	path = (const char *)(root + 1);
	if (reply->count < sizeof(*root) || root->version != KOTUX_SAFE_V3 ||
	    root->path_bytes > KOTUX_SAFE_PATH_BYTES || root->rule_bytes > KOTUX_SAFE_RULE_BYTES ||
	    reply->count != sizeof(*root) + root->path_bytes + root->rule_bytes ||
	    memchr(path, 0, root->path_bytes) || (root->path_bytes && path[0] != '/') ||
	    (root->flags & ~(state->id == KOTUX_SAFE_SETUP ? KOTUX_SAFE_SWAP : 0)))
		goto out;
	if (root->kind == KOTUX_SAFE_NAMES) {
		if (!root->path_bytes || !safe_rules_valid(path + root->path_bytes, root->rule_bytes))
			goto out;
	} else if (root->kind != KOTUX_SAFE_TREE || root->rule_bytes || !S_ISDIR(reply->mode)) {
		goto out;
	}
	state->kind = root->kind;
	state->uid = KUIDT_INIT(root->uid);
	state->gid = KGIDT_INIT(root->gid);
	state->rule_bytes = root->rule_bytes;
	state->capacity = (u64)(root->capacity ?: 64) << 20;
	safe_swap |= root->flags & KOTUX_SAFE_SWAP;
	err = -ENOMEM;
	state->rules = kmemdup(path + root->path_bytes, root->rule_bytes, GFP_KERNEL);
	if (root->rule_bytes && !state->rules)
		goto out;
	err = 0;
	if (root->path_bytes) {
		// The rules are copied, so end the path here.
		((char *)path)[root->path_bytes] = 0;
		err = safe_lower(state, path);
	}
out:
	kfree(root);
	return err;
}

static int safe_fill(struct super_block *sb, struct fs_context *fc)
{
	struct ios_reply reply = {.inode = 1, .mode = 1 << 16 | S_IFDIR | 0700};
	struct safe_mount *state;
	struct inode *root;
	int err;

	state = kzalloc(sizeof(*state), GFP_KERNEL);
	if (!state)
		return -ENOMEM;
	INIT_LIST_HEAD(&state->guards);
	init_rwsem(&state->renames);
	state->kind = KOTUX_SAFE_TREE;
	sb->s_fs_info = state;
	// The mount's source is its number.
	if (!fc->source || kstrtouint(fc->source, 10, &state->id) || state->id > kotux_safe_roots())
		return -EINVAL;
	sb->s_magic = KOTUX_SAFE_V3;
	sb->s_iflags |= SB_I_NODEV;
	sb->s_op = &safe_super;
	sb->s_maxbytes = MAX_LFS_FILESIZE;
	sb->s_time_gran = 1;
	sb->s_blocksize = PAGE_SIZE;
	sb->s_blocksize_bits = PAGE_SHIFT;
	set_default_d_op(sb, &safe_dentries);
	root = new_inode(sb);
	if (!root)
		return -ENOMEM;
	root->i_ino = 1;
	root->i_blkbits = ilog2(IOS_IO_SIZE);
	root->i_op = &host_directory;
	root->i_fop = &host_dirs;
	host_refresh(root, &reply);
	sb->s_root = d_make_root(root);
	if (!sb->s_root)
		return -ENOMEM;
	err = safe_hello(sb, &reply);
	if (err)
		return err;

	if (state->kind == KOTUX_SAFE_TREE) {
		root->i_uid = state->uid;
		root->i_gid = state->gid;
		host_refresh(root, &reply);
		sb->s_iflags |= SB_I_NOEXEC;
	} else {
		struct inode *lower = d_inode(state->lower.dentry);

		// Before the first inode, which remembers whether there are any.
		sb->s_xattr = safe_xattrs;
		// A directory can have a default access control list, and then the umask doesn't
		// count. Only ext4 knows that.
		sb->s_iflags |= SB_I_NOUMASK;
		root = plain_inode(sb, lower);
		if (IS_ERR(root))
			return PTR_ERR(root);
		dput(sb->s_root);
		sb->s_root = d_make_root(root);
		if (!sb->s_root)
			return -ENOMEM;
		sb->s_root->d_fsdata = dget(state->lower.dentry);
		sb->s_stack_depth = lower->i_sb->s_stack_depth + 1;
		sb->s_maxbytes = lower->i_sb->s_maxbytes;
		sb->s_time_gran = lower->i_sb->s_time_gran;
		sb->s_time_min = lower->i_sb->s_time_min;
		sb->s_time_max = lower->i_sb->s_time_max;
	}
	if (state->lower.dentry) {
		sb->s_iflags |= SB_I_KOTUX_FIXED;
		err = safe_guard(state);
		inode_set_flags(d_inode(sb->s_root), S_KOTUX_FIXED, S_KOTUX_FIXED);
		if (err)
			return err;
		// An administrator can get rid of the mount, for example with a lazy unmount
		// of a shared copy. The guard then stays until Linux ends, and programs find
		// no login instead of saving one to the disk.
		atomic_inc(&sb->s_active);
	}
	state->ready = true;
	return 0;
}

// While the setup script moves files between the disk and the host, a saved machine
// would hold their contents and could never go on, because the script's files would be
// stale. So there is no save until the setup tree is gone. A request waits for that.
static bool setup_done;
bool kotux_setting_up(void)
{
	return kotux_safe_roots() && !smp_load_acquire(&setup_done);
}

static void safe_kill(struct super_block *sb)
{
	struct safe_mount *state = safe_state(sb);

	kill_anon_super(sb);
	if (!state)
		return;
	if (state->ready && state->id == KOTUX_SAFE_SETUP)
		smp_store_release(&setup_done, true);
	if (!list_empty(&state->guards))
		safe_unguard(state);
	if (state->lower.dentry) {
		dput(state->lower.dentry);
		kern_unmount(state->lower.mnt);
	}
	kfree(state->rules);
	kfree(state);
}

static int safe_tree(struct fs_context *fc)
{
	return get_tree_nodev(fc, safe_fill);
}

static const struct fs_context_operations safe_context = { .get_tree = safe_tree };

static int safe_init_context(struct fs_context *fc)
{
	// Mounts are up to the host, and it only knows the users of the whole system.
	if (fc->user_ns != &init_user_ns)
		return -EPERM;
	fc->ops = &safe_context;
	return 0;
}

static struct file_system_type safe_type = {
	.name = "kotuxsafe", .init_fs_context = safe_init_context, .kill_sb = safe_kill,
	.fs_flags = FS_RENAME_DOES_D_MOVE,
};
