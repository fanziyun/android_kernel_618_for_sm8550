// SPDX-License-Identifier: GPL-2.0
#include <linux/module.h>
#include <linux/netlink.h>
#include <linux/proc_fs.h>
#include <linux/seq_file.h>
#include <net/netlink.h>
#include "millet.h"

#define NETLINK_MILLET 31
#define MILLET_USER_PORT 0xabcddcbaULL
#define MILLET_KERNEL_PORT 0x12341234ULL

static struct sock *millet_socket;
static struct proc_dir_entry *millet_dir;
static u32 ports[MILLET_COUNT];
static atomic64_t sent[MILLET_COUNT], dropped[MILLET_COUNT];
static const u8 channels[MILLET_COUNT] = {
	[MILLET_SIG] = MILLET_SIG,
	[MILLET_BINDER] = MILLET_BINDER,
	[MILLET_BINDER_ST] = MILLET_BINDER,
	[MILLET_PKG] = MILLET_PKG,
	[MILLET_HS] = MILLET_SIG,
};

bool millet_listening(enum millet_type type)
{
	return READ_ONCE(ports[channels[type]]) != 0;
}

static int send_to_port(struct millet_message *message, u32 port)
{
	u32 type = message->type;
	struct sk_buff *skb;
	struct nlmsghdr *nlh;
	int ret = -ENOMEM;

	if (!port)
		return -ENOTCONN;
	skb = nlmsg_new(sizeof(*message), GFP_ATOMIC);
	if (!skb)
		goto failed;
	nlh = nlmsg_put(skb, 0, 0, 0, sizeof(*message), 0);
	message->source = MILLET_KERNEL_PORT;
	message->destination = MILLET_USER_PORT;
	message->channel = channels[type];
	ktime_get_ts64(&message->timestamp);
	memcpy(nlmsg_data(nlh), message, sizeof(*message));
	ret = nlmsg_unicast(millet_socket, skb, port);
	if (!ret) {
		atomic64_inc(&sent[type]);
		return 0;
	}
failed:
	atomic64_inc(&dropped[type]);
	return ret;
}

int millet_send(struct millet_message *message)
{
	return send_to_port(message, READ_ONCE(ports[channels[message->type]]));
}

static void millet_receive(struct sk_buff *skb)
{
	struct nlmsghdr *nlh = nlmsg_hdr(skb);
	struct millet_request req;
	struct millet_message reply = {};
	u32 port = NETLINK_CB(skb).portid;

	if (!READ_ONCE(millet_socket) || !port || __kuid_val(NETLINK_CB(skb).creds.uid) > 1000 ||
	    !nlmsg_ok(nlh, skb->len) || nlmsg_len(nlh) < sizeof(req))
		return;
	memcpy(&req, nlmsg_data(nlh), sizeof(req));
	if (req.source != MILLET_USER_PORT || req.destination != MILLET_KERNEL_PORT ||
	    req.type >= MILLET_COUNT || !channels[req.type])
		return;

	reply.type = req.type;
	if (req.command == MILLET_REGISTER) {
		if (req.type != channels[req.type])
			return;
		reply.command = MILLET_REGISTER;
		if (!send_to_port(&reply, port))
			WRITE_ONCE(ports[req.type], port);
		return;
	}
	if (req.command != MILLET_REQUEST)
		return;
	switch (req.type) {
	case MILLET_HS:
		reply.command = MILLET_EVENT;
		millet_send(&reply);
		break;
	case MILLET_PKG:
		millet_pkg_command(req.pkg.operation, req.pkg.uid);
		break;
	case MILLET_BINDER_ST:
		millet_binder_query(req.binder_uid);
		break;
	}
}

static int millet_release(struct notifier_block *nb, unsigned long event, void *data)
{
	struct netlink_notify *notify = data;
	int i;

	if (event != NETLINK_URELEASE || notify->protocol != NETLINK_MILLET ||
	    notify->net != &init_net)
		return NOTIFY_DONE;
	for (i = 1; i < MILLET_COUNT; i++)
		cmpxchg(&ports[i], notify->portid, 0);
	return NOTIFY_OK;
}

static struct notifier_block millet_notifier = { .notifier_call = millet_release };

static int version_show(struct seq_file *m, void *v)
{
	seq_puts(m, "1\n");
	return 0;
}

static int stat_show(struct seq_file *m, void *v)
{
	int i;

	seq_puts(m, "type channel portid sent dropped\n");
	for (i = 1; i < MILLET_COUNT; i++) {
		if (channels[i])
			seq_printf(m, "%d %u %u %lld %lld\n", i, channels[i],
				   READ_ONCE(ports[channels[i]]), atomic64_read(&sent[i]),
				   atomic64_read(&dropped[i]));
	}
	return 0;
}

static int __init millet_init(void)
{
	struct netlink_kernel_cfg cfg = { .input = millet_receive };
	int ret = -ENOMEM;

	millet_dir = proc_mkdir("millet", NULL);
	if (!millet_dir)
		return -ENOMEM;
	if (!proc_create_single("version", 0444, millet_dir, version_show) ||
	    !proc_create_single("millet_stat", 0444, millet_dir, stat_show))
		goto remove_proc;
	ret = netlink_register_notifier(&millet_notifier);
	if (ret)
		goto remove_proc;
	ret = millet_events_init();
	if (ret)
		goto remove_notifier;
	ret = millet_binder_init();
	if (ret)
		goto remove_events;
	millet_socket = netlink_kernel_create(&init_net, NETLINK_MILLET, &cfg);
	if (millet_socket)
		return 0;
	ret = -EADDRINUSE;
	millet_binder_exit();
remove_events:
	millet_events_exit();
remove_notifier:
	netlink_unregister_notifier(&millet_notifier);
remove_proc:
	proc_remove(millet_dir);
	return ret;
}
module_init(millet_init);

static void __exit millet_exit(void)
{
	millet_binder_exit();
	millet_events_exit();
	netlink_kernel_release(millet_socket);
	netlink_unregister_notifier(&millet_notifier);
	proc_remove(millet_dir);
}
module_exit(millet_exit);
MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("Vermeer Millet event monitor");
