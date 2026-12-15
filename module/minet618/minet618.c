// SPDX-License-Identifier: GPL-2.0
// Vermeer minet ABI reconstructed from the K70 5.15 module.
#include <linux/suspend.h>
#include <linux/netfilter.h>
#include <net/ip.h>
#include <net/ipv6.h>
#include <net/netfilter/nf_conntrack.h>
#include <linux/module.h>
#include <net/genetlink.h>

enum minet_cmd {
	APP_SET = 1, TC_ENABLE = 3, TC_LIST = 5, TC_QUERY = 6, TC_REPLY = 7,
};

struct rule {
	u32 uid;
	u8 type;
} __packed;

struct change {
	u8 type;
	u8 op;
	u16 reserved;
	u32 uid;
};

// genl serializes these operations (parallel_ops is disabled).
static struct {
	u32 version;
	u32 count;
	struct rule entries[512];
} rules = { .version = 1 };

static struct {
	u32 enabled;
	u32 mask, white_mark, black_mark, user_offset, app_start;
	u32 version;
	u32 timeout;
	char label[28], iface[16];
	u8 mask_bytes[16];
} status = {
	.version = 1, .timeout = 3, .label = "tc_high", .iface = "wlan0",
	.mask_bytes = { [0 ... 5] = 0xff },
};

static struct genl_family family;

struct flow {
	u8 protocol, reserved;
	u16 family, remote_port, local_port;
	struct in6_addr remote, local;
	u32 rx_packets, rx_bytes, tx_packets, tx_bytes;
};

struct report {
	u16 version, reserved;
	u32 uid;
	u16 count, padding;
	struct flow flows[];
};

struct idle_event {
	char label[28];
	u8 active, padding[3];
	u64 timestamp;
	u32 uid, reserved;
};

static_assert(sizeof(struct flow) == 56);
static_assert(sizeof(struct report) == 12);
static_assert(sizeof(struct idle_event) == 48);
static_assert(sizeof(status) == 92);

static DEFINE_SPINLOCK(packet_lock);
static struct idle_event idle = { .label = "tc_high" };
static u64 deadline;
static void expire(struct work_struct *work);
static DECLARE_DELAYED_WORK(idle_work, expire);

static void notify(u8 cmd, const void *data, size_t len, gfp_t flags)
{
	struct sk_buff *skb = genlmsg_new(nla_total_size(len), flags);
	void *header;

	if (!skb)
		return;
	header = genlmsg_put(skb, 0, 0, &family, 0, cmd);
	if (!header || nla_put(skb, 1, len, data)) {
		nlmsg_free(skb);
		return;
	}
	genlmsg_end(skb, header);
	genlmsg_multicast(&family, skb, 0, 0, flags);
}

// A packet can arrive after expiry but before the worker runs on resume.
static void report_expiry(u64 now)
{
	if (idle.active && now >= deadline) {
		idle.active = 0;
		idle.timestamp = deadline;
		notify(4, &idle, sizeof(idle), GFP_ATOMIC);
	}
}

static void activity(u32 uid)
{
	u64 now = ktime_get_boottime_ns();

	report_expiry(now);
	deadline = now + status.timeout * NSEC_PER_SEC;
	if (!idle.active) {
		idle.active = 1;
		idle.uid = uid;
		idle.timestamp = now;
		notify(4, &idle, sizeof(idle), GFP_ATOMIC);
		mod_delayed_work(system_wq, &idle_work, status.timeout * HZ);
	}
}

static void expire(struct work_struct *work)
{
	u64 now;

	spin_lock_bh(&packet_lock);
	now = ktime_get_boottime_ns();
	report_expiry(now);
	if (idle.active)
		mod_delayed_work(system_wq, &idle_work, nsecs_to_jiffies(deadline - now) + 1);
	spin_unlock_bh(&packet_lock);
}

static int resume(struct notifier_block *nb, unsigned long event, void *unused)
{
	if (event == PM_POST_SUSPEND && READ_ONCE(status.enabled))
		mod_delayed_work(system_wq, &idle_work, 0);
	return NOTIFY_DONE;
}

static struct notifier_block pm = { .notifier_call = resume };

#define MAX_APPS 1024
#define MAX_SAMPLES 8192
#define REPORT_BATCH 128
struct sample {
	struct list_head node;
	struct flow flow;
};

struct app {
	u32 uid;
	struct list_head samples;
};

static struct app apps[MAX_APPS];
static unsigned int app_count, sample_count;

static struct app *find_app(u32 uid)
{
	unsigned int i;

	for (i = 0; i < app_count; i++)
		if (apps[i].uid == uid)
			return &apps[i];
	return NULL;
}

