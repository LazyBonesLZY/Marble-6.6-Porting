// SPDX-License-Identifier: GPL-2.0-only
/*
 * Standby diagnostics Generic Netlink family ("standby_netlink").
 * Linux 6.6 compliant: sets .module, .resv_start_op, strict nla_policy
 * and explicit nla_len() validation.
 */
#define pr_fmt(fmt) "standby_netlink: " fmt

#include <linux/capability.h>
#include <linux/cred.h>
#include <linux/kernel.h>
#include <linux/uidgid.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/skbuff.h>
#include <linux/slab.h>
#include <net/genetlink.h>
#include <net/netlink.h>

#include "oplus_dfr_power_internal.h"

#define STANDBY_NETLINK_FAMILY		"standby_netlink"
#define STANDBY_NETLINK_FAMILY_VERSION	1

enum standby_genl_commands {
	STANDBY_GENL_CMD_UNSPEC = 0,
	STANDBY_GENL_CMD_CHANGE_SWITCH,
	STANDBY_GENL_CMD_REQUEST,
	STANDBY_GENL_CMD_REPLY,
	__STANDBY_GENL_CMD_MAX,
};
#define STANDBY_GENL_CMD_MAX (__STANDBY_GENL_CMD_MAX - 1)

enum {
	OPTION_CLOSE_SWITCH = 0,
	OPTION_OPEN_SWITCH = 1,
	OPTION_REQUEST_INFO = 2,
};

enum {
	STANDBY_GENL_ATTR_UNSPEC = 0,
	STANDBY_GENL_ATTR_OPTION_TYPE,
	STANDBY_GENL_ATTR_INFO_TYPE,
	__STANDBY_GENL_ATTR_MAX,
};
#define STANDBY_GENL_ATTR_MAX (__STANDBY_GENL_ATTR_MAX - 1)

enum standby_info_type {
	STANDBY_GENL_INFO_UNSPEC = 0,
	STANDBY_GENL_INFO_SMP2P = BIT(0),
	STANDBY_GENL_INFO_CLOCK = BIT(1),
	STANDBY_GENL_INFO_REGS = BIT(2),
	__STANDBY_GENL_INFO_MAX = BIT(3),
};
#define FUNC_TYPE_MASK (__STANDBY_GENL_INFO_MAX - 1)

static DEFINE_MUTEX(standby_nl_lock);
static u32 standby_info_switch;

static struct genl_family standby_genl_family;

static const struct nla_policy standby_genl_policy[STANDBY_GENL_ATTR_MAX + 1] = {
	[STANDBY_GENL_ATTR_OPTION_TYPE] = { .type = NLA_U32 },
	[STANDBY_GENL_ATTR_INFO_TYPE] = { .type = NLA_U32 },
};

static int standby_append_info(struct sk_buff *reply_skb, u32 types)
{
	static const u32 supported_types[] = {
		STANDBY_GENL_INFO_SMP2P,
		STANDBY_GENL_INFO_CLOCK,
		STANDBY_GENL_INFO_REGS,
	};
	int i, ret;

	for (i = 0; i < ARRAY_SIZE(supported_types); i++) {
		u32 t = supported_types[i];

		if (!(standby_info_switch & t) || !(types & t))
			continue;

		ret = nla_put_string(reply_skb, t, "Unsupport");
		if (ret)
			return ret;
	}
	return 0;
}

static bool standby_genl_privileged(void)
{
	return uid_eq(current_uid(), GLOBAL_ROOT_UID) ||
	       uid_eq(current_uid(), KUIDT_INIT(1000)) ||
	       capable(CAP_NET_ADMIN);
}

static int standby_cmd_request(struct sk_buff *skb, struct genl_info *info)
{
	struct nlattr *attr;
	struct sk_buff *reply_skb;
	void *reply_head;
	u32 types;
	int ret;

	if (!standby_genl_privileged())
		return -EPERM;
	if (!info)
		return -EINVAL;
	attr = info->attrs[STANDBY_GENL_ATTR_INFO_TYPE];
	if (!attr || nla_len(attr) < sizeof(u32))
		return -EINVAL;

	types = nla_get_u32(attr) & FUNC_TYPE_MASK;
	if (!types)
		return -EINVAL;

	reply_skb = genlmsg_new(NLMSG_GOODSIZE, GFP_KERNEL);
	if (!reply_skb)
		return -ENOMEM;

	reply_head = genlmsg_put(reply_skb, info->snd_portid, info->snd_seq,
				 &standby_genl_family, 0, STANDBY_GENL_CMD_REPLY);
	if (!reply_head) {
		nlmsg_free(reply_skb);
		return -ENOBUFS;
	}

	mutex_lock(&standby_nl_lock);
	ret = standby_append_info(reply_skb, types);
	mutex_unlock(&standby_nl_lock);
	if (ret) {
		nlmsg_free(reply_skb);
		return ret;
	}

	genlmsg_end(reply_skb, reply_head);
	return genlmsg_reply(reply_skb, info);
}

static int standby_cmd_change_switch(struct sk_buff *skb, struct genl_info *info)
{
	struct nlattr *opt_attr, *type_attr;
	u32 option, types;

	if (!standby_genl_privileged())
		return -EPERM;
	if (!info)
		return -EINVAL;
	opt_attr = info->attrs[STANDBY_GENL_ATTR_OPTION_TYPE];
	type_attr = info->attrs[STANDBY_GENL_ATTR_INFO_TYPE];
	if (!opt_attr || !type_attr)
		return -EINVAL;
	if (nla_len(opt_attr) < sizeof(u32) || nla_len(type_attr) < sizeof(u32))
		return -EINVAL;

	option = nla_get_u32(opt_attr);
	types = nla_get_u32(type_attr) & FUNC_TYPE_MASK;
	if (!types)
		return -EINVAL;

	mutex_lock(&standby_nl_lock);
	if (option == OPTION_OPEN_SWITCH) {
		standby_info_switch |= types;
	} else if (option == OPTION_CLOSE_SWITCH) {
		standby_info_switch &= ~types;
	} else {
		mutex_unlock(&standby_nl_lock);
		return -EINVAL;
	}
	mutex_unlock(&standby_nl_lock);
	return 0;
}

static const struct genl_ops standby_genl_ops[] = {
	{
		.cmd = STANDBY_GENL_CMD_CHANGE_SWITCH,
		.flags = 0,
		.doit = standby_cmd_change_switch,
	},
	{
		.cmd = STANDBY_GENL_CMD_REQUEST,
		.flags = 0,
		.doit = standby_cmd_request,
	},
};

static struct genl_family standby_genl_family = {
	.name = STANDBY_NETLINK_FAMILY,
	.version = STANDBY_NETLINK_FAMILY_VERSION,
	.maxattr = STANDBY_GENL_ATTR_MAX,
	.policy = standby_genl_policy,
	.module = THIS_MODULE,
	.ops = standby_genl_ops,
	.n_ops = ARRAY_SIZE(standby_genl_ops),
	.resv_start_op = __STANDBY_GENL_CMD_MAX,
};

int pm_standby_netlink_init(void)
{
	int ret;

	ret = genl_register_family(&standby_genl_family);
	if (ret)
		pr_err("genl_register_family failed: %d\n", ret);
	return ret;
}

void pm_standby_netlink_exit(void)
{
	genl_unregister_family(&standby_genl_family);
}
