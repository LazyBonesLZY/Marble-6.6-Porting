// SPDX-License-Identifier: GPL-2.0-only
/*
 * OPlus speaker manager and aud_knl_nt generic netlink bridge backed by
 * Marble's real aw882xx SmartPA driver via SRCU ops.
 */
#include <linux/capability.h>
#include <linux/cred.h>
#include <linux/device.h>
#include <linux/errno.h>
#include <linux/init.h>
#include <linux/kernel.h>
#include <linux/marble_hw_bridge.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/netlink.h>
#include <linux/proc_fs.h>
#include <linux/skbuff.h>
#include <linux/slab.h>
#include <linux/spinlock.h>
#include <linux/string.h>
#include <linux/sysfs.h>
#include <linux/uaccess.h>
#include <linux/uidgid.h>
#include <net/genetlink.h>
#include <net/net_namespace.h>

#define KNL_NT_FAMILY		"aud_knl_nt"
#define KNL_NT_FAMILY_VERSION	1
#define AUDIO_MAX_MODULES	16
#define AUDIO_MODULE_NAME_LEN	64
#define AUDIO_MAX_PAYLOAD	512
#define AUDIO_NATIVE_COM	"knl_nt_com"

enum {
	KNL_NT_CMD_ATTR_UNSPEC = 0,
	KNL_NT_CMD_ATTR_MS,
	KNL_NT_CMD_ATTR_OPT,
	__KNL_NT_CMD_ATTR_MAX,
};
#define KNL_NT_CMD_ATTR_MAX	(__KNL_NT_CMD_ATTR_MAX - 1)

enum {
	KNL_NT_GENL_UNSPEC = 0,
	KNL_NT_GENL_SEND_MODULE,
	KNL_NT_GENL_UPLOAD,
	KNL_NT_GENL_TEST_UPLOAD,
	__KNL_NT_GENL_MAX,
};
#define KNL_NT_GENL_MAX		(__KNL_NT_GENL_MAX - 1)

struct knl_nt_module {
	u32 portid;
	char name[AUDIO_MODULE_NAME_LEN];
};

static DEFINE_SPINLOCK(aud_nt_lock);
static DEFINE_MUTEX(aud_nt_tx_lock);
static struct knl_nt_module aud_nt_modules[AUDIO_MAX_MODULES];
static char aud_last_msg[AUDIO_MAX_PAYLOAD];
static size_t aud_last_msg_len;
static struct proc_dir_entry *aud_msg_entry;
static struct proc_dir_entry *spk_proc_dir;
static struct class *spk_class;
static struct device *spk_dev;

static bool aud_is_privileged(void)
{
	kuid_t uid = current_uid();

	return uid_eq(uid, GLOBAL_ROOT_UID) || uid_eq(uid, KUIDT_INIT(1000));
}

static int aud_nt_add_module(u32 portid, const char *name)
{
	size_t len, i;
	int free_slot = -1;
	unsigned long flags;

	if (!portid || !name || !*name)
		return -EINVAL;
	len = strnlen(name, AUDIO_MODULE_NAME_LEN);
	if (!len || len >= AUDIO_MODULE_NAME_LEN)
		return -EINVAL;

	spin_lock_irqsave(&aud_nt_lock, flags);
	for (i = 0; i < AUDIO_MAX_MODULES; i++) {
		if (aud_nt_modules[i].portid &&
		    !strcmp(aud_nt_modules[i].name, name)) {
			aud_nt_modules[i].portid = portid;
			spin_unlock_irqrestore(&aud_nt_lock, flags);
			return 0;
		}
		if (!aud_nt_modules[i].portid && free_slot < 0)
			free_slot = (int)i;
	}
	if (free_slot >= 0) {
		aud_nt_modules[free_slot].portid = portid;
		strscpy(aud_nt_modules[free_slot].name, name,
			sizeof(aud_nt_modules[free_slot].name));
	}
	spin_unlock_irqrestore(&aud_nt_lock, flags);
	return free_slot >= 0 ? 0 : -ENOSPC;
}

static u32 aud_nt_get_portid(const char *name)
{
	unsigned long flags;
	u32 portid = 0;
	size_t i;

	if (!name || !*name)
		return 0;
	spin_lock_irqsave(&aud_nt_lock, flags);
	for (i = 0; i < AUDIO_MAX_MODULES; i++) {
		if (aud_nt_modules[i].portid &&
		    !strcmp(aud_nt_modules[i].name, name)) {
			portid = aud_nt_modules[i].portid;
			break;
		}
	}
	spin_unlock_irqrestore(&aud_nt_lock, flags);
	return portid;
}