static void remove_app(struct app *app)
{
	struct sample *entry, *next;

	list_for_each_entry_safe(entry, next, &app->samples, node) {
		list_del(&entry->node);
		kfree(entry);
		sample_count--;
	}
	app_count--;
	if (app != &apps[app_count]) {
		app->uid = apps[app_count].uid;
		list_splice_init(&apps[app_count].samples, &app->samples);
	}
}

static int set_apps(struct nlattr *attr)
{
	const struct {
		u16 version, op;
		u32 count;
		u32 uids[];
	} *request = nla_data(attr);
	struct app *app;
	unsigned int i, previous;
	int err = 0;

	if (nla_len(attr) < sizeof(*request) || request->version != 1 ||
	    request->op < 1 || request->op > 3 ||
	    nla_len(attr) != struct_size(request, uids, request->count))
		return -EINVAL;
	spin_lock_bh(&packet_lock);
	previous = app_count;
	if (request->op == 3) {
		while (app_count)
			remove_app(&apps[app_count - 1]);
	} else {
		for (i = 0; i < request->count; i++) {
			app = find_app(request->uids[i]);
			if (request->op == 2) {
				if (app)
					remove_app(app);
				continue;
			}
			if (app)
				continue;
			if (app_count == MAX_APPS) {
				app_count = previous;
				err = -ENOSPC;
				break;
			}
			app = &apps[app_count++];
			app->uid = request->uids[i];
			INIT_LIST_HEAD(&app->samples);
		}
	}
	spin_unlock_bh(&packet_lock);
	return err;
}

static void account(struct app *app, const struct flow *key, bool input, u32 bytes)
{
	struct sample *entry;

	// K70 groups by remote endpoint, even across local ephemeral ports.
	list_for_each_entry(entry, &app->samples, node) {
		if (entry->flow.protocol == key->protocol && entry->flow.family == key->family &&
		    entry->flow.remote_port == key->remote_port &&
		    ipv6_addr_equal(&entry->flow.remote, &key->remote))
			goto found;
	}
	if (sample_count >= MAX_SAMPLES)
		return;
	entry = kmalloc(sizeof(*entry), GFP_ATOMIC);
	if (!entry)
		return;
	entry->flow = *key;
	list_add_tail(&entry->node, &app->samples);
	sample_count++;
found:
	if (input) {
		entry->flow.rx_packets++;
		entry->flow.rx_bytes += bytes;
	} else {
		entry->flow.tx_packets++;
		entry->flow.tx_bytes += bytes;
	}
}

static void flush_flows(struct work_struct *work);
static DECLARE_DELAYED_WORK(flow_work, flush_flows);
static DEFINE_MUTEX(app_lock);

static void flush_flows(struct work_struct *work)
{
	struct report *msg;
	struct sample *entry, *next;
	unsigned int i;

	mutex_lock(&app_lock);
	if (!app_count) {
		mutex_unlock(&app_lock);
		return;
	}
	msg = kzalloc(struct_size(msg, flows, REPORT_BATCH), GFP_KERNEL);
	if (!msg)
		goto done;
	msg->version = 1;
	for (i = 0; i < app_count; i++) {
		LIST_HEAD(batch);

		spin_lock_bh(&packet_lock);
		list_splice_init(&apps[i].samples, &batch);
		spin_unlock_bh(&packet_lock);
		msg->uid = apps[i].uid;
		msg->count = 0;
		list_for_each_entry_safe(entry, next, &batch, node) {
			msg->flows[msg->count++] = entry->flow;
			list_del(&entry->node);
			kfree(entry);
			if (msg->count == REPORT_BATCH || list_empty(&batch)) {
				spin_lock_bh(&packet_lock);
				sample_count -= msg->count;
				spin_unlock_bh(&packet_lock);
				notify(2, msg, struct_size(msg, flows, msg->count), GFP_KERNEL);
				msg->count = 0;
			}
		}
	}
	kfree(msg);
done:
	mutex_unlock(&app_lock);
	schedule_delayed_work(&flow_work, 5 * HZ);
}

static bool public_v4(__be32 address)
{
	u32 ip = ntohl(address);

	return (ip >> 24) != 10 && (ip >> 24) != 127 &&
	       (ip >> 20) != 0xac1 && (ip >> 16) != 0xc0a8 &&
	       (ip >> 16) != 0xa9fe && (ip >> 28) != 14 && ip != U32_MAX;
}

