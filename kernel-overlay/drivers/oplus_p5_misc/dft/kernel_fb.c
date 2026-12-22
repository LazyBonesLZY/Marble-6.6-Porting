// SPDX-License-Identifier: GPL-2.0-only
/*
 * OPlus DFT kernel feedback (fb_guard) for Marble 6.6.165.
 * Adapted from vendor/oplus/kernel/dft/common/feedback/kernel_fb.c.
 * Removes the donor panic()-on-reboot notifier and enforces bounded queues,
 * strict netlink validation, and clean teardown ordering.
 */

#define pr_fmt(fmt) "oplus_kernel_fb: " fmt

#include <linux/capability.h>
#include <linux/cred.h>
#include <linux/errno.h>
#include <linux/jiffies.h>
#include <linux/kernel.h>
#include <linux/list.h>
#include <linux/module.h>
#include <linux/proc_fs.h>
#include <linux/random.h>
#include <linux/seq_file.h>
#include <linux/slab.h>
#include <linux/spinlock.h>
#include <linux/string.h>
#include <linux/uaccess.h>
#include <linux/uidgid.h>
#include <linux/workqueue.h>
#include <net/genetlink.h>
#include <net/net_namespace.h>

#include "kernel_fb.h"
#include "oplus_fb_guard_netlink.h"

#define FB_MAX_LOG_LEN			31U
#define FB_MAX_EVENT_ID_LEN		19U
#define FB_QUEUE_MAX			50U
#define FB_MAX_UPLOAD_PAYLOAD_LEN	2048U
#define FB_PROC_MAX_WRITE_LEN		2048U
#define FB_CAUSENAME_SIZE		128U
#define FB_RETRY_MAX			4
#define FB_ANDROID_SYSTEM_GID		KGIDT_INIT(1000)

struct fb_packet_node {
	struct list_head list;
	struct kernel_packet_info *pkt;
	int retry;
};

struct fb_str_item {
	struct work_struct work;
	fb_tag tag_id;
	char event_id[20];
	char reason[256];
};

static const char *const fb_tag_names[FB_MAX_TYPE + 1] = {
	[FB_STABILITY] = "fb_stability",
	[FB_FS] = "fb_fs",
	[FB_STORAGE] = "fb_storage",
	[FB_SENSOR] = "PSW_BSP_SENSOR",
	[FB_BOOT] = "fb_boot",
	[FB_CAMERA] = "PSW_BSP_CAMERA",
	[FB_TRI_STATE_KEY] = "PSW_BSP_TRI_STATE_KEY",
	[PSW_BSP_KEYPAD] = "PSW_BSP_KEYPAD",
};

static DEFINE_SPINLOCK(fb_lock);
static LIST_HEAD(fb_pending_list);
static unsigned int fb_pending_count;
static u32 fb_user_pid;
static u64 fb_enqueued_count;
static u64 fb_dropped_count;
static u64 fb_sent_count;
static u64 fb_send_err_count;
static char fb_last_fid[FB_CAUSENAME_SIZE];
static bool fb_ready;

static struct workqueue_struct *fb_wq;
static void fb_flush_work_fn(struct work_struct *work);
static DECLARE_DEFERRABLE_WORK(fb_flush_dwork, fb_flush_work_fn);

static struct proc_dir_entry *fb_proc_dir;
static struct proc_dir_entry *fb_top_kern_fb;
static struct proc_dir_entry *fb_top_crash_cause;

static const struct nla_policy kernel_fb_genl_policy[FB_GUARD_CMD_ATTR_MAX + 1] = {
	[FB_GUARD_CMD_ATTR_MSG] = {
		.type = NLA_BINARY,
		.len = OPLUS_FB_GUARD_MSG_TO_KERNEL_BUF_LEN,
	},
};

static bool fb_attr_valid(const struct genl_info *info, const struct nlattr *na)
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

static int fb_keventupload_sendpid_cmd(struct sk_buff *skb,
				       struct genl_info *info)
{
	const struct nlattr *na;
	unsigned long flags;
	u32 pid;

	if (!uid_eq(current_uid(), GLOBAL_ROOT_UID) &&
	    !uid_eq(current_uid(), KUIDT_INIT(1000)) &&
	    !uid_eq(current_uid(), KUIDT_INIT(1007)) &&
	    !capable(CAP_NET_ADMIN))
		return -EPERM;
	if (!info)
		return -EINVAL;