static void aud_nt_clear_portid(const char *name, u32 portid)
{
	unsigned long flags;
	size_t i;

	if (!name || !*name || !portid)
		return;
	spin_lock_irqsave(&aud_nt_lock, flags);
	for (i = 0; i < AUDIO_MAX_MODULES; i++) {
		if (aud_nt_modules[i].portid == portid &&
		    !strcmp(aud_nt_modules[i].name, name)) {
			aud_nt_modules[i].portid = 0;
			break;
		}
	}
	spin_unlock_irqrestore(&aud_nt_lock, flags);
}

static struct genl_family aud_nt_genl_family;

static int aud_nt_send_to_user(const char *mod_name, const char *data,
			       size_t len)
{
	struct sk_buff *skb;
	void *hdr;
	u32 portid;
	int ret;

	if (!mod_name || !data || !len || len >= AUDIO_MAX_PAYLOAD)
		return -EINVAL;

	portid = aud_nt_get_portid(mod_name);
	if (!portid)
		return -ESRCH;

	skb = genlmsg_new(nla_total_size(len), GFP_KERNEL);
	if (!skb)
		return -ENOMEM;

	hdr = genlmsg_put(skb, portid, 0, &aud_nt_genl_family, 0,
			  KNL_NT_GENL_UPLOAD);
	if (!hdr) {
		nlmsg_free(skb);
		return -EMSGSIZE;
	}

	ret = nla_put(skb, KNL_NT_CMD_ATTR_MS, (int)len, data);
	if (ret) {
		genlmsg_cancel(skb, hdr);
		nlmsg_free(skb);
		return ret;
	}

	genlmsg_end(skb, hdr);
	ret = genlmsg_unicast(&init_net, skb, portid);
	if (ret == -ECONNREFUSED)
		aud_nt_clear_portid(mod_name, portid);
	return ret;
}

static int aud_nt_cmd_send_module(struct sk_buff *skb, struct genl_info *info)
{
	const unsigned char *msg_start, *msg_end, *attr_ptr;
	struct nlattr *na;
	char name[AUDIO_MODULE_NAME_LEN];
	int rem, len;

	if (!uid_eq(current_uid(), GLOBAL_ROOT_UID) &&
	    !uid_eq(current_uid(), KUIDT_INIT(1000)) &&
	    !uid_eq(current_uid(), KUIDT_INIT(1041)) &&
	    !capable(CAP_NET_ADMIN))
		return -EPERM;
	if (!info || !info->attrs || !info->nlhdr ||
	    info->nlhdr->nlmsg_len < NLMSG_HDRLEN + GENL_HDRLEN)
		return -EINVAL;
	na = info->attrs[KNL_NT_CMD_ATTR_MS];
	if (!na)
		return -EINVAL;
	msg_start = (const unsigned char *)info->nlhdr +
		    NLMSG_HDRLEN + GENL_HDRLEN;
	msg_end = (const unsigned char *)info->nlhdr + info->nlhdr->nlmsg_len;
	attr_ptr = (const unsigned char *)na;
	if (attr_ptr < msg_start || attr_ptr >= msg_end)
		return -EINVAL;
	rem = (int)(msg_end - attr_ptr);
	if (!nla_ok(na, rem))
		return -EINVAL;
	len = nla_len(na);
	if (len <= 0 || len > AUDIO_MODULE_NAME_LEN)
		return -EINVAL;

	if (nla_strscpy(name, na, sizeof(name)) < 0)
		return -EINVAL;

	return aud_nt_add_module(info->snd_portid, name);
}

static const struct nla_policy aud_nt_policy[KNL_NT_CMD_ATTR_MAX + 1] = {
	[KNL_NT_CMD_ATTR_MS] = {
		.type = NLA_NUL_STRING,
		.len = AUDIO_MODULE_NAME_LEN - 1,
	},
	[KNL_NT_CMD_ATTR_OPT] = { .type = NLA_U32 },
};

static const struct genl_ops aud_nt_ops[] = {
	{
		.cmd = KNL_NT_GENL_SEND_MODULE,
		.doit = aud_nt_cmd_send_module,
		.flags = 0,
	},
};

static struct genl_family aud_nt_genl_family = {
	.name = KNL_NT_FAMILY,
	.version = KNL_NT_FAMILY_VERSION,
	.maxattr = KNL_NT_CMD_ATTR_MAX,
	.module = THIS_MODULE,
	.policy = aud_nt_policy,
	.ops = aud_nt_ops,
	.n_ops = ARRAY_SIZE(aud_nt_ops),
	.resv_start_op = KNL_NT_GENL_MAX + 1,
};

