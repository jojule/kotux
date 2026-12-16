// SPDX-License-Identifier: GPL-2.0-only
// Save the name of the task that called listen(), not host forwarding state.
// The inet listener bucket lock serializes changes for a given port.
#include <linux/hashtable.h>
#include <linux/sched.h>
#include <net/sock.h>

extern void kotux_listener(unsigned short, const char *);

struct listener {
	struct hlist_node link;
	struct sock *sk;
	unsigned short port;
	char name[TASK_COMM_LEN];
};
static DEFINE_HASHTABLE(listeners, 8);
static DEFINE_SPINLOCK(listeners_lock);

void kotux_listener_change(struct sock *sk, bool add)
{
	struct listener *entry;
	const char *name = NULL;
	unsigned short port = sk->sk_num;

	// The relay connects to 127.0.0.1 in the initial network namespace.
	if (add && (sk->sk_protocol != IPPROTO_TCP || sk->sk_family != AF_INET ||
	    !net_eq(sock_net(sk), &init_net) ||
	    (sk->sk_rcv_saddr && sk->sk_rcv_saddr != htonl(INADDR_LOOPBACK)) ||
	    (sk->sk_bound_dev_if && sk->sk_bound_dev_if != LOOPBACK_IFINDEX)))
		return;

	spin_lock(&listeners_lock);
	if (add) {
		entry = kmalloc(sizeof(*entry), GFP_ATOMIC);
		if (entry) {
			entry->sk = sk;
			entry->port = port;
			strscpy(entry->name, current->group_leader->comm, sizeof(entry->name));
			hash_add(listeners, &entry->link, port);
			name = entry->name;
		}
	} else {
		// SO_REUSEPORT may leave another listener on the same port.
		struct hlist_node *tmp;
		bool found = false;
		hash_for_each_possible_safe(listeners, entry, tmp, link, port) {
			if (entry->sk == sk) {
				found = true;
				hash_del(&entry->link);
				kfree(entry);
			} else if (entry->port == port) {
				name = entry->name;
			}
		}
		if (!found) {
			spin_unlock(&listeners_lock);
			return;
		}
	}
	kotux_listener(port, name);
	spin_unlock(&listeners_lock);
}

// A new host process has no listeners of its own. Republish guest metadata
// before the other CPUs resume, without opening any native sockets.
void kotux_ports_rebind(void)
{
	struct listener *entry;
	unsigned int bucket;
	hash_for_each(listeners, bucket, entry, link)
		kotux_listener(entry->port, entry->name);
}