	pid = info->snd_portid;
	na = info->attrs[FB_GUARD_CMD_ATTR_MSG];
	if (na) {
		if (!fb_attr_valid(info, na) ||
		    nla_len(na) > OPLUS_FB_GUARD_MSG_TO_KERNEL_BUF_LEN)
			return -EINVAL;
		if (nla_len(na) == sizeof(u32)) {
			u32 payload_pid = 0;

			memcpy(&payload_pid, nla_data(na), sizeof(payload_pid));
			if (payload_pid != 0)
				pid = payload_pid;
		}
	}

	if (pid == 0)
		return -EINVAL;

	spin_lock_irqsave(&fb_lock, flags);
	fb_user_pid = pid;
	spin_unlock_irqrestore(&fb_lock, flags);

	return 0;
}

static const struct genl_ops oplus_fb_kevent_upload_ops[] = {
	{
		.cmd = FB_GUARD_CMD_GENL_SENDPID,
		.flags = 0,
		.doit = fb_keventupload_sendpid_cmd,
	},
};

static struct genl_family oplus_fb_kevent_family = {
	.id = 0,
	.hdrsize = 0,
	.name = OPLUS_FB_GUARD_PROTOCOL_NAME,
	.version = OPLUS_FB_GUARD_GENL_VERSION,
	.maxattr = FB_GUARD_CMD_ATTR_MAX,
	.resv_start_op = __FB_GUARD_CMD_GENL_MAX,
	.module = THIS_MODULE,
	.policy = kernel_fb_genl_policy,
	.ops = oplus_fb_kevent_upload_ops,
	.n_ops = ARRAY_SIZE(oplus_fb_kevent_upload_ops),
};

int fb_kevent_send_to_user(struct kernel_packet_info *userinfo)
{
	struct sk_buff *skbuff;
	void *head;
	size_t data_len;
	unsigned long flags;
	u32 pid;
	int ret;

	if (!userinfo)
		return -EINVAL;
	if (userinfo->payload_length >= FB_MAX_UPLOAD_PAYLOAD_LEN)
		return -EMSGSIZE;

	spin_lock_irqsave(&fb_lock, flags);
	if (!fb_ready) {
		spin_unlock_irqrestore(&fb_lock, flags);
		return -ENODEV;
	}
	pid = fb_user_pid;
	spin_unlock_irqrestore(&fb_lock, flags);

	if (pid == 0)
		return -ENOTCONN;

	data_len = sizeof(*userinfo) + userinfo->payload_length;
	skbuff = genlmsg_new(nla_total_size(data_len), GFP_KERNEL);
	if (!skbuff)
		return -ENOMEM;

	head = genlmsg_put(skbuff, pid, 0, &oplus_fb_kevent_family, 0,
			   FB_GUARD_CMD_GENL_UPLOAD);
	if (!head) {
		nlmsg_free(skbuff);
		return -ENOMEM;
	}

	ret = nla_put(skbuff, FB_GUARD_CMD_ATTR_MSG, data_len, userinfo);
	if (ret) {
		genlmsg_cancel(skbuff, head);
		nlmsg_free(skbuff);
		return ret;
	}

	genlmsg_end(skbuff, head);
	ret = genlmsg_unicast(&init_net, skbuff, pid);

	spin_lock_irqsave(&fb_lock, flags);
	if (!ret)
		fb_sent_count++;
	else
		fb_send_err_count++;
	spin_unlock_irqrestore(&fb_lock, flags);

	return ret;
}
EXPORT_SYMBOL_GPL(fb_kevent_send_to_user);

static struct fb_packet_node *fb_packet_alloc(fb_tag tag_id,
					      const char *event_id,
					      const unsigned char *payload)
{
	struct fb_packet_node *node;
	struct kernel_packet_info *pkt;
	const char *str = (const char *)payload;
	size_t max_len = FB_MAX_UPLOAD_PAYLOAD_LEN - 1;
	size_t pay_len = 0;
	size_t tag_len;
	size_t id_len;

	if (tag_id < 0 || tag_id > FB_MAX_TYPE || !event_id || !payload ||
	    !fb_tag_names[tag_id])
		return NULL;

	while (pay_len < max_len && str[pay_len] != '\0' &&
	       str[pay_len] != '\n')
		pay_len++;

	node = kzalloc(sizeof(*node), GFP_ATOMIC);
	if (!node)
		return NULL;

	pkt = kzalloc(sizeof(*pkt) + pay_len + 1, GFP_ATOMIC);
	if (!pkt) {
		kfree(node);
		return NULL;
	}

	pkt->type = 1;
	tag_len = strnlen(fb_tag_names[tag_id], FB_MAX_LOG_LEN);
	memcpy(pkt->log_tag, fb_tag_names[tag_id], tag_len);
	id_len = strnlen(event_id, FB_MAX_EVENT_ID_LEN);
	memcpy(pkt->event_id, event_id, id_len);
	pkt->payload_length = pay_len + 1;
	memcpy(pkt->payload, str, pay_len);
	pkt->payload[pay_len] = '\0';

	node->pkt = pkt;
	node->retry = FB_RETRY_MAX;
	return node;
}