static ssize_t aud_msg_read(struct file *file, char __user *buf,
			    size_t count, loff_t *pos)
{
	char *tmp;
	size_t len;
	ssize_t ret;

	tmp = kmalloc(AUDIO_MAX_PAYLOAD, GFP_KERNEL);
	if (!tmp)
		return -ENOMEM;

	mutex_lock(&aud_nt_tx_lock);
	len = aud_last_msg_len;
	if (len)
		memcpy(tmp, aud_last_msg, len);
	mutex_unlock(&aud_nt_tx_lock);

	ret = simple_read_from_buffer(buf, count, pos, tmp, len);
	kfree(tmp);
	return ret;
}

static ssize_t aud_msg_write(struct file *file, const char __user *buf,
			     size_t count, loff_t *pos)
{
	char *tmp;
	size_t len;

	if (!aud_is_privileged())
		return -EPERM;
	if (!count)
		return -EINVAL;
	if (count >= AUDIO_MAX_PAYLOAD)
		return -EMSGSIZE;

	len = count;
	tmp = kzalloc(AUDIO_MAX_PAYLOAD, GFP_KERNEL);
	if (!tmp)
		return -ENOMEM;

	if (copy_from_user(tmp, buf, len)) {
		kfree(tmp);
		return -EFAULT;
	}
	tmp[len] = '\0';

	mutex_lock(&aud_nt_tx_lock);
	memcpy(aud_last_msg, tmp, len + 1);
	aud_last_msg_len = len;
	(void)aud_nt_send_to_user(AUDIO_NATIVE_COM, tmp, len);
	mutex_unlock(&aud_nt_tx_lock);

	kfree(tmp);
	return (ssize_t)len;
}

static const struct proc_ops aud_msg_ops = {
	.proc_read = aud_msg_read,
	.proc_write = aud_msg_write,
	.proc_lseek = default_llseek,
};

static ssize_t spk_format_status(char *buf, size_t size)
{
	struct marble_audio_pa_info info;
	int count, i;
	ssize_t len = 0;

	count = marble_audio_pa_get_count();
	if (count <= 0)
		return scnprintf(buf, size, "pa_count=0\n");

	for (i = 0; i < count && len < (ssize_t)size; i++) {
		if (marble_audio_pa_get_info(i, &info))
			continue;
		len += scnprintf(buf + len, size - len,
				 "pa%d: name=%s ch=%u chip_id=0x%x status=%d mute=%u amppd=%u prof=%u/%u dsm=%d mon=%u temp=%d vol=%d\n",
				 info.index, info.name, info.channel,
				 info.chip_id, info.status, info.mute_st,
				 info.amppd_st, info.cur_prof, info.set_prof,
				 info.dsm_state, info.monitor_switch,
				 info.temp_pre_val, info.vol_pre_val);
	}
	return len ? len : -ENODATA;
}

static ssize_t spk_format_calib(char *buf, size_t size)
{
	struct marble_audio_pa_info info;
	int count, i;
	ssize_t len = 0;

	count = marble_audio_pa_get_count();
	if (count <= 0)
		return -ENODEV;

	for (i = 0; i < count && len < (ssize_t)size; i++) {
		if (marble_audio_pa_get_info(i, &info))
			continue;
		len += scnprintf(buf + len, size - len,
				 "pa%d: ch=%u cali_re=%d re_min=%u re_max=%u cali_f0=%d cali_q=%d result=%d check=%u\n",
				 info.index, info.channel, info.cali_re,
				 info.re_min, info.re_max, info.cali_f0,
				 info.cali_q, info.cali_result,
				 info.cali_check_st);
	}
	return len ? len : -ENODATA;
}

static ssize_t spk_proc_count_read(struct file *file, char __user *buf,
				   size_t count, loff_t *pos)
{
	char line[16];
	int len;

	len = scnprintf(line, sizeof(line), "%d\n",
			marble_audio_pa_get_count());
	return simple_read_from_buffer(buf, count, pos, line, len);
}

static ssize_t spk_proc_status_read(struct file *file, char __user *buf,
				    size_t count, loff_t *pos)
{
	char *tmp;
	ssize_t len, ret;

	tmp = kmalloc(PAGE_SIZE, GFP_KERNEL);
	if (!tmp)
		return -ENOMEM;
	len = spk_format_status(tmp, PAGE_SIZE);
	if (len < 0) {
		kfree(tmp);
		return len;
	}
	ret = simple_read_from_buffer(buf, count, pos, tmp, len);
	kfree(tmp);
	return ret;
}

