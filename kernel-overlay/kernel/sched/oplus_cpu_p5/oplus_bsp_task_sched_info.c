// SPDX-License-Identifier: GPL-2.0-only
/*
 * Marble extended task_sched_info telemetry.
 * Adds ONLY the missing nodes (d_convert, d_backtrace, io_backtrace,
 * limit_table) under sched-walt.ko's permanent /proc/task_info/task_sched_info
 * directory (zero duplicates of marble_task_info.c!), plus
 * /sys/kernel/task_sched_info and update_cpu{,s}_isolate_info() exports.
 */
#include <linux/cpumask.h>
#include <linux/cred.h>
#include <linux/export.h>
#include <linux/kobject.h>
#include <linux/marble_sa.h>
#include <linux/module.h>
#include <linux/proc_fs.h>
#include <linux/seq_file.h>
#include <linux/spinlock.h>
#include <linux/uaccess.h>

static DEFINE_RAW_SPINLOCK(tsi_lock);
static unsigned int tsi_d_convert;
static unsigned int tsi_d_backtrace;
static unsigned int tsi_io_backtrace;
static unsigned int tsi_limit_table[4] = { 10, 20, 50, 100 };
static cpumask_t tsi_isolated_cpus;
static u64 tsi_isolate_events;
static struct kobject *tsi_kobj;
static struct proc_dir_entry *tsi_entries[4];

enum tsi_node {
	TSI_D_CONVERT = 0,
	TSI_D_BACKTRACE,
	TSI_IO_BACKTRACE,
	TSI_LIMIT_TABLE,
};

void update_cpu_isolate_info(int cpu, bool isolated);
void update_cpus_isolate_info(const struct cpumask *mask, bool isolated);

void update_cpu_isolate_info(int cpu, bool isolated)
{
	unsigned long flags;

	if (cpu < 0 || cpu >= nr_cpu_ids)
		return;
	raw_spin_lock_irqsave(&tsi_lock, flags);
	if (isolated)
		cpumask_set_cpu(cpu, &tsi_isolated_cpus);
	else
		cpumask_clear_cpu(cpu, &tsi_isolated_cpus);
	tsi_isolate_events++;
	raw_spin_unlock_irqrestore(&tsi_lock, flags);
}
EXPORT_SYMBOL_GPL(update_cpu_isolate_info);

void update_cpus_isolate_info(const struct cpumask *mask, bool isolated)
{
	unsigned long flags;

	if (!mask)
		return;
	raw_spin_lock_irqsave(&tsi_lock, flags);
	if (isolated)
		cpumask_or(&tsi_isolated_cpus, &tsi_isolated_cpus, mask);
	else
		cpumask_andnot(&tsi_isolated_cpus, &tsi_isolated_cpus, mask);
	tsi_isolate_events++;
	raw_spin_unlock_irqrestore(&tsi_lock, flags);
}
EXPORT_SYMBOL_GPL(update_cpus_isolate_info);

static bool tsi_privileged(void)
{
	return uid_eq(current_uid(), GLOBAL_ROOT_UID) ||
	       uid_eq(current_uid(), KUIDT_INIT(1000));
}

static int tsi_show(struct seq_file *m, void *unused)
{
	enum tsi_node node = (unsigned long)m->private;
	unsigned long flags;
	unsigned int val = 0, lim[4];

	if (!tsi_privileged())
		return -EPERM;
	raw_spin_lock_irqsave(&tsi_lock, flags);
	switch (node) {
	case TSI_D_CONVERT:
		val = tsi_d_convert;
		break;
	case TSI_D_BACKTRACE:
		val = tsi_d_backtrace;
		break;
	case TSI_IO_BACKTRACE:
		val = tsi_io_backtrace;
		break;
	case TSI_LIMIT_TABLE:
		memcpy(lim, tsi_limit_table, sizeof(lim));
		break;
	}
	raw_spin_unlock_irqrestore(&tsi_lock, flags);

	if (node == TSI_LIMIT_TABLE)
		seq_printf(m, "%u %u %u %u\n", lim[0], lim[1], lim[2], lim[3]);
	else
		seq_printf(m, "%u\n", val);
	return 0;
}

static int tsi_open(struct inode *inode, struct file *file)
{
	return single_open(file, tsi_show, pde_data(inode));
}

