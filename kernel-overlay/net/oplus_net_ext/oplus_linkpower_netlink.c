// SPDX-License-Identifier: GPL-2.0-only
/*
 * OPlus linkpower generic netlink transport ("linkpower").
 */

#include <linux/capability.h>
#include <linux/cred.h>
#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/skbuff.h>
#include <net/genetlink.h>

#include "oplus_linkpower.h"

static u32 s_lp_pid;
static struct genl_family s_lp_genl_family;

int lp_netlink_send_to_user(int msg_type, const void *data, int data_len)
{
	struct sk_buff *skb;
	void *head;
	u32 pid = READ_ONCE(s_lp_pid);
	int ret;

	if (!pid || !data || data_len <= 0)
		return -EINVAL;
	skb = genlmsg_new(nla_total_size(data_len), GFP_ATOMIC);
	if (!skb)
		return -ENOMEM;
	head = genlmsg_put(skb, pid, 0, &s_lp_genl_family, 0,
			   LINKPOWER_NETLINK_CMD_UPLINK);
	if (!head || nla_put(skb, msg_type, data_len, data)) {
		nlmsg_free(skb);
		return -EMSGSIZE;
	}
	genlmsg_end(skb, head);
	ret = genlmsg_unicast(&init_net, skb, pid);
	return ret < 0 ? ret : 0;
}

static int lp_nl_handle(struct sk_buff *skb, struct genl_info *info)
{
	struct nlattr *nla;
	int rem;
	u16 attr_type;

	if (!info || !info->genlhdr || !info->snd_portid)
		return -EINVAL;
	if (!uid_eq(current_uid(), GLOBAL_ROOT_UID) &&
	    !uid_eq(current_uid(), KUIDT_INIT(1000)) &&
	    !capable(CAP_NET_ADMIN))
		return -EPERM;
	nla = genlmsg_data(info->genlhdr);
	rem = genlmsg_len(info->genlhdr);
	if (!nla_ok(nla, rem))
		return -EINVAL;
	WRITE_ONCE(s_lp_pid, info->snd_portid);

	attr_type = nla_type(nla);
	switch (attr_type) {
	case NETLINK_REQUEST_SK_PORT_AND_PID:
		return lp_sk_pid_hook_nlmsg(nla);
	case NETLINK_REQUEST_QRTR_WAKEUP:
		return lp_qrtr_hook_nlmsg(nla);
	/*
	 * ColorOS 17 LinkPower / OAppNetControl / HeartbeatTracker control and
	 * telemetry requests whose optional kernel hooks are inactive on
	 * Marble. All callers are asynchronous fire-and-forget, so accept
	 * known request IDs cleanly instead of returning NLMSG_ERROR.
	 */
	case NETLINK_REQUEST_CLOSE_SK_FOR_PROC:
	case NETLINK_REQUEST_START_MONITOR_PUSH_SOCK:
	case NETLINK_REQUEST_STOP_MONITOR_PUSH_SOCK:
	case NETLINK_REQUEST_MONITOR_SKCONNECT:
	case NETLINK_REQUEST_SKCONNECT_INFO:
	case NETLINK_REQUEST_SET_PID_WHITE_FILTER:
	case NETLINK_REQUEST_DELETE_PID_WHITE_FILTER:
	case NETLINK_REQUEST_SET_DUAL_CHANNEL_WHITE_FILTER:
	case NETLINK_REQUEST_DELETE_DUAL_CHANNEL_WHITE_FILTER:
	case NETLINK_REQUEST_HBA_ESTABLISH:
	case NETLINK_REQUEST_HBA_PAUSE:
	case NETLINK_REQUEST_HBA_RESUME:
	case NETLINK_REQUEST_HBA_STOP:
	case NETLINK_REQUEST_HBA_SEND_NOW:
	case NETLINK_REQUEST_HBA_DELETE:
	case NETLINK_REQUEST_CCCI_WAKEUP:
	case NETLINK_REQUEST_HBA_ESTABLISH_QCOM:
	case NETLINK_REQUEST_IRQ_DATA_WAKEUP:
	case NETLINK_REQUEST_QCOM_HW_IRQ_WAKEUP:
		return 0;
	default:
		return -EINVAL;
	}
}

static const struct genl_ops s_lp_genl_ops[] = {
	{
		.cmd = LINKPOWER_NETLINK_CMD_DOWNLINK,
		.flags = 0,
		.doit = lp_nl_handle,
	},
};

static struct genl_family s_lp_genl_family = {
	.name = LINKPOWER_NETLINK_FAMILY_NAME,
	.version = LINKPOWER_NETLINK_FAMILY_VERSION,
	.module = THIS_MODULE,
	.maxattr = LINKPOWER_NETLINK_MSG_MAX,
	.ops = s_lp_genl_ops,
	.n_ops = ARRAY_SIZE(s_lp_genl_ops),
	.resv_start_op = LINKPOWER_NETLINK_CMD_MAX + 1,
};

int lp_netlink_init(void)
{
	return genl_register_family(&s_lp_genl_family);
}

void lp_netlink_fini(void)
{
	WRITE_ONCE(s_lp_pid, 0);
	genl_unregister_family(&s_lp_genl_family);
	WRITE_ONCE(s_lp_pid, 0);
}