static ssize_t spk_proc_calib_read(struct file *file, char __user *buf,
				   size_t count, loff_t *pos)
{
	char *tmp;
	ssize_t len, ret;

	tmp = kmalloc(PAGE_SIZE, GFP_KERNEL);
	if (!tmp)
		return -ENOMEM;
	len = spk_format_calib(tmp, PAGE_SIZE);
	if (len < 0) {
		kfree(tmp);
		return len;
	}
	ret = simple_read_from_buffer(buf, count, pos, tmp, len);
	kfree(tmp);
	return ret;
}

static const struct proc_ops spk_proc_count_ops = {
	.proc_read = spk_proc_count_read,
	.proc_lseek = default_llseek,
};

static const struct proc_ops spk_proc_status_ops = {
	.proc_read = spk_proc_status_read,
	.proc_lseek = default_llseek,
};

static const struct proc_ops spk_proc_calib_ops = {
	.proc_read = spk_proc_calib_read,
	.proc_lseek = default_llseek,
};

static ssize_t pa_count_show(struct device *dev,
			     struct device_attribute *attr, char *buf)
{
	return sysfs_emit(buf, "%d\n", marble_audio_pa_get_count());
}
static DEVICE_ATTR_RO(pa_count);

static ssize_t pa_status_show(struct device *dev,
			      struct device_attribute *attr, char *buf)
{
	return spk_format_status(buf, PAGE_SIZE);
}
static DEVICE_ATTR_RO(pa_status);

static ssize_t pa_calib_show(struct device *dev,
			     struct device_attribute *attr, char *buf)
{
	return spk_format_calib(buf, PAGE_SIZE);
}
static DEVICE_ATTR_RO(pa_calib);

static struct attribute *spk_attrs[] = {
	&dev_attr_pa_count.attr,
	&dev_attr_pa_status.attr,
	&dev_attr_pa_calib.attr,
	NULL,
};
ATTRIBUTE_GROUPS(spk);

static int __init oplus_audio_bridge_init(void)
{
	int ret;

	ret = genl_register_family(&aud_nt_genl_family);
	if (ret)
		return ret;

	aud_msg_entry = proc_create("audio_msg_kel", 0660, NULL, &aud_msg_ops);
	if (!aud_msg_entry) {
		ret = -ENOMEM;
		goto err_genl;
	}
	proc_set_user(aud_msg_entry, GLOBAL_ROOT_UID, KGIDT_INIT(1000));

	spk_proc_dir = proc_mkdir("oplus_speaker_manager", NULL);
	if (!spk_proc_dir) {
		ret = -ENOMEM;
		goto err_msg;
	}
	if (!proc_create("pa_count", 0444, spk_proc_dir, &spk_proc_count_ops) ||
	    !proc_create("pa_status", 0444, spk_proc_dir, &spk_proc_status_ops) ||
	    !proc_create("pa_calib", 0444, spk_proc_dir, &spk_proc_calib_ops)) {
		ret = -ENOMEM;
		goto err_proc;
	}

	spk_class = class_create("oplus_speaker_manager");
	if (IS_ERR(spk_class)) {
		ret = PTR_ERR(spk_class);
		spk_class = NULL;
		goto err_proc;
	}
	spk_dev = device_create_with_groups(spk_class, NULL, 0, NULL,
					    spk_groups, "smart_pa");
	if (IS_ERR(spk_dev)) {
		ret = PTR_ERR(spk_dev);
		spk_dev = NULL;
		goto err_class;
	}

	return 0;

err_class:
	class_destroy(spk_class);
	spk_class = NULL;
err_proc:
	proc_remove(spk_proc_dir);
	spk_proc_dir = NULL;
err_msg:
	proc_remove(aud_msg_entry);
	aud_msg_entry = NULL;
err_genl:
	genl_unregister_family(&aud_nt_genl_family);
	return ret;
}
module_init(oplus_audio_bridge_init);

static void __exit oplus_audio_bridge_exit(void)
{
	if (spk_dev) {
		device_unregister(spk_dev);
		spk_dev = NULL;
	}
	if (spk_class) {
		class_destroy(spk_class);
		spk_class = NULL;
	}
	proc_remove(spk_proc_dir);
	spk_proc_dir = NULL;
	proc_remove(aud_msg_entry);
	aud_msg_entry = NULL;
	genl_unregister_family(&aud_nt_genl_family);
}
module_exit(oplus_audio_bridge_exit);

MODULE_DESCRIPTION("OPlus speaker manager and aud_knl_nt bridge for Marble AW882xx");
MODULE_LICENSE("GPL");
