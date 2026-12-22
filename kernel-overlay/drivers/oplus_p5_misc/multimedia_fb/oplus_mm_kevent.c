// SPDX-License-Identifier: GPL-2.0-only
/*
 * OPlus multimedia feedback generic netlink transport ("mm_fb") for Marble 6.6.
 * Adapted from vendor/oplus/kernel/multimedia/feedback/common/oplus_mm_kevent.c.
 */

#define pr_fmt(fmt) "oplus_mm_kevent: " fmt

#include <linux/capability.h>
#include <linux/cred.h>
#include <linux/errno.h>
#include <linux/uidgid.h>
#include <linux/init.h>
#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/rcupdate.h>
#include <linux/slab.h>
#include <linux/spinlock.h>
#include <linux/string.h>
#include <net/genetlink.h>
#include <net/net_namespace.h>

#include "oplus_mm_fb_netlink.h"
#include "oplus_mm_kevent.h"

static struct mm_kevent_module mm_modules[MM_KEVENT_MODULE_SIZE_MAX];
static DEFINE_SPINLOCK(mm_slock);
static bool mm_kevent_init_flag;
static mm_kevent_recv_user_func __rcu mm_fb_kevent_recv_fb;

static const struct nla_policy mm_fb_genl_policy[MM_FB_CMD_ATTR_MAX + 1] = {
	[MM_FB_CMD_ATTR_MSG] = {
		.type = NLA_NUL_STRING,
		.len = OPLUS_MM_MSG_TO_KERNEL_BUF_LEN - 1,
	},
	[MM_FB_CMD_ATTR_OPT] = { .type = NLA_U32 },
};

static bool mm_fb_attr_valid(const struct genl_info *info,
			     const struct nlattr *na)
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

static void mm_fb_kevent_add_module(u32 pid, const char *module)
{
	unsigned long flags;
	int i;

	if (!module || !module[0])
		return;
	if (strnlen(module, MM_KEVENT_MODULE_LEN_MAX) >=
	    MM_KEVENT_MODULE_LEN_MAX)
		return;

	spin_lock_irqsave(&mm_slock, flags);
	for (i = 0; i < MM_KEVENT_MODULE_SIZE_MAX; i++) {
		if (mm_modules[i].pid != 0 &&
		    strcmp(mm_modules[i].modl, module) == 0) {
			mm_modules[i].pid = pid;
			spin_unlock_irqrestore(&mm_slock, flags);
			return;
		}
	}
	for (i = 0; i < MM_KEVENT_MODULE_SIZE_MAX; i++) {
		if (mm_modules[i].pid == 0) {
			mm_modules[i].pid = pid;
			strscpy(mm_modules[i].modl, module,
				sizeof(mm_modules[i].modl));
			spin_unlock_irqrestore(&mm_slock, flags);
			return;
		}
	}
	spin_unlock_irqrestore(&mm_slock, flags);
}

static int mm_fb_kevent_get_pid(const char *module)
{
	unsigned long flags;
	int pid = MM_KEVENT_BAD_VALUE;
	int i;

	if (!module || !module[0])
		return MM_KEVENT_BAD_VALUE;

	spin_lock_irqsave(&mm_slock, flags);
	for (i = 0; i < MM_KEVENT_MODULE_SIZE_MAX; i++) {
		if (mm_modules[i].pid != 0 &&
		    strcmp(mm_modules[i].modl, module) == 0) {
			pid = (int)mm_modules[i].pid;
			break;
		}
	}
	spin_unlock_irqrestore(&mm_slock, flags);

	return pid;
}

static int mm_fb_kevent_send_module(struct sk_buff *skb,
				    struct genl_info *info)
{
	const struct nlattr *na;
	char module[MM_KEVENT_MODULE_LEN_MAX];
	int len;

	if (!uid_eq(current_uid(), GLOBAL_ROOT_UID) &&
	    !uid_eq(current_uid(), KUIDT_INIT(1000)) &&
	    !uid_eq(current_uid(), KUIDT_INIT(1013)) &&
	    !uid_eq(current_uid(), KUIDT_INIT(1041)) &&
	    !uid_eq(current_uid(), KUIDT_INIT(1046)) &&
	    !capable(CAP_NET_ADMIN))
		return -EPERM;
	if (!READ_ONCE(mm_kevent_init_flag))
		return -ENODEV;
	if (!info || !info->attrs[MM_FB_CMD_ATTR_MSG])
		return -EINVAL;

	na = info->attrs[MM_FB_CMD_ATTR_MSG];
	if (!mm_fb_attr_valid(info, na))
		return -EINVAL;

	len = nla_len(na);
	if (len <= 0 || len > MM_KEVENT_MODULE_LEN_MAX)
		return -EINVAL;

	nla_strscpy(module, na, sizeof(module));
	if (!module[0] || info->snd_portid == 0)
		return -EINVAL;

	mm_fb_kevent_add_module(info->snd_portid, module);
	return 0;
}

void mm_fb_kevent_set_recv_user(mm_kevent_recv_user_func recv_func)
{
	rcu_assign_pointer(mm_fb_kevent_recv_fb, recv_func);
	synchronize_rcu();
}
EXPORT_SYMBOL_GPL(mm_fb_kevent_set_recv_user);

static int mm_fb_kevent_test_upload(struct sk_buff *skb,
				    struct genl_info *info)
{
	mm_kevent_recv_user_func cb;
	const struct nlattr *na;
	char *msg;
	int len;