static void fb_packet_free(struct fb_packet_node *node)
{
	if (!node)
		return;
	kfree(node->pkt);
	kfree(node);
}

int oplus_kevent_fb(fb_tag tag_id, const char *event_id, unsigned char *payload)
{
	struct fb_packet_node *node;
	unsigned long flags;

	node = fb_packet_alloc(tag_id, event_id, payload);
	if (!node)
		return -EINVAL;

	spin_lock_irqsave(&fb_lock, flags);
	if (!fb_ready || !fb_wq) {
		spin_unlock_irqrestore(&fb_lock, flags);
		fb_packet_free(node);
		return -ENODEV;
	}
	if (fb_pending_count >= FB_QUEUE_MAX) {
		fb_dropped_count++;
		spin_unlock_irqrestore(&fb_lock, flags);
		fb_packet_free(node);
		return -ENOSPC;
	}
	list_add_tail(&node->list, &fb_pending_list);
	fb_pending_count++;
	fb_enqueued_count++;
	queue_delayed_work(fb_wq, &fb_flush_dwork, 0);
	spin_unlock_irqrestore(&fb_lock, flags);

	return 0;
}
EXPORT_SYMBOL_GPL(oplus_kevent_fb);

static unsigned int fb_bkdr_hash(const char *str, size_t len)
{
	unsigned int hash = 0;
	size_t i;

	if (!str)
		return 0;
	for (i = 0; i < len; i++)
		hash = (hash * 131U) + (unsigned char)str[i];
	return hash;
}

static void fb_str_work_fn(struct work_struct *work)
{
	struct fb_str_item *item = container_of(work, struct fb_str_item, work);
	char *hash_src;
	unsigned char *payload;
	unsigned long flags;
	unsigned int hashid;
	unsigned long rdm = 0;

	hash_src = kzalloc(FB_CAUSENAME_SIZE, GFP_KERNEL);
	payload = kzalloc(1024, GFP_KERNEL);
	if (!hash_src || !payload)
		goto out;

	get_random_bytes(&rdm, sizeof(rdm));
	scnprintf(hash_src, FB_CAUSENAME_SIZE, "%s %lu", item->reason, rdm);
	hashid = fb_bkdr_hash(hash_src, strlen(hash_src));

	spin_lock_irqsave(&fb_lock, flags);
	scnprintf(fb_last_fid, sizeof(fb_last_fid), "%u", hashid);
	spin_unlock_irqrestore(&fb_lock, flags);

	scnprintf((char *)payload, 1024,
		  "NULL$$EventField@@%u$$FieldData@@%s$$detailData@@%s",
		  hashid, item->reason, fb_tag_names[item->tag_id]);

	oplus_kevent_fb(item->tag_id, item->event_id, payload);

out:
	kfree(payload);
	kfree(hash_src);
	kfree(item);
}

int oplus_kevent_fb_str(fb_tag tag_id, const char *event_id, unsigned char *str)
{
	struct fb_str_item *item;
	unsigned long flags;

	if (tag_id < 0 || tag_id > FB_MAX_TYPE || !event_id || !str ||
	    !fb_tag_names[tag_id])
		return -EINVAL;

	item = kzalloc(sizeof(*item), GFP_ATOMIC);
	if (!item)
		return -ENOMEM;

	INIT_WORK(&item->work, fb_str_work_fn);
	item->tag_id = tag_id;
	strscpy(item->event_id, event_id, sizeof(item->event_id));
	strscpy(item->reason, (const char *)str, sizeof(item->reason));

	spin_lock_irqsave(&fb_lock, flags);
	if (!fb_ready || !fb_wq) {
		spin_unlock_irqrestore(&fb_lock, flags);
		kfree(item);
		return -ENODEV;
	}
	queue_work(fb_wq, &item->work);
	spin_unlock_irqrestore(&fb_lock, flags);

	return 0;
}
EXPORT_SYMBOL_GPL(oplus_kevent_fb_str);

