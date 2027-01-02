// SPDX-License-Identifier: GPL-2.0-only
// Who asks for a protected file. A slot holds on to the process and to its
// credentials, so neither a reused PID nor a reused address can get the identity
// of somebody else. The host hears of the end of a process, and if a slot is
// needed while all processes live, the oldest one has to be approved again.
#include <linux/cred.h>
#include <linux/file.h>
#include <linux/mm.h>
#include <linux/sched/signal.h>
#include <linux/tty.h>
#include <linux/workqueue.h>

struct safe_identity {
	struct pid *group;
	const struct cred *cred;
	u64 serial;
};
static struct safe_identity identities[256];
static DEFINE_MUTEX(identity_lock);
static void safe_reap(struct work_struct *work);
static DECLARE_DEFERRABLE_WORK(safe_reaper, safe_reap);
#define SAFE_REAP_DELAY (10 * HZ)

static bool safe_ended(const struct safe_identity *slot)
{
	bool ended;

	rcu_read_lock();
	ended = !pid_task(slot->group, PIDTYPE_TGID);
	rcu_read_unlock();
	return ended;
}

// Returns the serial number that the host should forget, or 0.
static u64 safe_forget(struct safe_identity *slot)
{
	u64 serial = slot->serial;

	if (slot->group) {
		put_pid(slot->group);
		put_cred(slot->cred);
	}
	*slot = (struct safe_identity){0};
	return serial;
}

static u64 safe_identity(bool create, u64 *forgotten)
{
	static u64 sequence;
	struct pid *group = task_tgid(current);
	const struct cred *cred = current_cred();
	struct safe_identity *slot, *use = NULL;
	u64 serial = 0;

	mutex_lock(&identity_lock);
	for (slot = identities; slot < identities + ARRAY_SIZE(identities); slot++) {
		if (slot->group == group && slot->cred == cred) {
			serial = slot->serial;
			goto out;
		}
		if (create && (!use || (use->group && !slot->group) ||
			       (use->group && slot->serial < use->serial)))
			use = slot;
	}
	if (!create)
		goto out;
	if (use->group) {
		// Prefer a process that has ended to one that is only old.
		for (slot = identities; slot < identities + ARRAY_SIZE(identities); slot++)
			if (safe_ended(slot)) {
				use = slot;
				break;
			}
		*forgotten = safe_forget(use);
	}
	use->group = get_pid(group);
	use->cred = get_cred(cred);
	serial = use->serial = ++sequence;
	schedule_delayed_work(&safe_reaper, SAFE_REAP_DELAY);
out:
	mutex_unlock(&identity_lock);
	return serial;
}

// The path of the program and its name are for display. A decision must never
// depend on them, or on the arguments of a program.
static void safe_family(struct kotux_safe_origin *origin)
{
	struct task_struct *task;

	read_lock(&tasklist_lock);
	task = pid_task(task_session(current), PIDTYPE_PID);
	origin->session = pid_nr(task_session(current));
	origin->session_start_ns = task ? task->start_boottime : 0;
	origin->session_exec = task ? task->self_exec_id : 0;
	task = current;
	for (int i = 0; i < ARRAY_SIZE(origin->ancestors) && task_tgid_nr(task) != 1; i++) {
		task = rcu_dereference_protected(task->real_parent, lockdep_is_held(&tasklist_lock));
		task = task->group_leader;
		if (!task_tgid_nr(task))
			break;
		origin->ancestors[i].tgid = task_tgid_nr(task);
		origin->ancestors[i].start_ns = task->start_boottime;
		origin->ancestors[i].exec = task->self_exec_id;
		if (!i)
			get_task_comm(origin->parent_comm, task);
	}
	read_unlock(&tasklist_lock);
	spin_lock_irq(&current->sighand->siglock);
	if (current->signal->tty)
		origin->terminal = new_encode_dev(tty_devnum(current->signal->tty));
	spin_unlock_irq(&current->sighand->siglock);
}

static int safe_origin(struct kotux_safe_origin *origin, bool create, u64 *forgotten)
{
	static atomic64_t requests = ATOMIC64_INIT(0);
	struct file *exe;
	char *path;

	// Work that the kernel does for somebody else has no process to approve. Only
	// access() looks up a name with other credentials for a moment.
	if (!current->mm || (current->flags & (PF_KTHREAD | PF_IO_WORKER)) ||
	    (create && current_cred() != current_real_cred()))
		return -EACCES;
	exe = get_mm_exe_file(current->mm);
	if (!exe)
		return -EACCES;
	path = d_path(&exe->f_path, origin->exe, sizeof(origin->exe));
	fput(exe);
	if (IS_ERR(path)) {
		// Too long to show. Say so instead of refusing.
		strscpy(origin->exe, "?", sizeof(origin->exe));
		path = origin->exe;
	}
	origin->exe_bytes = strlen(path);
	memmove(origin->exe, path, origin->exe_bytes);
	memset(origin->exe + origin->exe_bytes, 0, sizeof(origin->exe) - origin->exe_bytes);
	get_task_comm(origin->comm, current);
	origin->tgid = task_tgid_nr(current);
	origin->tid = task_pid_nr(current);
	origin->start_ns = current->group_leader->start_boottime;
	origin->exec_id = current->self_exec_id;
	origin->fsuid = __kuid_val(current_fsuid());
	origin->fsgid = __kgid_val(current_fsgid());
	safe_family(origin);
	origin->identity = safe_identity(create, forgotten);
	origin->request_id = atomic64_inc_return(&requests);
	return 0;
}
