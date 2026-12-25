// SPDX-License-Identifier: GPL-2.0-only
/*
 * OPlus storage file monitor (oplus_bsp_fmonitor.ko) for Marble 6.6.165.
 * Exposes /proc/oplus_storage/file_monitor/{path_filter,remove_event,unlink_switch}
 * using the native f2fs_unlink_enter tracepoint (no duplicate P2 nodes).
 *
 * Note: donor vendor/oplus/kernel/storage/bp/OplusStorageDxe.* is EDK2 UEFI
 * DXE bootloader firmware code, not a Linux kernel driver.
 */
#define pr_fmt(fmt) "oplus_fmonitor: " fmt

#include <linux/dcache.h>
#include <linux/fs.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/proc_fs.h>
#include <linux/seq_file.h>
#include <linux/slab.h>
#include <linux/spinlock.h>
#include <linux/string.h>
#include <linux/tracepoint.h>
#include <linux/uaccess.h>
#include <linux/uidgid.h>

#include "oplus_dfr_power_internal.h"

#define FMON_BUF_SIZE		1024
#define FMON_PART_SIZE		512
#define FMON_PATH_STACK_SIZE	256

static DEFINE_SPINLOCK(fmon_lock);
static DEFINE_MUTEX(fmon_switch_lock);
static char *pfilter_buf;
static char *pfilter_front;
static char *pfilter_back;
static bool pfilter_wildcard;
static char *remove_buf;
static size_t remove_len;
static int g_unlink_switch;

static struct proc_dir_entry *fmon_dir;
static struct proc_dir_entry *fmon_filter;
static struct proc_dir_entry *fmon_remove;
static struct proc_dir_entry *fmon_switch;
static struct tracepoint *tp_f2fs_unlink;
static bool fmon_tp_registered;

#if IS_ENABLED(CONFIG_OPLUS_FEATURE_STORAGE_IO_METRICS)
extern struct proc_dir_entry *oplus_storage_get_proc_dir(void);
#endif

static void cb_f2fs_unlink_enter(void *ignore, struct inode *dir,
				 struct dentry *dentry)
{
	char pathbuf[FMON_PATH_STACK_SIZE];
	char *path;
	const char *fname;
	unsigned long flags;
	bool match = false;

	if (!READ_ONCE(g_unlink_switch) || !dentry)
		return;

	path = dentry_path_raw(dentry, pathbuf, sizeof(pathbuf));
	if (IS_ERR(path))
		return;

	fname = strrchr(path, '/');
	fname = fname ? fname + 1 : path;

	spin_lock_irqsave(&fmon_lock, flags);
	if (pfilter_wildcard) {
		const char *p = path;

		if (pfilter_front[0]) {
			p = strstr(path, pfilter_front);
			if (p)
				p += strlen(pfilter_front);
		}
		if (p) {
			if (pfilter_back[0])
				match = strstr(p, pfilter_back) != NULL;
			else
				match = pfilter_front[0] != '\0';
		}
	} else
		match = pfilter_buf[0] && strstr(path, pfilter_buf);

	if (match) {
		int written;

		if (remove_len >= FMON_BUF_SIZE - 1) {
			remove_buf[0] = '\0';
			remove_len = 0;
		}
		written = scnprintf(remove_buf + remove_len,
				    FMON_BUF_SIZE - remove_len,
				    "F:%s T:%s\n", fname, current->comm);
		remove_len += written;
	}
	spin_unlock_irqrestore(&fmon_lock, flags);
}

static ssize_t remove_read(struct file *file, char __user *buf,
			   size_t count, loff_t *ppos)
{
	char *tmp;
	size_t len;
	unsigned long flags;
	ssize_t ret;

	tmp = kmalloc(FMON_BUF_SIZE, GFP_KERNEL);
	if (!tmp)
		return -ENOMEM;

	spin_lock_irqsave(&fmon_lock, flags);
	len = strscpy(tmp, remove_buf, FMON_BUF_SIZE);
	spin_unlock_irqrestore(&fmon_lock, flags);

	ret = simple_read_from_buffer(buf, count, ppos, tmp, len);
	kfree(tmp);
	return ret;
}

