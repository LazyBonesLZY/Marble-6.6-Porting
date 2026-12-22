// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C), 2008-2020, OPLUS Mobile Comm Corp., Ltd
 * Marble Linux 6.6.165 port of oplus_connectivity_routerboost.
 */
#include <linux/capability.h>
#include <linux/cred.h>
#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/netlink.h>
#include <linux/skbuff.h>
#include <linux/sysctl.h>
#include <linux/types.h>
#include <net/genetlink.h>
#include "oplus_routerboost.h"

int routerboost_debug;
int rb_prio_enable = 1;
int rb_dscp_enable = 1;
static u32 routerboost_netlink_pid;
static struct ctl_table_header *routerboost_sysctl_table_header;

static struct ctl_table routerboost_sysctl_table[] = {
	{
		.procname = "routerboost_debug",
		.data = &routerboost_debug,
		.maxlen = sizeof(int),
		.mode = 0644,
		.proc_handler = proc_dointvec,
	},
	{
		.procname = "rb_prio_enable",
		.data = &rb_prio_enable,
		.maxlen = sizeof(int),
		.mode = 0644,
		.proc_handler = proc_dointvec,
	},
	{
		.procname = "rb_dscp_enable",
		.data = &rb_dscp_enable,
		.maxlen = sizeof(int),
		.mode = 0644,
		.proc_handler = proc_dointvec,
	},
	{}
};

static int routerboost_genl_nlmsg_handle(struct sk_buff *skb, struct genl_info *info)
{
	struct nlmsghdr *nlhdr = nlmsg_hdr(skb);
	struct genlmsghdr *genlhdr;
	struct nlattr *nla;
	int rem;

	if (!uid_eq(current_uid(), GLOBAL_ROOT_UID) &&
	    !uid_eq(current_uid(), KUIDT_INIT(1000)) &&
	    !(info && capable(CAP_NET_ADMIN)))
		return -EPERM;

	if (nlmsg_len(nlhdr) < GENL_HDRLEN + NLA_HDRLEN)
		return -EINVAL;

	genlhdr = nlmsg_data(nlhdr);
	nla = genlmsg_data(genlhdr);
	rem = nlmsg_len(nlhdr) - GENL_HDRLEN;
	if (!nla_ok(nla, rem))
		return -EINVAL;

	if (READ_ONCE(routerboost_debug) && net_ratelimit())
		pr_info("[oplus_routerboost] type=%u len=%u\n", nla_type(nla), nla_len(nla));

	switch (nla_type(nla)) {
	case ROUTERBOOST_MSG_SET_ANDROID_PID:
		WRITE_ONCE(routerboost_netlink_pid, info->snd_portid);
		return 0;
	case ROUTERBOOST_MSG_SET_KERNEL_DEBUG:
		if (nla_len(nla) < sizeof(u32))
			return -EINVAL;
		WRITE_ONCE(routerboost_debug, (int)*(const u32 *)nla_data(nla));
		return 0;
	case ROUTERBOOST_MSG_SET_GAME_UID:
		if (nla_len(nla) < sizeof(u32))
			return -EINVAL;
		set_game_monitor_uid(*(const u32 *)nla_data(nla));
		return 0;
	case ROUTERBOOST_MSG_SET_WLAN_INDEX:
		if (nla_len(nla) < sizeof(u32))
			return -EINVAL;
		set_game_monitor_wlan_index(*(const u32 *)nla_data(nla));
		return 0;
	case ROUTERBOOST_MSG_SET_GAME_PLAYING_STATE:
		if (nla_len(nla) < sizeof(u32))
			return -EINVAL;
		set_game_playing_state(*(const u32 *)nla_data(nla));
		return 0;
	default:
		return 0;
	}
}

static const struct genl_ops routerboost_genl_ops[] = {
	{
		.cmd = ROUTERBOOST_CMD_DOWNLINK,
		.flags = 0,
		.doit = routerboost_genl_nlmsg_handle,
	},
};

static struct genl_family routerboost_genl_family = {
	.id = 0,
	.hdrsize = 0,
	.name = ROUTERBOOST_FAMILY,
	.version = ROUTERBOOST_FAMILY_VERSION,
	.maxattr = ROUTERBOOSt_MSG_MAX,
	.resv_start_op = __ROUTERBOOST_CMD_MAX,
	.ops = routerboost_genl_ops,
	.n_ops = ARRAY_SIZE(routerboost_genl_ops),
	.module = THIS_MODULE,
};

int routerboost_genl_msg_send_to_user(int msg_type, const void *payload, int payload_len)
{
	u32 portid = READ_ONCE(routerboost_netlink_pid);
	struct sk_buff *skbuff;
	void *head;
	int ret;

	if (!portid)
		return -ENOTCONN;

	skbuff = genlmsg_new(nla_total_size(payload_len), GFP_ATOMIC);
	if (!skbuff)
		return -ENOMEM;

	head = genlmsg_put(skbuff, portid, 0, &routerboost_genl_family, 0,
			   ROUTERBOOST_CMD_UPLINK);
	if (!head || nla_put(skbuff, msg_type, payload_len, payload)) {
		nlmsg_free(skbuff);
		return -EMSGSIZE;
	}
	genlmsg_end(skbuff, head);

	ret = genlmsg_unicast(&init_net, skbuff, portid);
	if (ret < 0 && READ_ONCE(routerboost_debug) && net_ratelimit())
		pr_info("[oplus_routerboost] unicast failed ret=%d\n", ret);
	return ret;
}

static int __init routerboost_module_init(void)
{
	int ret;

	ret = genl_register_family(&routerboost_genl_family);
	if (ret)
		return ret;

	routerboost_sysctl_table_header = register_net_sysctl(&init_net, "net/oplus_routerboost",
							      routerboost_sysctl_table);
	if (!routerboost_sysctl_table_header) {
		ret = -ENOMEM;
		goto err_genl;
	}

	ret = routerboost_game_monitor_init();
	if (ret)
		goto err_ctl;
	return 0;

err_ctl:
	unregister_net_sysctl_table(routerboost_sysctl_table_header);
	routerboost_sysctl_table_header = NULL;
err_genl:
	genl_unregister_family(&routerboost_genl_family);
	return ret;
}

static void __exit routerboost_module_exit(void)
{
	routerboost_game_monitor_exit();
	if (routerboost_sysctl_table_header) {
		unregister_net_sysctl_table(routerboost_sysctl_table_header);
		routerboost_sysctl_table_header = NULL;
	}
	genl_unregister_family(&routerboost_genl_family);
}

module_init(routerboost_module_init);
module_exit(routerboost_module_exit);
MODULE_LICENSE("GPL v2");
MODULE_DESCRIPTION("OPlus Wi-Fi RouterBoost game stream monitor");
