// SPDX-License-Identifier: GPL-2.0-only
/*
 * OPlus Log Core (OLC) generic netlink transport for Marble 6.6.165.
 * Adapted from vendor/oplus/kernel/dft/common/olc/olc_main.c.
 */

#define pr_fmt(fmt) "oplus_olc: " fmt

#include <linux/atomic.h>
#include <linux/capability.h>
#include <linux/cred.h>
#include <linux/errno.h>
#include <linux/uidgid.h>
#include <linux/jiffies.h>
#include <linux/kernel.h>
#include <linux/list.h>
#include <linux/module.h>
#include <linux/slab.h>
#include <linux/spinlock.h>
#include <linux/string.h>
#include <linux/timekeeping.h>
#include <net/genetlink.h>
#include <net/net_namespace.h>

#include "olc.h"

#define OLC_GENL_FAMILY_NAME		"olc"
#define OLC_GENL_FAMILY_VERSION		1
#define OLC_DEFAULT_INTERVAL_SECONDS	60U
#define OLC_MAX_EXCEPTION_NODES		128U
#define OLC_MAX_STAT_REPLY_BYTES	4096U
#define OLC_NOTIFY_INFO_MAX_LEN		255U

enum olc_attr_type {
	OLC_ATTR_UNSPEC,
	OLC_ATTR_ENABLE_REPORT,
	OLC_ATTR_STATISTIC_DATA,
	OLC_ATTR_EXCEPTION_INFO,
	OLC_ATTR_NOTIFY_USER_INFO,
	__OLC_ATTR_MAX,
	OLC_ATTR_MAX = __OLC_ATTR_MAX - 1,
};

enum olc_cmd_type {
	OLC_CMD_UNSPEC,
	OLC_CMD_ENABLE_REPORT,
	OLC_CMD_GET_RECORD,
	OLC_CMD_NEW_EXCEPTION,
	OLC_CMD_NOTIFY_USER_INFO,
	__OLC_CMD_MAX,
	OLC_CMD_MAX = __OLC_CMD_MAX - 1,
};

struct exception_element {
	u32 exception_id;
	u32 dropped;
	u64 expire;
};

struct exception_node {
	struct list_head list;
	struct exception_element data;
};

struct statistic_header {
	u32 num_elements;
	u32 element_size;
};

static DEFINE_SPINLOCK(olc_lock);
static LIST_HEAD(olc_exception_list);
static u32 olc_tracked_nodes;
static int olc_enabled = 1;
static u32 olc_user_pid;
static u64 olc_raised_count;
static u64 olc_dropped_count;
static u64 olc_sent_count;
static bool olc_ready;

static const struct nla_policy olc_genl_policy[OLC_ATTR_MAX + 1] = {
	[OLC_ATTR_ENABLE_REPORT] = { .type = NLA_U32 },
	[OLC_ATTR_STATISTIC_DATA] = {
		.type = NLA_BINARY,
		.len = OLC_MAX_STAT_REPLY_BYTES,
	},
	[OLC_ATTR_EXCEPTION_INFO] =
		NLA_POLICY_EXACT_LEN(sizeof(struct exception_info)),
	[OLC_ATTR_NOTIFY_USER_INFO] = {
		.type = NLA_NUL_STRING,
		.len = OLC_NOTIFY_INFO_MAX_LEN,
	},
};

static struct genl_family olc_genl_family;

static bool olc_genl_privileged(void)
{
	kuid_t uid = current_uid();

	return uid_eq(uid, GLOBAL_ROOT_UID) ||
	       uid_eq(uid, KUIDT_INIT(1000)) ||
	       uid_eq(uid, KUIDT_INIT(1007)) ||
	       capable(CAP_NET_ADMIN);
}

static u32 olc_sender_portid(const struct sk_buff *skb,
			     const struct genl_info *info)
{
	if (info && info->snd_portid)
		return info->snd_portid;
	if (skb)
		return nlmsg_hdr(skb)->nlmsg_pid;
	return 0;
}