static ssize_t remove_write(struct file *file, const char __user *buf,
			    size_t count, loff_t *off)
{
	char *tmp, *trimmed;
	unsigned long flags;
	size_t n = min_t(size_t, count, FMON_BUF_SIZE - 1);

	tmp = kmalloc(FMON_BUF_SIZE, GFP_KERNEL);
	if (!tmp)
		return -ENOMEM;

	if (copy_from_user(tmp, buf, n)) {
		kfree(tmp);
		return -EFAULT;
	}
	tmp[n] = '\0';
	trimmed = strim(tmp);

	spin_lock_irqsave(&fmon_lock, flags);
	remove_len = strscpy(remove_buf, trimmed, FMON_BUF_SIZE);
	spin_unlock_irqrestore(&fmon_lock, flags);

	kfree(tmp);
	return count;
}

static const struct proc_ops remove_event_fops = {
	.proc_read	= remove_read,
	.proc_write	= remove_write,
	.proc_lseek	= default_llseek,
};

static ssize_t pfilter_read(struct file *file, char __user *buf,
			    size_t count, loff_t *ppos)
{
	char *tmp;
	size_t len;
	unsigned long flags;
	ssize_t ret;

	tmp = kmalloc(FMON_BUF_SIZE, GFP_KERNEL);
	if (!tmp)
		return -ENOMEM;

	spin_lock_irqsave(&fmon_lock, flags);
	len = strscpy(tmp, pfilter_buf, FMON_BUF_SIZE);
	spin_unlock_irqrestore(&fmon_lock, flags);

	ret = simple_read_from_buffer(buf, count, ppos, tmp, len);
	kfree(tmp);
	return ret;
}

static ssize_t pfilter_write(struct file *file, const char __user *buf,
			     size_t count, loff_t *off)
{
	char *tmp, *trimmed, *star;
	unsigned long flags;
	size_t n = min_t(size_t, count, FMON_BUF_SIZE - 1);

	tmp = kmalloc(FMON_BUF_SIZE, GFP_KERNEL);
	if (!tmp)
		return -ENOMEM;

	if (copy_from_user(tmp, buf, n)) {
		kfree(tmp);
		return -EFAULT;
	}
	tmp[n] = '\0';
	trimmed = strim(tmp);

	spin_lock_irqsave(&fmon_lock, flags);
	strscpy(pfilter_buf, trimmed, FMON_BUF_SIZE);
	pfilter_front[0] = '\0';
	pfilter_back[0] = '\0';
	star = strchr(pfilter_buf, '*');
	pfilter_wildcard = (star != NULL);
	if (star) {
		const char *after = star + 1;
		size_t front_len = min_t(size_t, (size_t)(star - pfilter_buf),
					 FMON_PART_SIZE - 1);

		while (*after == '*')
			after++;
		memcpy(pfilter_front, pfilter_buf, front_len);
		pfilter_front[front_len] = '\0';
		strscpy(pfilter_back, after, FMON_PART_SIZE);
	}
	spin_unlock_irqrestore(&fmon_lock, flags);

	kfree(tmp);
	return count;
}

static const struct proc_ops path_filter_fops = {
	.proc_read	= pfilter_read,
	.proc_write	= pfilter_write,
	.proc_lseek	= default_llseek,
};

static int uswitch_show(struct seq_file *s, void *data)
{
	seq_printf(s, "%d\n", READ_ONCE(g_unlink_switch));
	return 0;
}

static int uswitch_open(struct inode *inodp, struct file *filp)
{
	return single_open(filp, uswitch_show, NULL);
}

static ssize_t uswitch_write(struct file *file, const char __user *buf,
			     size_t count, loff_t *off)
{
	char str[8];
	unsigned int val;
	size_t n = min_t(size_t, count, sizeof(str) - 1);
	int ret = 0;

	if (!count)
		return -EINVAL;
	if (copy_from_user(str, buf, n))
		return -EFAULT;
	str[n] = '\0';

	if (kstrtouint(strim(str), 10, &val))
		return -EINVAL;

	mutex_lock(&fmon_switch_lock);
	if (val) {
		if (!fmon_tp_registered) {
			if (!tp_f2fs_unlink)
				tp_f2fs_unlink = oplus_find_tracepoint("f2fs_unlink_enter");
			if (!tp_f2fs_unlink) {
				ret = -ENOENT;
			} else {
				ret = tracepoint_probe_register(tp_f2fs_unlink,
								cb_f2fs_unlink_enter,
								NULL);
				if (!ret)
					fmon_tp_registered = true;
			}
		}
		if (!ret)
			WRITE_ONCE(g_unlink_switch, 1);
	} else {
		WRITE_ONCE(g_unlink_switch, 0);
		if (fmon_tp_registered) {
			tracepoint_probe_unregister(tp_f2fs_unlink,
						    cb_f2fs_unlink_enter, NULL);
			tracepoint_synchronize_unregister();
			fmon_tp_registered = false;
		}
	}
	mutex_unlock(&fmon_switch_lock);
	return ret ? ret : (ssize_t)count;
}

