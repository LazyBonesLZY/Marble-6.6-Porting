// SPDX-License-Identifier: GPL-2.0-only
/*
 * Marble P1 eas_opt (oplus_iowait + 3-cluster oplus_cap_multiple).
 * Routes through sched-walt.ko unload-safe walt_register_eas_ops() so there
 * is zero android_rvh_* -EBUSY collision and clean module unload.
 */
#include <linux/cred.h>
#include <linux/marble_sa.h>
#include <linux/module.h>
#include <linux/proc_fs.h>
#include <linux/seq_file.h>
#include <linux/uaccess.h>

#define EAS_NR_CLUSTERS 3

static u32 iowait_boost_enabled;
static u32 cap_multiple[EAS_NR_CLUSTERS] = { 100, 100, 100 };
static struct proc_dir_entry *eas_dir;

static bool eas_privileged(void)
{
	return uid_eq(current_uid(), GLOBAL_ROOT_UID) ||
	       uid_eq(current_uid(), KUIDT_INIT(1000));
}

static int eas_cluster_of_cpu(int cpu)
{
	if (cpu <= 3)
		return 0;
	if (cpu <= 6)
		return 1;
	if (cpu == 7)
		return 2;
	return -1;
}

static void marble_eas_set_iowait(struct task_struct *p, int *should_iowait_boost)
{
	if (!should_iowait_boost || !*should_iowait_boost)
		return;
	if (!READ_ONCE(iowait_boost_enabled) && (!p || !marble_sa_task_ux(p)))
		*should_iowait_boost = 0;
}

static void marble_eas_update_cpu_capacity(int cpu, unsigned long *capacity)
{
	int cid;
	u32 mult;

	if (!capacity || !*capacity)
		return;
	cid = eas_cluster_of_cpu(cpu);
	if (cid < 0)
		return;
	mult = READ_ONCE(cap_multiple[cid]);
	if (mult == 100)
		return;
	*capacity = clamp_t(unsigned long, mult_frac(*capacity, mult, 100),
			    1UL, SCHED_CAPACITY_SCALE);
}

static const struct marble_eas_ops eas_walt_ops = {
	.set_iowait = marble_eas_set_iowait,
	.update_cpu_capacity = marble_eas_update_cpu_capacity,
};

enum eas_node { EAS_IO_BOOST, EAS_IO_SKIP_MIN, EAS_CAP_MULT };

static int eas_show(struct seq_file *m, void *unused)
{
	enum eas_node node = (unsigned long)m->private;

	if (!eas_privileged())
		return -EPERM;
	if (node == EAS_IO_BOOST)
		seq_printf(m, "%u\n", READ_ONCE(iowait_boost_enabled));
	else if (node == EAS_IO_SKIP_MIN)
		seq_printf(m, "%u\n", READ_ONCE(marble_eas_iowait_skip_min));
	else
		seq_printf(m, "%u %u %u\n",
			   READ_ONCE(cap_multiple[0]),
			   READ_ONCE(cap_multiple[1]),
			   READ_ONCE(cap_multiple[2]));
	return 0;
}

static int eas_open(struct inode *inode, struct file *file)
{
	return single_open(file, eas_show, pde_data(inode));
}

static ssize_t eas_write(struct file *file, const char __user *buf, size_t count, loff_t *pos)
{
	enum eas_node node = (unsigned long)pde_data(file_inode(file));
	char text[64];
	u32 val, c0, c1, c2;

	if (!eas_privileged())
		return -EPERM;
	if (!count || count >= sizeof(text))
		return -EINVAL;
	if (copy_from_user(text, buf, count))
		return -EFAULT;
	if (memchr(text, '\0', count))
		return -EINVAL;
	text[count] = '\0';

	if (node == EAS_CAP_MULT) {
		if (sscanf(strim(text), "%u %u %u", &c0, &c1, &c2) != 3 ||
		    c0 < 50 || c0 > 200 || c1 < 50 || c1 > 200 || c2 < 50 || c2 > 200)
			return -EINVAL;
		WRITE_ONCE(cap_multiple[0], c0);
		WRITE_ONCE(cap_multiple[1], c1);
		WRITE_ONCE(cap_multiple[2], c2);
	} else {
		if (kstrtou32(strim(text), 10, &val) || val > 1)
			return -EINVAL;
		if (node == EAS_IO_BOOST)
			WRITE_ONCE(iowait_boost_enabled, val);
		else
			WRITE_ONCE(marble_eas_iowait_skip_min, val);
	}
	return count;
}

static const struct proc_ops eas_ops = {
	.proc_open = eas_open,
	.proc_read = seq_read,
	.proc_write = eas_write,
	.proc_lseek = seq_lseek,
	.proc_release = single_release,
};

static int __init marble_eas_init(void)
{
	struct proc_dir_entry *parent = marble_sa_proc_root();
	struct proc_dir_entry *iowait_dir, *e;
	int ret = -ENOMEM;

	eas_dir = proc_mkdir("eas_opt", parent);
	if (!eas_dir)
		return -ENOMEM;
	iowait_dir = proc_mkdir("iowait_config", eas_dir);
	if (!iowait_dir)
		goto err;

	e = proc_create_data("oplus_iowait_boost_enabled", 0660, iowait_dir,
			     &eas_ops, (void *)EAS_IO_BOOST);
	if (!e)
		goto err;
	proc_set_user(e, GLOBAL_ROOT_UID, KGIDT_INIT(1000));

	e = proc_create_data("oplus_iowait_skip_min_enabled", 0660, iowait_dir,
			     &eas_ops, (void *)EAS_IO_SKIP_MIN);
	if (!e)
		goto err;
	proc_set_user(e, GLOBAL_ROOT_UID, KGIDT_INIT(1000));

	e = proc_create_data("oplus_cap_multiple", 0660, eas_dir,
			     &eas_ops, (void *)EAS_CAP_MULT);
	if (!e)
		goto err;
	proc_set_user(e, GLOBAL_ROOT_UID, KGIDT_INIT(1000));

	ret = walt_register_eas_ops(&eas_walt_ops);
	if (ret)
		goto err;
	return 0;

err:
	proc_remove(eas_dir);
	eas_dir = NULL;
	return ret ? ret : -ENOMEM;
}

static void __exit marble_eas_exit(void)
{
	walt_unregister_eas_ops(&eas_walt_ops);
	WRITE_ONCE(marble_eas_iowait_skip_min, 1);
	proc_remove(eas_dir);
	eas_dir = NULL;
}

module_init(marble_eas_init);
module_exit(marble_eas_exit);
MODULE_SOFTDEP("pre: sched-walt oplus_bsp_sched_assist");
MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("Marble ColorOS EAS iowait and capacity optimization for WALT");