static bool olc_attr_valid(const struct genl_info *info, const struct nlattr *na)
{
	const unsigned char *msg_start;
	const unsigned char *msg_end;
	const unsigned char *attr_ptr;

	if (!info || !info->nlhdr || !na)
		return false;
	if (info->nlhdr->nlmsg_len < NLMSG_HDRLEN + GENL_HDRLEN)
		return false;

	msg_start = (const unsigned char *)info->nlhdr;
	msg_end = msg_start + info->nlhdr->nlmsg_len;
	attr_ptr = (const unsigned char *)na;

	if (attr_ptr < msg_start + NLMSG_HDRLEN + GENL_HDRLEN ||
	    attr_ptr >= msg_end)
		return false;

	return nla_ok(na, (int)(msg_end - attr_ptr));
}

static int olc_netlink_enable(struct sk_buff *skb, struct genl_info *info)
{
	const struct nlattr *na;
	unsigned long flags;
	u32 val;

	u32 portid;

	if (!olc_genl_privileged())
		return -EPERM;
	if (!info || !info->attrs[OLC_ATTR_ENABLE_REPORT])
		return -EINVAL;

	na = info->attrs[OLC_ATTR_ENABLE_REPORT];
	if (!olc_attr_valid(info, na) || nla_len(na) < sizeof(u32))
		return -EINVAL;

	val = nla_get_u32(na);
	portid = olc_sender_portid(skb, info);

	spin_lock_irqsave(&olc_lock, flags);
	if (portid != 0 && (val != 0 || olc_user_pid == 0))
		olc_user_pid = portid;
	olc_enabled = val ? 1 : 0;
	spin_unlock_irqrestore(&olc_lock, flags);

	return 0;
}

static int olc_netlink_notify_user_info(struct sk_buff *skb,
					struct genl_info *info)
{
	const struct nlattr *na;
	unsigned long flags;

	u32 portid;

	if (!olc_genl_privileged())
		return -EPERM;
	if (!info || !info->attrs[OLC_ATTR_NOTIFY_USER_INFO])
		return -EINVAL;

	na = info->attrs[OLC_ATTR_NOTIFY_USER_INFO];
	if (!olc_attr_valid(info, na) || nla_len(na) <= 0)
		return -EINVAL;
	portid = olc_sender_portid(skb, info);
	if (!portid)
		return -EINVAL;

	spin_lock_irqsave(&olc_lock, flags);
	olc_user_pid = portid;
	spin_unlock_irqrestore(&olc_lock, flags);

	return 0;
}

static int olc_netlink_get_record(struct sk_buff *skb, struct genl_info *info)
{
	struct statistic_header payload_head = {
		.element_size = sizeof(struct exception_element),
	};
	struct exception_element *snapshot = NULL;
	struct exception_node *node;
	struct sk_buff *msg;
	void *msg_head;
	unsigned long flags;
	u32 count = 0;
	u32 i;
	int ret;

	if (!olc_genl_privileged())
		return -EPERM;
	if (!info)
		return -EINVAL;

	snapshot = kcalloc(OLC_MAX_EXCEPTION_NODES, sizeof(*snapshot),
			   GFP_KERNEL);
	if (!snapshot)
		return -ENOMEM;

	spin_lock_irqsave(&olc_lock, flags);
	if (olc_user_pid == 0)
		olc_user_pid = olc_sender_portid(skb, info);
	list_for_each_entry(node, &olc_exception_list, list) {
		if (count >= OLC_MAX_EXCEPTION_NODES)
			break;
		snapshot[count++] = node->data;
	}
	spin_unlock_irqrestore(&olc_lock, flags);

	payload_head.num_elements = count;

	msg = nlmsg_new(NLMSG_DEFAULT_SIZE, GFP_KERNEL);
	if (!msg) {
		ret = -ENOMEM;
		goto out_free;
	}

	msg_head = genlmsg_put_reply(msg, info, &olc_genl_family, 0,
				     OLC_CMD_GET_RECORD);
	if (!msg_head) {
		nlmsg_free(msg);
		ret = -ENOMEM;
		goto out_free;
	}

	ret = nla_put(msg, OLC_ATTR_STATISTIC_DATA, sizeof(payload_head),
		      &payload_head);
	if (ret) {
		genlmsg_cancel(msg, msg_head);
		nlmsg_free(msg);
		goto out_free;
	}

	for (i = 0; i < count; i++) {
		ret = nla_put(msg, OLC_ATTR_STATISTIC_DATA,
			      sizeof(snapshot[i]), &snapshot[i]);
		if (ret) {
			genlmsg_cancel(msg, msg_head);
			nlmsg_free(msg);
			goto out_free;
		}
	}

	genlmsg_end(msg, msg_head);
	ret = genlmsg_reply(msg, info);
	if (!ret && count) {
		spin_lock_irqsave(&olc_lock, flags);
		for (i = 0; i < count; i++) {
			if (!snapshot[i].dropped)
				continue;
			list_for_each_entry(node, &olc_exception_list, list) {
				if (node->data.exception_id == snapshot[i].exception_id) {
					u32 sub = min(node->data.dropped, snapshot[i].dropped);

					node->data.dropped -= sub;
					break;
				}
			}
		}
		spin_unlock_irqrestore(&olc_lock, flags);
	}

out_free:
	kfree(snapshot);
	return ret;
}

