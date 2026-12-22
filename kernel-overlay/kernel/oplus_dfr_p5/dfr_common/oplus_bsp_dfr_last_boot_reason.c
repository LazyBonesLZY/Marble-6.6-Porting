// SPDX-License-Identifier: GPL-2.0-only
/*
 * OPlus last boot reason monitor for Marble 6.6.165.
 * In-memory safe mode: never writes to oplusreserve or Xiaomi raw partitions.
 */
#define pr_fmt(fmt) "oplus_last_boot_reason: " fmt

#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/proc_fs.h>
#include <linux/reboot.h>
#include <linux/seq_file.h>
#include <linux/string.h>
#include <linux/uaccess.h>
#include <linux/uidgid.h>

#define LAST_BOOT_REASON_MAX_SIZE	512

static DEFINE_MUTEX(lbr_lock);
static DEFINE_MUTEX(lbr_reg_lock);
static char lbr_buffer[LAST_BOOT_REASON_MAX_SIZE];
static bool shutdown_recorder_enable;
static bool ufs_flag = true;
static struct proc_dir_entry *p_lbr;
static struct proc_dir_entry *p_rec;

void set_device_type_for_mmc(void);
void set_device_type_for_mmc(void)
{
	WRITE_ONCE(ufs_flag, false);
}
EXPORT_SYMBOL_GPL(set_device_type_for_mmc);

static int lbr_reboot_cb(struct notifier_block *nb, unsigned long action, void *cmd)
{
	const char *act = "unknown";

	switch (action) {
	case SYS_RESTART:
		act = "restart";
		break;
	case SYS_HALT:
		act = "halt";
		break;
	case SYS_POWER_OFF:
		act = "power_off";
		break;
	default:
		break;
	}

	mutex_lock(&lbr_lock);
	snprintf(lbr_buffer, sizeof(lbr_buffer), "KERNEL_SHD:%s:%s:%s",
		 act, (const char *)(cmd ? cmd : "none"), current->comm);
	mutex_unlock(&lbr_lock);
	pr_info("recorded shutdown action=%s cmd=%s comm=%s dev=%s\n",
		act, (const char *)(cmd ? cmd : "none"), current->comm,
		READ_ONCE(ufs_flag) ? "ufs" : "mmc");
	return NOTIFY_DONE;
}

static struct notifier_block lbr_reboot_nb = {
	.notifier_call = lbr_reboot_cb,
};

static int lbr_show(struct seq_file *m, void *v)
{
	mutex_lock(&lbr_lock);
	seq_printf(m, "%s\n", lbr_buffer);
	mutex_unlock(&lbr_lock);
	return 0;
}

static int lbr_open(struct inode *inode, struct file *file)
{
	return single_open(file, lbr_show, NULL);
}

static ssize_t lbr_write(struct file *file, const char __user *buf,
			 size_t count, loff_t *off)
{
	char tmp[LAST_BOOT_REASON_MAX_SIZE];
	size_t n = min_t(size_t, count, sizeof(tmp) - 1);

	if (copy_from_user(tmp, buf, n))
		return -EFAULT;
	tmp[n] = '\0';

	mutex_lock(&lbr_lock);
	strscpy(lbr_buffer, strim(tmp), sizeof(lbr_buffer));
	mutex_unlock(&lbr_lock);
	return count;
}

static const struct proc_ops lbr_fops = {
	.proc_open	= lbr_open,
	.proc_read	= seq_read,
	.proc_write	= lbr_write,
	.proc_lseek	= seq_lseek,
	.proc_release	= single_release,
};

static int rec_show(struct seq_file *m, void *v)
{
	seq_printf(m, "shutdown_recorder_enable:%d\n",
		   READ_ONCE(shutdown_recorder_enable));
	return 0;
}

static int rec_open(struct inode *inode, struct file *file)
{
	return single_open(file, rec_show, NULL);
}

static ssize_t rec_write(struct file *file, const char __user *ubuf,
			 size_t cnt, loff_t *off)
{
	char buf[32];
	int val, ret = 0;
	size_t n = min_t(size_t, cnt, sizeof(buf) - 1);

	if (copy_from_user(buf, ubuf, n))
		return -EFAULT;
	buf[n] = '\0';

	ret = kstrtoint(strim(buf), 0, &val);
	if (ret)
		return ret;

	mutex_lock(&lbr_reg_lock);
	if (val && !READ_ONCE(shutdown_recorder_enable)) {
		ret = register_reboot_notifier(&lbr_reboot_nb);
		if (!ret)
			WRITE_ONCE(shutdown_recorder_enable, true);
	} else if (!val && READ_ONCE(shutdown_recorder_enable)) {
		unregister_reboot_notifier(&lbr_reboot_nb);
		WRITE_ONCE(shutdown_recorder_enable, false);
	}
	mutex_unlock(&lbr_reg_lock);
	return ret ? ret : (ssize_t)cnt;
}

static const struct proc_ops rec_fops = {
	.proc_open	= rec_open,
	.proc_read	= seq_read,
	.proc_write	= rec_write,
	.proc_lseek	= seq_lseek,
	.proc_release	= single_release,
};

static int __init oplus_lbr_init(void)
{
	p_lbr = proc_create("last_boot_reason", 0660, NULL, &lbr_fops);
	if (!p_lbr)
		return -ENOMEM;
	proc_set_user(p_lbr, GLOBAL_ROOT_UID, KGIDT_INIT(1000));

	p_rec = proc_create("shutdown_recorder", 0660, NULL, &rec_fops);
	if (!p_rec) {
		proc_remove(p_lbr);
		p_lbr = NULL;
		return -ENOMEM;
	}
	proc_set_user(p_rec, GLOBAL_ROOT_UID, KGIDT_INIT(1000));
	pr_info("initialized (in-memory mode)\n");
	return 0;
}

static void __exit oplus_lbr_exit(void)
{
	proc_remove(p_rec);
	proc_remove(p_lbr);
	p_rec = NULL;
	p_lbr = NULL;

	mutex_lock(&lbr_reg_lock);
	if (READ_ONCE(shutdown_recorder_enable)) {
		unregister_reboot_notifier(&lbr_reboot_nb);
		WRITE_ONCE(shutdown_recorder_enable, false);
	}
	mutex_unlock(&lbr_reg_lock);
}

module_init(oplus_lbr_init);
module_exit(oplus_lbr_exit);

MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("OPlus last boot reason monitor (Marble 6.6 safe mode)");
