// SPDX-License-Identifier: GPL-2.0-only
/*
 * Marble sched_tune bridge wired via sched-walt.ko's unload-safe RCU
 * walt_register_stune_ops() (zero android_rvh_* -EBUSY conflicts and zero
 * writes to task_struct::android_oem_data1).
 */
#include <linux/atomic.h>
#include <linux/cred.h>
#include <linux/export.h>
#include <linux/marble_sa.h>
#include <linux/module.h>
#include <linux/proc_fs.h>
#include <linux/seq_file.h>
#include <linux/uaccess.h>

#define STUNE_DEFAULT_BOOST	0

struct stune_cpu_state {
	int runnable_cnt;
	u64 enqueues;
	u64 dequeues;
};

static DEFINE_PER_CPU(struct stune_cpu_state, stune_cpu);
static unsigned int stune_enable;
static int stune_global_boost = STUNE_DEFAULT_BOOST;
static bool stune_registered;
static struct proc_dir_entry *stune_dir;
static struct proc_dir_entry *stune_entries[3];

enum stune_node {
	ST_ENABLE = 0,
	ST_BOOST,
	ST_STATS,
};

static void stune_on_enqueue(struct task_struct *p, int cpu)
{
	struct stune_cpu_state *st;

	if (!READ_ONCE(stune_enable) || !p || cpu < 0 || cpu >= nr_cpu_ids)
		return;
	st = &per_cpu(stune_cpu, cpu);
	WRITE_ONCE(st->runnable_cnt, READ_ONCE(st->runnable_cnt) + 1);
	WRITE_ONCE(st->enqueues, READ_ONCE(st->enqueues) + 1);
}

static void stune_on_dequeue(struct task_struct *p, int cpu)
{
	struct stune_cpu_state *st;
	int cnt;

	if (!READ_ONCE(stune_enable) || !p || cpu < 0 || cpu >= nr_cpu_ids)
		return;
	st = &per_cpu(stune_cpu, cpu);
	cnt = READ_ONCE(st->runnable_cnt);
	if (cnt > 0)
		WRITE_ONCE(st->runnable_cnt, cnt - 1);
	WRITE_ONCE(st->dequeues, READ_ONCE(st->dequeues) + 1);
}

unsigned long stune_util(int cpu, unsigned long util);

static bool stune_apply_util(int cpu, unsigned long *util)
{
	unsigned long next;

	if (!util || !READ_ONCE(stune_enable) || cpu < 0 || cpu >= nr_cpu_ids)
		return false;
	if (!READ_ONCE(stune_global_boost) ||
	    READ_ONCE(per_cpu(stune_cpu, cpu).runnable_cnt) <= 0)
		return false;
	next = stune_util(cpu, *util);
	if (next == *util)
		return false;
	*util = next;
	return true;
}

static const struct marble_stune_ops marble_stune_hooks = {
	.on_enqueue = stune_on_enqueue,
	.on_dequeue = stune_on_dequeue,
	.apply_util = stune_apply_util,
};

unsigned long stune_util(int cpu, unsigned long util)
{
	int boost;
	long margin;

	if (!READ_ONCE(stune_enable) || cpu < 0 || cpu >= nr_cpu_ids)
		return util;
	boost = READ_ONCE(stune_global_boost);
	if (!boost)
		return util;
	margin = (long)util * boost / 100;
	if ((long)util + margin < 0)
		return 0;
	return min_t(unsigned long, SCHED_CAPACITY_SCALE, (unsigned long)((long)util + margin));
}
EXPORT_SYMBOL_GPL(stune_util);

static bool stune_privileged(void)
{
	return uid_eq(current_uid(), GLOBAL_ROOT_UID) ||
	       uid_eq(current_uid(), KUIDT_INIT(1000));
}

