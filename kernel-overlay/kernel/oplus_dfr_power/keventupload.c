// SPDX-License-Identifier: GPL-2.0-only
/*
 * Generic Netlink kernel event uploader ("oplus_kevent").
 * Strictly event upload ONLY — zero secureguard/rootguard.
 */
#define pr_fmt(fmt) "oplus_kevent: " fmt

#include <linux/capability.h>
#include <linux/cred.h>
#include <linux/module.h>
#include <linux/uidgid.h>
#include <linux/mutex.h>
#include <linux/skbuff.h>
#include <linux/slab.h>
#include <net/genetlink.h>
#include <net/netlink.h>

#include "dfr_stability_internal.h"

static DEFINE_MUTEX(kevent_lock);
static u32 kevent_portid;

static const struct nla_policy kevent_genl_policy[OPLUS_KEVENT_ATTR_MAX + 1] = {
	[OPLUS_KEVENT_ATTR_PID] = { .type = NLA_U32 },
	[OPLUS_KEVENT_ATTR_PACKET] = { .type = NLA_BINARY,
				       .len = sizeof(struct kernel_packet_info) + OPLUS_KEVENT_MAX_PAYLOAD },
	[OPLUS_KEVENT_ATTR_TAG] = { .type = NLA_NUL_STRING, .len = 31 },
	[OPLUS_KEVENT_ATTR_EVENT_ID] = { .type = NLA_NUL_STRING, .len = 19 },
	[OPLUS_KEVENT_ATTR_PAYLOAD] = { .type = NLA_BINARY, .len = OPLUS_KEVENT_MAX_PAYLOAD },
};

static struct genl_family oplus_kevent_genl_family;

int kevent_send_to_user(struct kernel_packet_info *userinfo)
{
	struct sk_buff *skb;
	void *head;
	size_t total_len;
	u32 portid;
	int ret;

	if (!userinfo || userinfo->payload_length >= OPLUS_KEVENT_MAX_PAYLOAD)
		return -EINVAL;

	mutex_lock(&kevent_lock);
	portid = kevent_portid;
	if (!portid) {
		mutex_unlock(&kevent_lock);
		return 0;
	}

	total_len = sizeof(*userinfo) + userinfo->payload_length;
	skb = genlmsg_new(nla_total_size(total_len), GFP_KERNEL);
	if (!skb) {
		mutex_unlock(&kevent_lock);
		return -ENOMEM;
	}

	head = genlmsg_put(skb, portid, 0, &oplus_kevent_genl_family,
			   0, OPLUS_KEVENT_CMD_UPLOAD);
	if (!head) {
		nlmsg_free(skb);
		mutex_unlock(&kevent_lock);
		return -ENOBUFS;
	}

	ret = nla_put(skb, OPLUS_KEVENT_ATTR_PACKET, total_len, userinfo);
	if (ret) {
		nlmsg_free(skb);
		mutex_unlock(&kevent_lock);
		return ret;
	}

	genlmsg_end(skb, head);
	ret = genlmsg_unicast(&init_net, skb, portid);
	mutex_unlock(&kevent_lock);
	return ret;
}
EXPORT_SYMBOL_GPL(kevent_send_to_user);

static int kevent_cmd_register(struct sk_buff *skb, struct genl_info *info)
{
	struct nlattr *pid_attr;
	u32 portid;

	if (!skb || !info)
		return -EINVAL;
	if (!uid_eq(current_uid(), GLOBAL_ROOT_UID) &&
	    !uid_eq(current_uid(), KUIDT_INIT(1000)) &&
	    !uid_eq(current_uid(), KUIDT_INIT(1007)) &&
	    !capable(CAP_NET_ADMIN))
		return -EPERM;

	pid_attr = info->attrs[OPLUS_KEVENT_ATTR_PID];
	if (pid_attr) {
		if (nla_len(pid_attr) < sizeof(u32))
			return -EINVAL;
		portid = nla_get_u32(pid_attr);
	} else {
		portid = info->snd_portid;
	}
	if (!portid)
		return -EINVAL;

	mutex_lock(&kevent_lock);
	kevent_portid = portid;
	mutex_unlock(&kevent_lock);
	return 0;
}

static const struct genl_ops kevent_genl_ops[] = {
	{
		.cmd = OPLUS_KEVENT_CMD_REGISTER,
		.flags = 0,
		.doit = kevent_cmd_register,
	},
};

static struct genl_family oplus_kevent_genl_family = {
	.name = OPLUS_KEVENT_FAMILY_NAME,
	.version = OPLUS_KEVENT_FAMILY_VERSION,
	.maxattr = OPLUS_KEVENT_ATTR_MAX,
	.policy = kevent_genl_policy,
	.module = THIS_MODULE,
	.ops = kevent_genl_ops,
	.n_ops = ARRAY_SIZE(kevent_genl_ops),
	.resv_start_op = __OPLUS_KEVENT_CMD_MAX,
};

int dfr_keventupload_init(void)
{
	int ret;

	ret = genl_register_family(&oplus_kevent_genl_family);
	if (ret)
		pr_err("genl_register_family failed: %d\n", ret);
	return ret;
}

void dfr_keventupload_exit(void)
{
	genl_unregister_family(&oplus_kevent_genl_family);
	mutex_lock(&kevent_lock);
	kevent_portid = 0;
	mutex_unlock(&kevent_lock);
}
