// SPDX-License-Identifier: GPL-2.0
#include <linux/netfilter.h>
#include <net/sock.h>
#include <trace/hooks/signal.h>
#include "millet.h"

static DEFINE_SPINLOCK(pkg_lock);
static u32 watched[128];
static unsigned int watch_count;
static atomic_t last_signal_pid = ATOMIC_INIT(0);

enum pkg_command { ADD_UID = 1, DEL_UID, CLEAR_ALL_UID };

static bool take_watch(u32 uid)
{
	unsigned int i;

	for (i = 0; i < watch_count; i++) {
		if (watched[i] == uid) {
			watched[i] = watched[--watch_count];
			return true;
		}
	}
	return false;
}

void millet_pkg_command(u32 operation, u32 uid)
{
	spin_lock_bh(&pkg_lock);
	if (operation == CLEAR_ALL_UID) {
		watch_count = 0;
	} else if (operation == DEL_UID) {
		take_watch(uid);
	} else if (operation == ADD_UID && uid >= 10000) {
		take_watch(uid);
		if (watch_count < ARRAY_SIZE(watched))
			watched[watch_count++] = uid;
	}
	spin_unlock_bh(&pkg_lock);
}

static unsigned int packet_event(void *priv, struct sk_buff *skb,
				 const struct nf_hook_state *state)
{
	struct millet_message msg = { .type = MILLET_PKG, .command = MILLET_EVENT };
	struct sock *sk = skb->sk;
	bool matched;
	u32 uid;

	if (!READ_ONCE(watch_count) || !millet_listening(MILLET_PKG) ||
	    !sk || !sk_fullsock(sk) || sk->sk_protocol != IPPROTO_TCP)
		return NF_ACCEPT;
	uid = __kuid_val(sk_uid(sk));
	spin_lock_bh(&pkg_lock);
	matched = take_watch(uid);
	spin_unlock_bh(&pkg_lock);
	if (matched) {
		msg.pkg.uid = uid;
		msg.uid = uid;
		millet_send(&msg);
	}
	return NF_ACCEPT;
}

#define PKG_HOOK(family, point) { .hook = packet_event, .pf = family, .hooknum = point, .priority = 226 }
static const struct nf_hook_ops pkg_hooks[] = {
	PKG_HOOK(NFPROTO_IPV4, NF_INET_LOCAL_IN),
	PKG_HOOK(NFPROTO_IPV6, NF_INET_LOCAL_IN),
};

static void signal_event(void *unused, int sig, struct task_struct *killer,
			 struct task_struct *dst)
{
	struct millet_message msg = { .type = MILLET_SIG, .command = MILLET_EVENT };
	u32 pid;

	if (sig != SIGQUIT && sig != SIGABRT && sig != SIGKILL && sig != SIGTERM)
		return;
	if (!dst || !millet_listening(MILLET_SIG) || !millet_frozen(dst))
		return;
	pid = task_tgid_nr(dst);
	if (atomic_xchg(&last_signal_pid, pid) == pid)
		return;
	msg.uid = __kuid_val(task_uid(dst));
	msg.signal.pid = pid;
	millet_send(&msg);
}

int millet_events_init(void)
{
	int ret;

	ret = nf_register_net_hooks(&init_net, pkg_hooks, ARRAY_SIZE(pkg_hooks));
	if (ret)
		return ret;
	ret = register_trace_android_vh_do_send_sig_info(signal_event, NULL);
	if (ret)
		nf_unregister_net_hooks(&init_net, pkg_hooks, ARRAY_SIZE(pkg_hooks));
	return ret;
}

void millet_events_exit(void)
{
	unregister_trace_android_vh_do_send_sig_info(signal_event, NULL);
	tracepoint_synchronize_unregister();
	nf_unregister_net_hooks(&init_net, pkg_hooks, ARRAY_SIZE(pkg_hooks));
}