static ssize_t tsi_write(struct file *f, const char __user *buf, size_t n, loff_t *pos)
{
	enum tsi_node node = (unsigned long)pde_data(file_inode(f));
	char text[64];
	unsigned int val;
	unsigned long flags;

	if (!tsi_privileged())
		return -EPERM;
	if (!n || n >= sizeof(text))
		return -EINVAL;
	if (copy_from_user(text, buf, n))
		return -EFAULT;
	if (memchr(text, '\0', n))
		return -EINVAL;
	text[n] = '\0';

	if (node == TSI_LIMIT_TABLE) {
		unsigned int v[4];

		if (sscanf(strim(text), "%u %u %u %u", &v[0], &v[1], &v[2], &v[3]) != 4)
			return -EINVAL;
		raw_spin_lock_irqsave(&tsi_lock, flags);
		memcpy(tsi_limit_table, v, sizeof(tsi_limit_table));
		raw_spin_unlock_irqrestore(&tsi_lock, flags);
		return n;
	}
	if (kstrtouint(strim(text), 10, &val) || val > 1)
		return -EINVAL;
	raw_spin_lock_irqsave(&tsi_lock, flags);
	if (node == TSI_D_CONVERT)
		tsi_d_convert = val;
	else if (node == TSI_D_BACKTRACE)
		tsi_d_backtrace = val;
	else
		tsi_io_backtrace = val;
	raw_spin_unlock_irqrestore(&tsi_lock, flags);
	return n;
}

static const struct proc_ops tsi_ops = {
	.proc_open = tsi_open,
	.proc_read = seq_read,
	.proc_write = tsi_write,
	.proc_lseek = seq_lseek,
	.proc_release = single_release,
};

static ssize_t isolate_status_show(struct kobject *kobj, struct kobj_attribute *attr, char *buf)
{
	cpumask_t snap;
	u64 events;
	unsigned long flags;

	raw_spin_lock_irqsave(&tsi_lock, flags);
	cpumask_copy(&snap, &tsi_isolated_cpus);
	events = tsi_isolate_events;
	raw_spin_unlock_irqrestore(&tsi_lock, flags);
	return sysfs_emit(buf, "cpus=%*pbl events=%llu\n",
			  cpumask_pr_args(&snap), events);
}

static struct kobj_attribute tsi_attr_iso = __ATTR_RO(isolate_status);

static void tsi_cleanup(void)
{
	int i;

	for (i = ARRAY_SIZE(tsi_entries) - 1; i >= 0; i--) {
		proc_remove(tsi_entries[i]);
		tsi_entries[i] = NULL;
	}
	if (tsi_kobj) {
		sysfs_remove_file(tsi_kobj, &tsi_attr_iso.attr);
		kobject_put(tsi_kobj);
		tsi_kobj = NULL;
	}
}

static void __exit tsi_exit(void)
{
	tsi_cleanup();
}

static int __init tsi_init(void)
{
	static const char * const paths[4] = {
		[TSI_D_CONVERT] = "task_info/task_sched_info/d_convert",
		[TSI_D_BACKTRACE] = "task_info/task_sched_info/d_backtrace",
		[TSI_IO_BACKTRACE] = "task_info/task_sched_info/io_backtrace",
		[TSI_LIMIT_TABLE] = "task_info/task_sched_info/limit_table",
	};
	unsigned long i;
	int ret;

	/* Ensure sched-walt.ko is loaded so /proc/task_info/task_sched_info exists. */
	(void)marble_walt_sa_ready();

	tsi_kobj = kobject_create_and_add("task_sched_info", kernel_kobj);
	if (!tsi_kobj)
		return -ENOMEM;
	ret = sysfs_create_file(tsi_kobj, &tsi_attr_iso.attr);
	if (ret) {
		kobject_put(tsi_kobj);
		tsi_kobj = NULL;
		return ret;
	}
	for (i = 0; i < ARRAY_SIZE(paths); i++) {
		tsi_entries[i] = proc_create_data(paths[i], 0660, NULL, &tsi_ops, (void *)i);
		if (!tsi_entries[i]) {
			tsi_cleanup();
			return -ENOMEM;
		}
		proc_set_user(tsi_entries[i], GLOBAL_ROOT_UID, KGIDT_INIT(1000));
	}
	return 0;
}

module_init(tsi_init);
module_exit(tsi_exit);
MODULE_SOFTDEP("pre: sched-walt");
MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("Marble ColorOS extended task_sched_info telemetry");