static int stune_show(struct seq_file *m, void *unused)
{
	enum stune_node node = (unsigned long)m->private;
	int cpu;

	if (!stune_privileged())
		return -EPERM;
	switch (node) {
	case ST_ENABLE:
		seq_printf(m, "%u\n", READ_ONCE(stune_enable));
		break;
	case ST_BOOST:
		seq_printf(m, "%d\n", READ_ONCE(stune_global_boost));
		break;
	case ST_STATS:
		for_each_possible_cpu(cpu) {
			const struct stune_cpu_state *st = &per_cpu(stune_cpu, cpu);

			seq_printf(m, "cpu%d runnable=%d enq=%llu deq=%llu\n",
				   cpu, READ_ONCE(st->runnable_cnt),
				   READ_ONCE(st->enqueues), READ_ONCE(st->dequeues));
		}
		break;
	}
	return 0;
}

static int stune_open(struct inode *inode, struct file *file)
{
	return single_open(file, stune_show, pde_data(inode));
}

static ssize_t stune_write(struct file *f, const char __user *buf, size_t n, loff_t *pos)
{
	enum stune_node node = (unsigned long)pde_data(file_inode(f));
	char text[16];
	int val;

	if (!stune_privileged() || node == ST_STATS)
		return -EPERM;
	if (!n || n >= sizeof(text))
		return -EINVAL;
	if (copy_from_user(text, buf, n))
		return -EFAULT;
	if (memchr(text, '\0', n))
		return -EINVAL;
	text[n] = '\0';
	if (kstrtoint(strim(text), 10, &val))
		return -EINVAL;
	if (node == ST_ENABLE) {
		if (val != 0 && val != 1)
			return -EINVAL;
		WRITE_ONCE(stune_enable, (unsigned int)val);
		if (!val) {
			int cpu;

			synchronize_rcu();
			for_each_possible_cpu(cpu)
				WRITE_ONCE(per_cpu(stune_cpu, cpu).runnable_cnt, 0);
		}
	} else {
		if (val < -100 || val > 100)
			return -EINVAL;
		WRITE_ONCE(stune_global_boost, val);
	}
	return n;
}

static const struct proc_ops stune_ops = {
	.proc_open = stune_open,
	.proc_read = seq_read,
	.proc_write = stune_write,
	.proc_lseek = seq_lseek,
	.proc_release = single_release,
};

static void stune_cleanup(void)
{
	int i;

	for (i = ARRAY_SIZE(stune_entries) - 1; i >= 0; i--) {
		proc_remove(stune_entries[i]);
		stune_entries[i] = NULL;
	}
	proc_remove(stune_dir);
	stune_dir = NULL;
	WRITE_ONCE(stune_enable, 0);
	if (stune_registered) {
		walt_unregister_stune_ops(&marble_stune_hooks);
		stune_registered = false;
	}
}

static void __exit stune_exit(void)
{
	stune_cleanup();
}

static int __init stune_init(void)
{
	static const char * const names[3] = {
		[ST_ENABLE] = "enable",
		[ST_BOOST] = "boost",
		[ST_STATS] = "stats",
	};
	unsigned long i;
	int ret;

	stune_dir = proc_mkdir("oplus_sched_tune", NULL);
	if (!stune_dir)
		return -ENOMEM;
	for (i = 0; i < ARRAY_SIZE(names); i++) {
		stune_entries[i] = proc_create_data(names[i],
						    i == ST_STATS ? 0440 : 0660,
						    stune_dir, &stune_ops, (void *)i);
		if (!stune_entries[i]) {
			stune_cleanup();
			return -ENOMEM;
		}
		proc_set_user(stune_entries[i], GLOBAL_ROOT_UID, KGIDT_INIT(1000));
	}
	ret = walt_register_stune_ops(&marble_stune_hooks);
	if (ret) {
		stune_cleanup();
		return ret;
	}
	stune_registered = true;
	return 0;
}

module_init(stune_init);
module_exit(stune_exit);
MODULE_SOFTDEP("pre: sched-walt");
MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("Marble ColorOS sched_tune RCU bridge for WALT");
