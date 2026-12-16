// SPDX-License-Identifier: GPL-2.0
#include <linux/hashtable.h>
#include <linux/ktime.h>
#include <linux/netfilter.h>
#include <linux/slab.h>
#include <net/sock.h>
#include <trace/hooks/sched.h>
#include <trace/hooks/signal.h>
#include "millet.h"

struct pkg_watch {
	u32 uid;
	u64 pending;
};

static DEFINE_SPINLOCK(pkg_lock);
static struct pkg_watch watched[128];
static unsigned int watch_count;
static u64 next_attempt;

enum pkg_command { ADD_UID = 1, DEL_UID, CLEAR_ALL_UID };

static struct pkg_watch *find_watch(u32 uid)
{
	unsigned int i;

	for (i = 0; i < watch_count; i++)
		if (watched[i].uid == uid)
			return &watched[i];
	return NULL;
}

static void remove_watch(struct pkg_watch *watch)
{
	*watch = watched[--watch_count];
}

void millet_pkg_command(u32 operation, u32 uid)
{
	struct pkg_watch *watch;

	spin_lock_bh(&pkg_lock);
	if (operation == CLEAR_ALL_UID) {
		watch_count = 0;
		goto out;
	}
	watch = find_watch(uid);
	if (operation == DEL_UID && watch) {
		remove_watch(watch);
	} else if (operation == ADD_UID && uid >= 10000) {
		if (!watch && watch_count < ARRAY_SIZE(watched))
			watch = &watched[watch_count++];
		if (watch)
			*watch = (struct pkg_watch){ .uid = uid };
	}
out:
	spin_unlock_bh(&pkg_lock);
}

static unsigned int packet_event(void *priv, struct sk_buff *skb,
				 const struct nf_hook_state *state)
{
	struct millet_message msg = { .type = MILLET_PKG, .command = MILLET_EVENT };
	struct sock *sk = skb->sk;
	struct pkg_watch *watch;
	u64 attempt;
	u32 uid;
	int ret;

	if (!READ_ONCE(watch_count) || !millet_listening(MILLET_PKG) ||
	    !sk || !sk_fullsock(sk) || sk->sk_protocol != IPPROTO_TCP)
		return NF_ACCEPT;
	uid = __kuid_val(sk_uid(sk));
	spin_lock_bh(&pkg_lock);
	watch = find_watch(uid);
	if (!watch || watch->pending) {
		spin_unlock_bh(&pkg_lock);
		return NF_ACCEPT;
	}
	attempt = ++next_attempt;
	watch->pending = attempt;
	spin_unlock_bh(&pkg_lock);

	msg.pkg.uid = uid;
	msg.uid = uid;
	ret = millet_send(&msg);

	/* A concurrent command can move, remove or rearm this UID during send. */
	spin_lock_bh(&pkg_lock);
	watch = find_watch(uid);
	if (watch && watch->pending == attempt) {
		if (ret)
			watch->pending = 0;
		else
			remove_watch(watch);
	}
	spin_unlock_bh(&pkg_lock);
	return NF_ACCEPT;
}

#define PKG_HOOK(family, point) { .hook = packet_event, .pf = family, .hooknum = point, .priority = 226 }
static const struct nf_hook_ops pkg_hooks[] = {
	PKG_HOOK(NFPROTO_IPV4, NF_INET_LOCAL_IN),
	PKG_HOOK(NFPROTO_IPV6, NF_INET_LOCAL_IN),
};

static DEFINE_SPINLOCK(signal_lock);
static DEFINE_HASHTABLE(signal_history, 8);

struct signal_record {
	struct hlist_node node;
	struct task_struct *leader;
	u64 freeze_start;
	u64 sent_at;
};

static struct signal_record *find_signal(struct task_struct *leader)
{
	struct signal_record *record;

	hash_for_each_possible(signal_history, record, node, (unsigned long)leader)
		if (record->leader == leader)
			return record;
	return NULL;
}

