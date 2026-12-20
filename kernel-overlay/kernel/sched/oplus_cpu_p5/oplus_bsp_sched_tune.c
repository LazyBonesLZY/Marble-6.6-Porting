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
#include <linux/hash.h>
#include <linux/spinlock.h>
#include <linux/uaccess.h>

#define STUNE_DEFAULT_BOOST	0
#define STUNE_BUCKETS		256U

struct stune_cpu_state {
	int runnable_cnt;
	u64 enqueues;
	u64 dequeues;
};

struct stune_task_slot {
	pid_t pid;
	s8 boost;
	bool used;
};

static DEFINE_PER_CPU(struct stune_cpu_state, stune_cpu);
static DEFINE_RAW_SPINLOCK(stune_map_lock);
static struct stune_task_slot stune_task_map[STUNE_BUCKETS];
static atomic_t stune_map_used = ATOMIC_INIT(0);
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
	int boost;

	if (!READ_ONCE(stune_enable) || !p || cpu < 0 || cpu >= nr_cpu_ids)
		return;
	boost = READ_ONCE(stune_global_boost);
	st = &per_cpu(stune_cpu, cpu);
	WRITE_ONCE(st->runnable_cnt, READ_ONCE(st->runnable_cnt) + 1);
	WRITE_ONCE(st->enqueues, READ_ONCE(st->enqueues) + 1);
	if (boost) {
		unsigned long flags;
		struct stune_task_slot *slot = &stune_task_map[hash_32((u32)p->pid, 8)];

		raw_spin_lock_irqsave(&stune_map_lock, flags);
		if (READ_ONCE(stune_enable)) {
			if (!slot->used)
				atomic_inc(&stune_map_used);
			slot->pid = p->pid;
			slot->boost = (s8)clamp(boost, -100, 100);
			slot->used = true;
		}
		raw_spin_unlock_irqrestore(&stune_map_lock, flags);
	}
}

static void stune_on_dequeue(struct task_struct *p, int cpu)
{
	struct stune_cpu_state *st;
	unsigned long flags;
	struct stune_task_slot *slot;
	int cnt;

	if (!p || cpu < 0 || cpu >= nr_cpu_ids)
		return;
	if (atomic_read(&stune_map_used)) {
		slot = &stune_task_map[hash_32((u32)p->pid, 8)];
		raw_spin_lock_irqsave(&stune_map_lock, flags);
		if (slot->used && slot->pid == p->pid) {
			slot->used = false;
			atomic_add_unless(&stune_map_used, -1, 0);
		}
		raw_spin_unlock_irqrestore(&stune_map_lock, flags);
	}
	if (!READ_ONCE(stune_enable))
		return;
	st = &per_cpu(stune_cpu, cpu);
	cnt = READ_ONCE(st->runnable_cnt);
	if (cnt > 0)
		WRITE_ONCE(st->runnable_cnt, cnt - 1);
	WRITE_ONCE(st->dequeues, READ_ONCE(st->dequeues) + 1);
}

static const struct marble_stune_ops marble_stune_hooks = {
	.on_enqueue = stune_on_enqueue,
	.on_dequeue = stune_on_dequeue,
};

unsigned long stune_util(int cpu, unsigned long util);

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
		unsigned long flags;

		if (val != 0 && val != 1)
			return -EINVAL;
		WRITE_ONCE(stune_enable, (unsigned int)val);
		if (!val) {
			int cpu;

			synchronize_rcu();
			raw_spin_lock_irqsave(&stune_map_lock, flags);
			memset(stune_task_map, 0, sizeof(stune_task_map));
			atomic_set(&stune_map_used, 0);
			raw_spin_unlock_irqrestore(&stune_map_lock, flags);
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
	memset(stune_task_map, 0, sizeof(stune_task_map));
	atomic_set(&stune_map_used, 0);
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