static const struct genl_ops olc_genl_ops[] = {
	{
		.cmd = OLC_CMD_ENABLE_REPORT,
		.flags = 0,
		.doit = olc_netlink_enable,
	},
	{
		.cmd = OLC_CMD_GET_RECORD,
		.flags = 0,
		.doit = olc_netlink_get_record,
	},
	{
		.cmd = OLC_CMD_NOTIFY_USER_INFO,
		.flags = 0,
		.doit = olc_netlink_notify_user_info,
	},
};

static struct genl_family olc_genl_family = {
	.id = 0,
	.hdrsize = 0,
	.name = OLC_GENL_FAMILY_NAME,
	.version = OLC_GENL_FAMILY_VERSION,
	.maxattr = OLC_ATTR_MAX,
	.resv_start_op = OLC_CMD_MAX + 1,
	.module = THIS_MODULE,
	.policy = olc_genl_policy,
	.ops = olc_genl_ops,
	.n_ops = ARRAY_SIZE(olc_genl_ops),
};

static int olc_flow_control_check(u32 exp_id, u32 *pid_out)
{
	struct exception_node *node;
	struct exception_node *new_node;
	unsigned long flags;
	unsigned long now = jiffies;
	int ret = -EAGAIN;

	spin_lock_irqsave(&olc_lock, flags);
	if (!olc_ready) {
		spin_unlock_irqrestore(&olc_lock, flags);
		return -ENODEV;
	}

	olc_raised_count++;
	if (pid_out)
		*pid_out = olc_user_pid;

	if (!olc_enabled) {
		olc_dropped_count++;
		spin_unlock_irqrestore(&olc_lock, flags);
		return -ECANCELED;
	}

	list_for_each_entry(node, &olc_exception_list, list) {
		if (node->data.exception_id != exp_id)
			continue;

		if (time_before(now, (unsigned long)node->data.expire)) {
			node->data.dropped++;
			olc_dropped_count++;
			spin_unlock_irqrestore(&olc_lock, flags);
			return -EAGAIN;
		}
		node->data.expire =
			(u64)(now + OLC_DEFAULT_INTERVAL_SECONDS * HZ);
		spin_unlock_irqrestore(&olc_lock, flags);
		return 0;
	}

	if (olc_tracked_nodes >= OLC_MAX_EXCEPTION_NODES) {
		olc_dropped_count++;
		spin_unlock_irqrestore(&olc_lock, flags);
		return -ENOSPC;
	}

	new_node = kzalloc(sizeof(*new_node), GFP_ATOMIC);
	if (!new_node) {
		spin_unlock_irqrestore(&olc_lock, flags);
		return -ENOMEM;
	}

	new_node->data.exception_id = exp_id;
	new_node->data.dropped = 0;
	new_node->data.expire = (u64)(now + OLC_DEFAULT_INTERVAL_SECONDS * HZ);
	list_add(&new_node->list, &olc_exception_list);
	olc_tracked_nodes++;
	ret = 0;
	spin_unlock_irqrestore(&olc_lock, flags);

	return ret;
}