static bool parse_flow(struct sk_buff *skb, bool input, struct flow *key)
{
	int offset = skb_network_offset(skb);
	__be16 buffer[2], *ports;

	if (key->family == AF_INET) {
		struct iphdr tmp, *ip = skb_header_pointer(skb, offset, sizeof(tmp), &tmp);

		if (!ip || ip->ihl < 5 || (ip->frag_off & htons(IP_OFFSET)))
			return false;
		key->remote.s6_addr32[0] = input ? ip->saddr : ip->daddr;
		if (!public_v4(key->remote.s6_addr32[0]))
			return false;
		key->local.s6_addr32[0] = input ? ip->daddr : ip->saddr;
		key->protocol = ip->protocol;
		offset += ip->ihl * 4;
	} else {
		struct ipv6hdr tmp, *ip = skb_header_pointer(skb, offset, sizeof(tmp), &tmp);

		if (!ip)
			return false;
		key->remote = input ? ip->saddr : ip->daddr;
		key->local = input ? ip->daddr : ip->saddr;
		key->protocol = ip->nexthdr;
		offset += sizeof(*ip);
	}
	if (key->protocol != IPPROTO_TCP && key->protocol != IPPROTO_UDP)
		return false;
	ports = skb_header_pointer(skb, offset, sizeof(buffer), buffer);
	if (!ports)
		return false;
	key->remote_port = ntohs(ports[input ? 0 : 1]);
	key->local_port = ntohs(ports[input ? 1 : 0]);
	return true;
}

// Keep the UID association outside nf_conn, whose vendor fields differ by build.
static struct {
	const struct nf_conn *ct;
	u32 id, uid;
} owners[4096];

static unsigned int observe(void *priv, struct sk_buff *skb, const struct nf_hook_state *state)
{
	bool input = state->hook == NF_INET_LOCAL_IN;
	struct flow key = { .family = state->pf };
	struct sock *sk;
	enum ip_conntrack_info info;
	struct nf_conn *ct;
	struct app *app;
	u32 uid = U32_MAX, index, i;

	if (!READ_ONCE(app_count) &&
	    (!READ_ONCE(status.enabled) || !READ_ONCE(rules.count)))
		return NF_ACCEPT;
	if (!parse_flow(skb, input, &key))
		return NF_ACCEPT;
	sk = skb_to_full_sk(skb);
	if (sk && sk_fullsock(sk))
		uid = __kuid_val(READ_ONCE(sk->sk_uid));
	ct = nf_ct_get(skb, &info);
	spin_lock_bh(&packet_lock);
	if (ct && info != IP_CT_UNTRACKED) {
		index = hash_ptr(ct, 12);
		if (!input && uid != U32_MAX) {
			owners[index].ct = ct;
			owners[index].id = nf_ct_get_id(ct);
			owners[index].uid = uid;
		} else if (input && uid == U32_MAX && owners[index].ct == ct &&
			   owners[index].id == nf_ct_get_id(ct)) {
			uid = owners[index].uid;
		}
	}
	if (uid != U32_MAX) {
		if (input && status.enabled && state->in &&
		    !strncmp(state->in->name, status.iface, IFNAMSIZ)) {
			for (i = 0; i < rules.count; i++) {
				if (rules.entries[i].uid == uid && (rules.entries[i].type & 1)) {
					activity(uid);
					break;
				}
			}
		}
		app = find_app(uid);
		if (app)
			account(app, &key, input, skb->len);
	}
	spin_unlock_bh(&packet_lock);
	return NF_ACCEPT;
}

#define OBSERVE(family, point, order) \
	{ .hook = observe, .pf = family, .hooknum = point, .priority = order }
static const struct nf_hook_ops hooks[] = {
	OBSERVE(AF_INET, NF_INET_LOCAL_IN, 1),
	OBSERVE(AF_INET, NF_INET_LOCAL_OUT, -1),
	OBSERVE(AF_INET6, NF_INET_LOCAL_IN, 1),
	OBSERVE(AF_INET6, NF_INET_LOCAL_OUT, -1),
};

static int reply(struct genl_info *info, int attr, const void *data, size_t len)
{
	struct sk_buff *skb = genlmsg_new(nla_total_size(len), GFP_KERNEL);
	void *header;

	if (!skb)
		return -ENOMEM;
	header = genlmsg_put_reply(skb, info, &family, 0, TC_REPLY);
	if (!header || nla_put(skb, attr, len, data)) {
		nlmsg_free(skb);
		return -EMSGSIZE;
	}
	genlmsg_end(skb, header);
	return genlmsg_reply(skb, info);
}

static int query(struct genl_info *info)
{
	u32 parts = 3;
	int err;

	err = reply(info, 3, &status, sizeof(status));
	if (err)
		return err;
	err = reply(info, 4, &rules, offsetof(typeof(rules), entries) +
		    rules.count * sizeof(struct rule));
	if (err)
		return err;
	return reply(info, 2, &parts, sizeof(parts));
}