	if (!uid_eq(current_uid(), GLOBAL_ROOT_UID) &&
	    !uid_eq(current_uid(), KUIDT_INIT(1000)) &&
	    !uid_eq(current_uid(), KUIDT_INIT(1013)) &&
	    !uid_eq(current_uid(), KUIDT_INIT(1041)) &&
	    !uid_eq(current_uid(), KUIDT_INIT(1046)) &&
	    !capable(CAP_NET_ADMIN))
		return -EPERM;
	if (!READ_ONCE(mm_kevent_init_flag))
		return -ENODEV;
	if (!info || !info->attrs[MM_FB_CMD_ATTR_MSG])
		return -EINVAL;

	na = info->attrs[MM_FB_CMD_ATTR_MSG];
	if (!mm_fb_attr_valid(info, na))
		return -EINVAL;

	len = nla_len(na);
	if (len <= 0 || len > OPLUS_MM_MSG_TO_KERNEL_BUF_LEN)
		return -EINVAL;

	msg = kzalloc(len + 1, GFP_KERNEL);
	if (!msg)
		return -ENOMEM;

	nla_strscpy(msg, na, len + 1);

	rcu_read_lock();
	cb = rcu_dereference(mm_fb_kevent_recv_fb);
	if (cb)
		cb(0, OPLUS_NETLINK_MM_DBG_LV2, msg);
	rcu_read_unlock();

	kfree(msg);
	return 0;
}

static const struct genl_ops mm_fb_genl_ops[] = {
	{
		.cmd = MM_FB_CMD_GENL_SEND_MODULE,
		.flags = 0,
		.doit = mm_fb_kevent_send_module,
	},
	{
		.cmd = MM_FB_CMD_GENL_TEST_UPLOAD,
		.flags = 0,
		.doit = mm_fb_kevent_test_upload,
	},
};

static struct genl_family mm_fb_genl_family = {
	.id = 0,
	.hdrsize = 0,
	.name = OPLUS_MM_PROTOCOL_NAME,
	.version = OPLUS_MM_GENL_VERSION,
	.maxattr = MM_FB_CMD_ATTR_MAX,
	.resv_start_op = __MM_FB_CMD_GENL_MAX,
	.module = THIS_MODULE,
	.policy = mm_fb_genl_policy,
	.ops = mm_fb_genl_ops,
	.n_ops = ARRAY_SIZE(mm_fb_genl_ops),
};

int mm_fb_kevent_send_to_user(struct mm_kevent_packet *userinfo)
{
	struct sk_buff *skbuff;
	void *head;
	size_t payload_size;
	int pid;
	int ret;

	if (!READ_ONCE(mm_kevent_init_flag) || !userinfo)
		return MM_KEVENT_BAD_VALUE;
	if (userinfo->len >= MAX_PAYLOAD_DATASIZE)
		return MM_KEVENT_BAD_VALUE;

	pid = mm_fb_kevent_get_pid(userinfo->tag);
	if (pid == MM_KEVENT_BAD_VALUE || pid == 0)
		return MM_KEVENT_BAD_VALUE;

	payload_size = sizeof(*userinfo) + userinfo->len;
	skbuff = genlmsg_new(nla_total_size(payload_size), GFP_KERNEL);
	if (!skbuff)
		return -ENOMEM;

	head = genlmsg_put(skbuff, (u32)pid, 0, &mm_fb_genl_family, 0,
			   MM_FB_CMD_GENL_UPLOAD);
	if (!head) {
		nlmsg_free(skbuff);
		return -ENOMEM;
	}

	ret = nla_put(skbuff, MM_FB_CMD_ATTR_MSG, payload_size, userinfo);
	if (ret) {
		genlmsg_cancel(skbuff, head);
		nlmsg_free(skbuff);
		return ret;
	}

	genlmsg_end(skbuff, head);
	ret = genlmsg_unicast(&init_net, skbuff, (u32)pid);
	if (ret < 0)
		return MM_KEVENT_BAD_VALUE;

	return MM_KEVENT_NO_ERROR;
}
EXPORT_SYMBOL_GPL(mm_fb_kevent_send_to_user);

static int __init mm_fb_kevent_module_init(void)
{
	unsigned long flags;
	int ret;

	ret = genl_register_family(&mm_fb_genl_family);
	if (ret) {
		pr_err("genl_register_family(%s) failed: %d\n",
		       OPLUS_MM_PROTOCOL_NAME, ret);
		return ret;
	}

	spin_lock_irqsave(&mm_slock, flags);
	memset(mm_modules, 0, sizeof(mm_modules));
	spin_unlock_irqrestore(&mm_slock, flags);
	WRITE_ONCE(mm_kevent_init_flag, true);

	pr_info("initialized (genl id=%u)\n", mm_fb_genl_family.id);
	return MM_KEVENT_NO_ERROR;
}

static void __exit mm_fb_kevent_module_exit(void)
{
	WRITE_ONCE(mm_kevent_init_flag, false);
	rcu_assign_pointer(mm_fb_kevent_recv_fb, NULL);
	synchronize_rcu();
	genl_unregister_family(&mm_fb_genl_family);
	pr_info("unloaded\n");
}

module_init(mm_fb_kevent_module_init);
module_exit(mm_fb_kevent_module_exit);

MODULE_DESCRIPTION("OPlus multimedia feedback genl transport");
MODULE_LICENSE("GPL v2");