static void fb_flush_work_fn(struct work_struct *work)
{
	LIST_HEAD(local);
	struct fb_packet_node *node, *tmp;
	unsigned long flags;
	bool need_requeue = false;

	spin_lock_irqsave(&fb_lock, flags);
	list_splice_init(&fb_pending_list, &local);
	fb_pending_count = 0;
	spin_unlock_irqrestore(&fb_lock, flags);

	list_for_each_entry_safe(node, tmp, &local, list) {
		int ret;

		list_del_init(&node->list);
		ret = fb_kevent_send_to_user(node->pkt);
		if (ret && node->retry > 0) {
			node->retry--;
			spin_lock_irqsave(&fb_lock, flags);
			if (fb_ready && fb_pending_count < FB_QUEUE_MAX) {
				list_add_tail(&node->list, &fb_pending_list);
				fb_pending_count++;
				need_requeue = true;
				spin_unlock_irqrestore(&fb_lock, flags);
				continue;
			}
			spin_unlock_irqrestore(&fb_lock, flags);
		}
		fb_packet_free(node);
	}

	if (need_requeue) {
		spin_lock_irqsave(&fb_lock, flags);
		if (fb_ready && fb_wq)
			queue_delayed_work(fb_wq, &fb_flush_dwork,
					   msecs_to_jiffies(200));
		spin_unlock_irqrestore(&fb_lock, flags);
	}
}

static ssize_t kernel_fb_write(struct file *file, const char __user *buf,
			       size_t count, loff_t *lo)
{
	char event_id[FB_MAX_EVENT_ID_LEN + 1] = {};
	char *r_buf;
	char *p1;
	char *p2;
	size_t to_copy;
	size_t id_len;
	int tag_id;

	if (count == 0)
		return -EINVAL;

	r_buf = kzalloc(FB_PROC_MAX_WRITE_LEN, GFP_KERNEL);
	if (!r_buf)
		return -ENOMEM;

	to_copy = min_t(size_t, count, FB_PROC_MAX_WRITE_LEN - 1);
	if (copy_from_user(r_buf, buf, to_copy)) {
		kfree(r_buf);
		return -EFAULT;
	}
	r_buf[to_copy] = '\0';

	if (r_buf[0] < '0' || r_buf[0] > '9')
		goto out;
	tag_id = r_buf[0] - '0';
	if (tag_id < 0 || tag_id > FB_MAX_TYPE)
		goto out;

	p1 = strchr(r_buf, ':');
	if (!p1)
		goto out;
	p1++;
	p2 = strchr(p1, ':');
	if (!p2 || p2 == p1)
		goto out;

	id_len = min_t(size_t, (size_t)(p2 - p1), FB_MAX_EVENT_ID_LEN);
	memcpy(event_id, p1, id_len);
	event_id[id_len] = '\0';

	oplus_kevent_fb((fb_tag)tag_id, event_id, (unsigned char *)(p2 + 1));

out:
	kfree(r_buf);
	return count;
}

static ssize_t kernel_fb_read(struct file *file, char __user *buf,
			      size_t count, loff_t *ppos)
{
	return 0;
}

static const struct proc_ops kern_fb_fops = {
	.proc_write = kernel_fb_write,
	.proc_read = kernel_fb_read,
	.proc_open = simple_open,
	.proc_lseek = noop_llseek,
};

static ssize_t crash_cause_read(struct file *file, char __user *buf,
				size_t count, loff_t *off)
{
	char page[FB_CAUSENAME_SIZE];
	unsigned long flags;
	size_t len;

	spin_lock_irqsave(&fb_lock, flags);
	len = scnprintf(page, sizeof(page), "%s", fb_last_fid);
	spin_unlock_irqrestore(&fb_lock, flags);

	return simple_read_from_buffer(buf, count, off, page, len);
}

static const struct proc_ops crash_cause_fops = {
	.proc_read = crash_cause_read,
	.proc_open = simple_open,
	.proc_lseek = default_llseek,
};