static void olc_flow_control_free(void)
{
	struct exception_node *node, *next;
	unsigned long flags;

	spin_lock_irqsave(&olc_lock, flags);
	olc_ready = false;
	list_for_each_entry_safe(node, next, &olc_exception_list, list) {
		list_del(&node->list);
		kfree(node);
	}
	olc_tracked_nodes = 0;
	spin_unlock_irqrestore(&olc_lock, flags);
}

static int olc_netlink_send_msg(u32 pid, u8 cmd, int attr_type,
				const void *data, size_t len)
{
	struct sk_buff *msg;
	void *msg_head;
	unsigned long flags;
	gfp_t gfp;
	int ret;

	if (pid == 0)
		return -ENOTCONN;

	gfp = (in_atomic() || irqs_disabled() || in_interrupt()) ?
		GFP_ATOMIC : GFP_KERNEL;
	msg = genlmsg_new(nla_total_size(len), gfp);
	if (!msg)
		return -ENOMEM;

	msg_head = genlmsg_put(msg, pid, 0, &olc_genl_family, 0, cmd);
	if (!msg_head) {
		nlmsg_free(msg);
		return -ENOMEM;
	}

	ret = nla_put(msg, attr_type, len, data);
	if (ret) {
		genlmsg_cancel(msg, msg_head);
		nlmsg_free(msg);
		return ret;
	}

	genlmsg_end(msg, msg_head);
	ret = genlmsg_unicast(&init_net, msg, pid);
	if (!ret) {
		spin_lock_irqsave(&olc_lock, flags);
		olc_sent_count++;
		spin_unlock_irqrestore(&olc_lock, flags);
	}

	return ret;
}

int olc_raise_exception(struct exception_info *exp)
{
	struct timespec64 now;
	u32 pid = 0;
	int ret;

	if (!exp)
		return -EINVAL;

	if (exp->time == 0) {
		ktime_get_real_ts64(&now);
		exp->time = (u64)now.tv_sec;
	}
	exp->logParams[sizeof(exp->logParams) - 1] = '\0';

	ret = olc_flow_control_check(exp->exceptionId, &pid);
	if (ret)
		return ret;

	pr_debug("exception: id=0x%x time=%llu level=%u atomicLogs=0x%llx\n",
		 exp->exceptionId, exp->time, exp->level, exp->atomicLogs);

	if (pid == 0)
		return 0;

	return olc_netlink_send_msg(pid, OLC_CMD_NEW_EXCEPTION,
				    OLC_ATTR_EXCEPTION_INFO,
				    exp, sizeof(*exp));
}
EXPORT_SYMBOL_GPL(olc_raise_exception);

void olc_get_stats(struct olc_stats *out)
{
	unsigned long flags;

	if (!out)
		return;

	spin_lock_irqsave(&olc_lock, flags);
	out->enabled = olc_enabled;
	out->user_pid = olc_user_pid;
	out->raised = olc_raised_count;
	out->dropped = olc_dropped_count;
	out->sent = olc_sent_count;
	out->tracked_nodes = olc_tracked_nodes;
	spin_unlock_irqrestore(&olc_lock, flags);
}

static int __init olc_init(void)
{
	unsigned long flags;
	int ret;

	ret = genl_register_family(&olc_genl_family);
	if (ret) {
		pr_err("genl_register_family(%s) failed: %d\n",
		       OLC_GENL_FAMILY_NAME, ret);
		return ret;
	}

	spin_lock_irqsave(&olc_lock, flags);
	olc_ready = true;
	spin_unlock_irqrestore(&olc_lock, flags);

	ret = olc_proc_debug_init();
	if (ret)
		pr_warn("proc debug init failed: %d\n", ret);

	pr_info("initialized (genl id=%u)\n", olc_genl_family.id);
	return 0;
}

static void __exit olc_exit(void)
{
	olc_proc_debug_done();
	olc_flow_control_free();
	genl_unregister_family(&olc_genl_family);
	pr_info("unloaded\n");
}

module_init(olc_init);
module_exit(olc_exit);

MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("OPlus Log Core (OLC) driver for Marble 6.6");