static const struct proc_ops unlink_switch_fops = {
	.proc_open	= uswitch_open,
	.proc_read	= seq_read,
	.proc_write	= uswitch_write,
	.proc_lseek	= seq_lseek,
	.proc_release	= single_release,
};

static int __init oplus_fmonitor_init(void)
{
	int ret;

	pfilter_buf = kzalloc(FMON_BUF_SIZE, GFP_KERNEL);
	pfilter_front = kzalloc(FMON_PART_SIZE, GFP_KERNEL);
	pfilter_back = kzalloc(FMON_PART_SIZE, GFP_KERNEL);
	remove_buf = kzalloc(FMON_BUF_SIZE, GFP_KERNEL);
	if (!pfilter_buf || !pfilter_front || !pfilter_back || !remove_buf) {
		ret = -ENOMEM;
		goto err_free;
	}

	strscpy(pfilter_buf, "file_monitor", FMON_BUF_SIZE);

#if IS_ENABLED(CONFIG_OPLUS_FEATURE_STORAGE_IO_METRICS)
	{
		struct proc_dir_entry *storage_dir = oplus_storage_get_proc_dir();

		if (storage_dir)
			fmon_dir = proc_mkdir("file_monitor", storage_dir);
	}
#endif
	if (!fmon_dir) {
		pr_warn("/proc/oplus_storage unavailable; creating /proc/oplus_file_monitor\n");
		fmon_dir = proc_mkdir("oplus_file_monitor", NULL);
	}
	if (!fmon_dir) {
		ret = -ENOMEM;
		goto err_free;
	}

	fmon_filter = proc_create("path_filter", 0644, fmon_dir, &path_filter_fops);
	fmon_remove = proc_create("remove_event", 0644, fmon_dir, &remove_event_fops);
	fmon_switch = proc_create("unlink_switch", 0644, fmon_dir, &unlink_switch_fops);
	if (!fmon_filter || !fmon_remove || !fmon_switch) {
		ret = -ENOMEM;
		goto err_proc;
	}

	tp_f2fs_unlink = oplus_find_tracepoint("f2fs_unlink_enter");
	if (!tp_f2fs_unlink)
		pr_warn("f2fs_unlink_enter tracepoint not found\n");

	pr_info("initialized\n");
	return 0;

err_proc:
	proc_remove(fmon_dir);
	fmon_dir = NULL;
err_free:
	kfree(remove_buf);
	kfree(pfilter_back);
	kfree(pfilter_front);
	kfree(pfilter_buf);
	remove_buf = NULL;
	pfilter_back = NULL;
	pfilter_front = NULL;
	pfilter_buf = NULL;
	return ret;
}

static void __exit oplus_fmonitor_exit(void)
{
	proc_remove(fmon_dir);
	fmon_dir = NULL;
	fmon_filter = NULL;
	fmon_remove = NULL;
	fmon_switch = NULL;

	mutex_lock(&fmon_switch_lock);
	WRITE_ONCE(g_unlink_switch, 0);
	if (fmon_tp_registered) {
		tracepoint_probe_unregister(tp_f2fs_unlink,
					    cb_f2fs_unlink_enter, NULL);
		tracepoint_synchronize_unregister();
		fmon_tp_registered = false;
	}
	mutex_unlock(&fmon_switch_lock);

	kfree(remove_buf);
	kfree(pfilter_back);
	kfree(pfilter_front);
	kfree(pfilter_buf);
	remove_buf = NULL;
	pfilter_back = NULL;
	pfilter_front = NULL;
	pfilter_buf = NULL;
	pr_info("exited\n");
}

module_init(oplus_fmonitor_init);
module_exit(oplus_fmonitor_exit);

MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("OPlus storage file monitor (f2fs_unlink_enter) for Marble 6.6");
#if IS_ENABLED(CONFIG_OPLUS_FEATURE_STORAGE_IO_METRICS)
MODULE_SOFTDEP("pre: oplus_bsp_storage_io_metrics");
#endif