static int fb_stats_show(struct seq_file *m, void *v)
{
	unsigned long flags;
	u32 pid;
	unsigned int pending;
	u64 enq, drop, sent, errs;

	spin_lock_irqsave(&fb_lock, flags);
	pid = fb_user_pid;
	pending = fb_pending_count;
	enq = fb_enqueued_count;
	drop = fb_dropped_count;
	sent = fb_sent_count;
	errs = fb_send_err_count;
	spin_unlock_irqrestore(&fb_lock, flags);

	seq_printf(m, "user_pid=%u\npending=%u\nenqueued=%llu\ndropped=%llu\nsent=%llu\nsend_errors=%llu\n",
		   pid, pending, enq, drop, sent, errs);
	return 0;
}

static int fb_stats_open(struct inode *inode, struct file *file)
{
	return single_open(file, fb_stats_show, NULL);
}

static const struct proc_ops fb_stats_fops = {
	.proc_open = fb_stats_open,
	.proc_read = seq_read,
	.proc_lseek = seq_lseek,
	.proc_release = single_release,
};

static void fb_drain_queue(void)
{
	LIST_HEAD(local);
	struct fb_packet_node *node, *tmp;
	unsigned long flags;

	spin_lock_irqsave(&fb_lock, flags);
	list_splice_init(&fb_pending_list, &local);
	fb_pending_count = 0;
	spin_unlock_irqrestore(&fb_lock, flags);

	list_for_each_entry_safe(node, tmp, &local, list) {
		list_del(&node->list);
		fb_packet_free(node);
	}
}

static int __init kernel_fb_init(void)
{
	struct proc_dir_entry *de;
	unsigned long flags;
	int ret;

	fb_wq = alloc_ordered_workqueue("bsp_kevent_wq", 0);
	if (!fb_wq)
		return -ENOMEM;

	ret = genl_register_family(&oplus_fb_kevent_family);
	if (ret) {
		destroy_workqueue(fb_wq);
		fb_wq = NULL;
		return ret;
	}

	spin_lock_irqsave(&fb_lock, flags);
	fb_ready = true;
	spin_unlock_irqrestore(&fb_lock, flags);

	fb_top_kern_fb = proc_create("kern_fb", 0660, NULL, &kern_fb_fops);
	if (fb_top_kern_fb)
		proc_set_user(fb_top_kern_fb, GLOBAL_ROOT_UID,
			      FB_ANDROID_SYSTEM_GID);
	else
		pr_warn("failed to create /proc/kern_fb\n");

	fb_top_crash_cause = proc_create("crash_cause", 0440, NULL,
					 &crash_cause_fops);
	if (fb_top_crash_cause)
		proc_set_user(fb_top_crash_cause, GLOBAL_ROOT_UID,
			      FB_ANDROID_SYSTEM_GID);
	else
		pr_warn("failed to create /proc/crash_cause\n");

	fb_proc_dir = proc_mkdir("oplus_feedback", NULL);
	if (fb_proc_dir) {
		de = proc_create("kern_fb", 0660, fb_proc_dir, &kern_fb_fops);
		if (de)
			proc_set_user(de, GLOBAL_ROOT_UID,
				      FB_ANDROID_SYSTEM_GID);
		de = proc_create("crash_cause", 0440, fb_proc_dir,
				 &crash_cause_fops);
		if (de)
			proc_set_user(de, GLOBAL_ROOT_UID,
				      FB_ANDROID_SYSTEM_GID);
		proc_create("stats", 0444, fb_proc_dir, &fb_stats_fops);
	}

	pr_info("initialized (genl id=%u)\n", oplus_fb_kevent_family.id);
	return 0;
}

static void __exit kernel_fb_exit(void)
{
	unsigned long flags;

	proc_remove(fb_proc_dir);
	fb_proc_dir = NULL;
	proc_remove(fb_top_crash_cause);
	fb_top_crash_cause = NULL;
	proc_remove(fb_top_kern_fb);
	fb_top_kern_fb = NULL;

	spin_lock_irqsave(&fb_lock, flags);
	fb_ready = false;
	spin_unlock_irqrestore(&fb_lock, flags);

	cancel_delayed_work_sync(&fb_flush_dwork);
	if (fb_wq) {
		flush_workqueue(fb_wq);
		destroy_workqueue(fb_wq);
		fb_wq = NULL;
	}

	genl_unregister_family(&oplus_fb_kevent_family);
	fb_drain_queue();
	pr_info("unloaded\n");
}

module_init(kernel_fb_init);
module_exit(kernel_fb_exit);

MODULE_LICENSE("GPL v2");
MODULE_DESCRIPTION("OPlus DFT kernel feedback (fb_guard) for Marble 6.6");