/* The leader's address identifies a process even when a PID is reused. */
static void forget_signal(void *unused, struct task_struct *task)
{
	struct signal_record *record;
	unsigned long flags;
	unsigned int bucket = hash_min((unsigned long)task, HASH_BITS(signal_history));

	/* This hook also runs for every unrelated thread on the system. */
	if (hlist_empty(&signal_history[bucket]))
		return;
	spin_lock_irqsave(&signal_lock, flags);
	record = find_signal(task);
	if (record)
		hash_del(&record->node);
	spin_unlock_irqrestore(&signal_lock, flags);
	kfree(record);
}

static u64 freeze_start(struct task_struct *task)
{
	struct cgroup *cgrp;
	unsigned int seq;
	u64 start;

	rcu_read_lock();
	cgrp = task_dfl_cgroup(task);
	do {
		seq = read_seqcount_begin(&cgrp->freezer.freeze_seq);
		start = test_bit(CGRP_FREEZE, &cgrp->flags) ?
			cgrp->freezer.freeze_start_nsec : 0;
	} while (read_seqcount_retry(&cgrp->freezer.freeze_seq, seq));
	rcu_read_unlock();
	return start;
}

static void signal_event(void *unused, int sig, struct task_struct *killer,
			 struct task_struct *dst)
{
	struct millet_message msg = { .type = MILLET_SIG, .command = MILLET_EVENT };
	struct task_struct *leader;
	struct signal_record *record;
	unsigned long flags;
	u64 start, now;

	if (sig != SIGQUIT && sig != SIGABRT && sig != SIGKILL && sig != SIGTERM)
		return;
	if (!dst || !millet_listening(MILLET_SIG) || !millet_frozen(dst))
		return;
	leader = READ_ONCE(dst->group_leader);
	spin_lock_irqsave(&signal_lock, flags);
	start = freeze_start(dst);
	now = ktime_get_ns();
	record = find_signal(leader);
	/* Freezers outside cgroup v2 have no cycle timestamp. */
	if (record && start == record->freeze_start &&
	    (start || now - record->sent_at < 100 * NSEC_PER_MSEC)) {
		spin_unlock_irqrestore(&signal_lock, flags);
		return;
	}
	if (!record) {
		record = kmalloc(sizeof(*record), GFP_ATOMIC);
		if (record) {
			record->leader = leader;
			hash_add(signal_history, &record->node, (unsigned long)leader);
		}
	}
	if (record) {
		record->freeze_start = start;
		record->sent_at = now;
	}
	spin_unlock_irqrestore(&signal_lock, flags);

	msg.uid = __kuid_val(task_uid(dst));
	msg.signal.pid = task_tgid_nr(dst);
	if (millet_send(&msg)) {
		spin_lock_irqsave(&signal_lock, flags);
		record = find_signal(leader);
		if (record && record->freeze_start == start && record->sent_at == now) {
			hash_del(&record->node);
			kfree(record);
		}
		spin_unlock_irqrestore(&signal_lock, flags);
	}
}

int millet_events_init(void)
{
	int ret;

	ret = nf_register_net_hooks(&init_net, pkg_hooks, ARRAY_SIZE(pkg_hooks));
	if (ret)
		return ret;
	ret = register_trace_android_vh_free_task(forget_signal, NULL);
	if (ret)
		goto remove_hooks;
	ret = register_trace_android_vh_do_send_sig_info(signal_event, NULL);
	if (!ret)
		return 0;
	unregister_trace_android_vh_free_task(forget_signal, NULL);
	tracepoint_synchronize_unregister();
remove_hooks:
	nf_unregister_net_hooks(&init_net, pkg_hooks, ARRAY_SIZE(pkg_hooks));
	return ret;
}

void millet_events_exit(void)
{
	struct signal_record *record;
	struct hlist_node *tmp;
	unsigned int bucket;

	unregister_trace_android_vh_do_send_sig_info(signal_event, NULL);
	unregister_trace_android_vh_free_task(forget_signal, NULL);
	tracepoint_synchronize_unregister();
	hash_for_each_safe(signal_history, bucket, tmp, record, node) {
		hash_del(&record->node);
		kfree(record);
	}
	nf_unregister_net_hooks(&init_net, pkg_hooks, ARRAY_SIZE(pkg_hooks));
}