static int update(const struct change *change)
{
	u32 index;

	if (change->type > 15)
		return -EINVAL;
	if (change->op == 3) {
		rules.count = 0;
		return 0;
	}
	for (index = 0; index < rules.count; index++)
		if (rules.entries[index].uid == change->uid)
			break;
	if (change->op == 2) {
		if (index == rules.count)
			return -ENOENT;
		rules.entries[index].type &= ~change->type;
		if (rules.entries[index].type)
			return 0;
		rules.count--;
		memmove(&rules.entries[index], &rules.entries[index + 1],
			(rules.count - index) * sizeof(struct rule));
		return 0;
	}
	if (change->op != 1)
		return -EINVAL;
	if (index < rules.count) {
		rules.entries[index].type |= change->type;
		return 0;
	}
	if (index == ARRAY_SIZE(rules.entries))
		return -ENOSPC;
	rules.entries[index].uid = change->uid;
	rules.entries[index].type = change->type;
	rules.count++;
	return 0;
}

static int dispatch(struct sk_buff *skb, struct genl_info *info)
{
	struct nlattr *attr = info->attrs[1];
	u32 result[3] = {};
	struct change change;
	int err;

	if (!attr)
		return -EINVAL;
	switch (info->genlhdr->cmd) {
	case APP_SET:
		mutex_lock(&app_lock);
		err = set_apps(attr);
		if (!err && app_count)
			schedule_delayed_work(&flow_work, 5 * HZ);
		mutex_unlock(&app_lock);
		return err;
	case TC_ENABLE:
		if (nla_len(attr) != offsetof(typeof(status), version) || nla_get_u32(attr) > 1)
			return -EINVAL;
		spin_lock_bh(&packet_lock);
		if (status.enabled && nla_get_u32(attr)) {
			result[1] = 1;
		} else if (nla_get_u32(attr)) {
			nla_memcpy(&status, attr, nla_len(attr));
			activity(0);
		} else {
			status.enabled = 0;
			rules.count = 0;
			idle.active = 0;
		}
		spin_unlock_bh(&packet_lock);
		if (!status.enabled)
			cancel_delayed_work_sync(&idle_work);
		result[0] = status.enabled;
		return reply(info, 1, result, sizeof(result));
	case TC_LIST:
		if (nla_len(attr) != sizeof(change))
			return -EINVAL;
		nla_memcpy(&change, attr, sizeof(change));
		spin_lock_bh(&packet_lock);
		err = update(&change);
		spin_unlock_bh(&packet_lock);
		return err;
	case TC_QUERY:
		return query(info);
	default:
		return -EOPNOTSUPP;
	}
}

static const struct nla_policy policy[5] = {
	[1] = { .type = NLA_BINARY, .len = 4096 },
};

#define MINET_OP(id) { .cmd = id, .flags = GENL_ADMIN_PERM, .doit = dispatch }
static const struct genl_ops ops[] = {
	MINET_OP(APP_SET), MINET_OP(TC_ENABLE), MINET_OP(TC_LIST), MINET_OP(TC_QUERY),
};
static const struct genl_multicast_group groups[] = {
	{ .name = "minet_event" },
};
static struct genl_family family = {
	.name = "minet_genl",
	.version = 1,
	.maxattr = ARRAY_SIZE(policy) - 1,
	.policy = policy,
	.module = THIS_MODULE,
	.ops = ops,
	.n_ops = ARRAY_SIZE(ops),
	.mcgrps = groups,
	.n_mcgrps = ARRAY_SIZE(groups),
};

static int __init minet_init(void)
{
	int err = nf_register_net_hooks(&init_net, hooks, ARRAY_SIZE(hooks));

	if (err)
		return err;
	err = register_pm_notifier(&pm);
	if (err)
		goto remove_hooks;
	err = genl_register_family(&family);
	if (err) {
		unregister_pm_notifier(&pm);
		disable_delayed_work_sync(&idle_work);
		goto remove_hooks;
	}
	return 0;
remove_hooks:
	nf_unregister_net_hooks(&init_net, hooks, ARRAY_SIZE(hooks));
	synchronize_net();
	return err;
}

static void __exit minet_exit(void)
{
	nf_unregister_net_hooks(&init_net, hooks, ARRAY_SIZE(hooks));
	synchronize_net();
	unregister_pm_notifier(&pm);
	disable_delayed_work_sync(&flow_work);
	disable_delayed_work_sync(&idle_work);
	genl_unregister_family(&family);
	while (app_count)
		remove_app(&apps[app_count - 1]);
}

module_init(minet_init);
module_exit(minet_exit);
MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("Vermeer minet flow accounting and idle notifications");
