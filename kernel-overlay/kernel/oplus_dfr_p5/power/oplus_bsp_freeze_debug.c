// SPDX-License-Identifier: GPL-2.0-only
/*
 * OPlus freeze debug helper (/proc/oplus_freeze entries) for Marble 6.6.165.
 * Uses native android_vh_try_to_freeze_todo_logging and
 * android_vh_try_to_freeze_todo_unfrozen hooks (no kprobes, no unsafe
 * tasklist_lock list reordering).
 */
#define pr_fmt(fmt) "oplus_freeze_debug: " fmt

#include <linux/atomic.h>
#include <linux/module.h>
#include <linux/proc_fs.h>
#include <linux/seq_file.h>
#include <linux/string.h>
#include <linux/pm_qos.h>
#include <linux/tracepoint.h>
#include <linux/uaccess.h>
#include <linux/uidgid.h>
#include <trace/hooks/power.h>

static bool freeze_logging_on;
static bool ss_order_adv_enable = true;
static atomic64_t unfrozen_seen = ATOMIC64_INIT(0);
static struct proc_dir_entry *freeze_dir;
static bool logging_vh_reg;
static bool unfrozen_vh_reg;

static void oplus_freeze_logging_cb(void *unused, bool *logging_on)
{
	if (logging_on)
		*logging_on = READ_ONCE(freeze_logging_on);
}

static void oplus_freeze_unfrozen_cb(void *unused, struct task_struct *p)
{
	if (!p)
		return;
	atomic64_inc(&unfrozen_seen);
	if (READ_ONCE(freeze_logging_on))
		pr_info("unfrozen task %s:%d state=0x%x\n",
			p->comm, p->pid, READ_ONCE(p->__state));
}

static int logging_show(struct seq_file *m, void *v)
{
	seq_printf(m, "%d\n", READ_ONCE(freeze_logging_on) ? 1 : 0);
	return 0;
}

static int logging_open(struct inode *inode, struct file *file)
{
	return single_open(file, logging_show, NULL);
}

static ssize_t logging_write(struct file *filp, const char __user *ubuf,
			     size_t len, loff_t *data)
{
	char buf[16];
	bool val;
	int ret;
	size_t n = min_t(size_t, len, sizeof(buf) - 1);

	if (copy_from_user(buf, ubuf, n))
		return -EFAULT;
	buf[n] = '\0';
	ret = kstrtobool(strim(buf), &val);
	if (ret)
		return ret;
	WRITE_ONCE(freeze_logging_on, val);
	return len;
}

static const struct proc_ops logging_fops = {
	.proc_open	= logging_open,
	.proc_read	= seq_read,
	.proc_write	= logging_write,
	.proc_lseek	= seq_lseek,
	.proc_release	= single_release,
};

static int ss_adv_show(struct seq_file *m, void *v)
{
	seq_printf(m, "%d\n", READ_ONCE(ss_order_adv_enable) ? 1 : 0);
	return 0;
}

static int ss_adv_open(struct inode *inode, struct file *file)
{
	return single_open(file, ss_adv_show, NULL);
}

static ssize_t ss_adv_write(struct file *filp, const char __user *ubuf,
			    size_t len, loff_t *data)
{
	char buf[16];
	bool val;
	int ret;
	size_t n = min_t(size_t, len, sizeof(buf) - 1);

	if (copy_from_user(buf, ubuf, n))
		return -EFAULT;
	buf[n] = '\0';
	ret = kstrtobool(strim(buf), &val);
	if (ret)
		return ret;
	WRITE_ONCE(ss_order_adv_enable, val);
	return len;
}

static const struct proc_ops ss_adv_fops = {
	.proc_open	= ss_adv_open,
	.proc_read	= seq_read,
	.proc_write	= ss_adv_write,
	.proc_lseek	= seq_lseek,
	.proc_release	= single_release,
};

static int unfrozen_cnt_show(struct seq_file *m, void *v)
{
	seq_printf(m, "%lld\n", (long long)atomic64_read(&unfrozen_seen));
	return 0;
}

static int __init oplus_freeze_debug_init(void)
{
	struct proc_dir_entry *e;

	freeze_dir = proc_mkdir("oplus_freeze", NULL);
	if (!freeze_dir)
		return -ENOMEM;

	e = proc_create("freezing_logging_on", 0664, freeze_dir, &logging_fops);
	if (e)
		proc_set_user(e, GLOBAL_ROOT_UID, KGIDT_INIT(1000));
	e = proc_create("system_server_order_adv_enable", 0664, freeze_dir, &ss_adv_fops);
	if (e)
		proc_set_user(e, GLOBAL_ROOT_UID, KGIDT_INIT(1000));
	proc_create_single("unfrozen_count", 0444, freeze_dir, unfrozen_cnt_show);

	if (!register_trace_android_vh_try_to_freeze_todo_logging(oplus_freeze_logging_cb, NULL))
		logging_vh_reg = true;
	if (!register_trace_android_vh_try_to_freeze_todo_unfrozen(oplus_freeze_unfrozen_cb, NULL))
		unfrozen_vh_reg = true;
	return 0;
}

static void __exit oplus_freeze_debug_exit(void)
{
	proc_remove(freeze_dir);
	freeze_dir = NULL;
	if (unfrozen_vh_reg) {
		unregister_trace_android_vh_try_to_freeze_todo_unfrozen(oplus_freeze_unfrozen_cb, NULL);
		unfrozen_vh_reg = false;
	}
	if (logging_vh_reg) {
		unregister_trace_android_vh_try_to_freeze_todo_logging(oplus_freeze_logging_cb, NULL);
		logging_vh_reg = false;
	}
	tracepoint_synchronize_unregister();
}

module_init(oplus_freeze_debug_init);
module_exit(oplus_freeze_debug_exit);

MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("OPlus freeze debug logging helper (Marble 6.6)");
