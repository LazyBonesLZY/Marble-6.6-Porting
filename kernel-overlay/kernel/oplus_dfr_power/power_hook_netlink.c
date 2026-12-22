// SPDX-License-Identifier: GPL-2.0-only
/*
 * NETLINK wakeup source diagnostic hook using native wakeup_source_activate
 * tracepoint (no kprobes).
 */
#define pr_fmt(fmt) "oplus_netlink_hook: " fmt

#include <linux/capability.h>
#include <linux/cred.h>
#include <linux/atomic.h>
#include <linux/hardirq.h>
#include <linux/ktime.h>
#include <linux/mutex.h>
#include <linux/proc_fs.h>
#include <linux/seq_file.h>
#include <linux/stacktrace.h>
#include <linux/string.h>
#include <linux/tracepoint.h>
#include <linux/uaccess.h>

#include "oplus_dfr_power_internal.h"

static DEFINE_MUTEX(nl_hook_lock);
static struct tracepoint *tp_ws_activate;
static bool nl_tp_registered;
static bool nl_hook_on;
static atomic64_t last_dump_ns = ATOMIC64_INIT(0);
static struct proc_dir_entry *nl_hook_proc;

static void ws_activate_probe(void *unused, const char *name, unsigned int state)
{
	s64 now_ns, prev_ns;

	if (!name || in_interrupt())
		return;
	if (strcmp(name, "NETLINK"))
		return;

	now_ns = ktime_get_ns();
	prev_ns = atomic64_read(&last_dump_ns);
	if (prev_ns && now_ns - prev_ns <= 5LL * NSEC_PER_SEC)
		return;

	if (atomic64_cmpxchg(&last_dump_ns, prev_ns, now_ns) == prev_ns) {
		pr_info("[oplus_lpm_hook_netlink_start]\n");
		dump_stack();
		pr_info("[oplus_lpm_hook_netlink_end]\n");
	}
}

static int nl_tp_enable(void)
{
	int ret;

	if (nl_tp_registered)
		return 0;

	if (!tp_ws_activate)
		tp_ws_activate = oplus_find_tracepoint("wakeup_source_activate");
	if (!tp_ws_activate)
		return -ENOENT;

	ret = tracepoint_probe_register(tp_ws_activate, ws_activate_probe, NULL);
	if (!ret)
		nl_tp_registered = true;
	return ret;
}

static void nl_tp_disable(void)
{
	if (!nl_tp_registered)
		return;

	tracepoint_probe_unregister(tp_ws_activate, ws_activate_probe, NULL);
	tracepoint_synchronize_unregister();
	nl_tp_registered = false;
}

static int nl_hook_show(struct seq_file *seq, void *v)
{
	seq_printf(seq, "%d\n", READ_ONCE(nl_hook_on));
	return 0;
}

static int nl_hook_open(struct inode *inode, struct file *file)
{
	return single_open(file, nl_hook_show, NULL);
}

static ssize_t nl_hook_write(struct file *file, const char __user *buff,
			     size_t len, loff_t *data)
{
	char buf[16];
	unsigned int val = 0;
	int ret;

	if (!capable(CAP_SYS_ADMIN) && !uid_eq(current_uid(), KUIDT_INIT(1000)))
		return -EPERM;
	if (len == 0 || len >= sizeof(buf))
		return -EINVAL;
	if (copy_from_user(buf, buff, len))
		return -EFAULT;
	buf[len] = '\0';

	ret = kstrtouint(strim(buf), 10, &val);
	if (ret)
		return ret;

	mutex_lock(&nl_hook_lock);
	if (val && !nl_hook_on) {
		ret = nl_tp_enable();
		if (!ret)
			nl_hook_on = true;
	} else if (!val && nl_hook_on) {
		nl_tp_disable();
		nl_hook_on = false;
	}
	mutex_unlock(&nl_hook_lock);

	return ret ? ret : (ssize_t)len;
}

static const struct proc_ops nl_hook_fops = {
	.proc_open	= nl_hook_open,
	.proc_read	= seq_read,
	.proc_write	= nl_hook_write,
	.proc_lseek	= seq_lseek,
	.proc_release	= single_release,
};

int pm_netlink_hook_init(void)
{
	struct proc_dir_entry *dir = pm_get_oplus_lpm_dir();

	tp_ws_activate = oplus_find_tracepoint("wakeup_source_activate");
	if (dir) {
		nl_hook_proc = proc_create("oplus_netlink_hook_on", 0660, dir, &nl_hook_fops);
		if (nl_hook_proc)
			proc_set_user(nl_hook_proc, GLOBAL_ROOT_UID, KGIDT_INIT(1000));
	}
	return 0;
}

void pm_netlink_hook_exit(void)
{
	proc_remove(nl_hook_proc);
	nl_hook_proc = NULL;

	mutex_lock(&nl_hook_lock);
	nl_tp_disable();
	nl_hook_on = false;
	mutex_unlock(&nl_hook_lock);
}
