// SPDX-License-Identifier: GPL-2.0-only
/*
 * Marble ColorOS sched_info suite (/proc/oplus_sched_info nodes).
 * Aggregates sched_info, task_cpustats, task_load, waker_identify, and
 * close_loop without colliding with built-in /proc/jank_info,
 * /proc/oplus_healthinfo, or power-dfr /proc/oplus_power/top_process.
 */
#include <linux/cred.h>
#include <linux/hash.h>
#include <linux/module.h>
#include <linux/proc_fs.h>
#include <linux/sched/clock.h>
#include <linux/sched/cputime.h>
#include <linux/seq_file.h>
#include <linux/slab.h>
#include <linux/spinlock.h>
#include <linux/tracepoint.h>
#include <linux/uaccess.h>
#include <trace/events/sched.h>
#include "schedinfo_internal.h"

#define SI_HOT_BUCKETS	8U
#define SI_HOT_WAYS	4U
#define SI_HOT_SLOTS	(SI_HOT_BUCKETS * SI_HOT_WAYS)

struct si_cpu_stat {
	u64 switches;
	u64 preempts;
	u64 runtime_ns;
	u64 last_switch_ns;
	u64 max_slice_ns;
};

struct si_hot_entry {
	pid_t pid;
	char comm[TASK_COMM_LEN];
	u64 runtime_ns;
	bool used;
};

struct si_hot_bucket {
	spinlock_t lock;
	struct si_hot_entry ways[SI_HOT_WAYS];
};

static DEFINE_PER_CPU(struct si_cpu_stat, si_cpu_stats);
static struct si_hot_bucket si_hot_buckets[SI_HOT_BUCKETS];
static bool si_enabled = true;
static bool si_hooked;
static struct proc_dir_entry *si_dir;
static struct proc_dir_entry *si_entries[5];

enum si_node {
	SI_VERSION = 0,
	SI_ENABLE,
	SI_CPU_LOADING,
	SI_SCHED_STAT,
	SI_HOT_THREADS,
};

bool si_privileged(void)
{
	return uid_eq(current_uid(), GLOBAL_ROOT_UID) ||
	       uid_eq(current_uid(), KUIDT_INIT(1000));
}

static void si_on_sched_switch(void *unused, bool preempt,
			       struct task_struct *prev,
			       struct task_struct *next,
			       unsigned int prev_state)
{
	struct si_cpu_stat *st;
	u64 now, delta;

	if (!READ_ONCE(si_enabled))
		return;
	st = this_cpu_ptr(&si_cpu_stats);
	now = local_clock();
	st->switches++;
	if (preempt)
		st->preempts++;
	if (st->last_switch_ns && now > st->last_switch_ns) {
		delta = min_t(u64, now - st->last_switch_ns, 500ULL * NSEC_PER_MSEC);
		if (delta > st->max_slice_ns)
			st->max_slice_ns = delta;
	}
	st->last_switch_ns = now;
}

static void si_on_stat_runtime(void *unused, struct task_struct *tsk,
			       u64 runtime, u64 vruntime)
{
	struct si_cpu_stat *st;
	struct si_hot_bucket *bkt;
	unsigned long flags;
	struct si_hot_entry *slot = NULL, *min_slot = NULL;
	int i;

	if (!READ_ONCE(si_enabled) || !tsk || !runtime)
		return;
	st = this_cpu_ptr(&si_cpu_stats);
	st->runtime_ns += runtime;

	si_task_cpustats_on_runtime(tsk, runtime);
	si_task_load_on_runtime(tsk, runtime);

	/* Bounded hashed hot-thread tracking using per-bucket trylock. */
	bkt = &si_hot_buckets[hash_32((u32)tsk->pid, 3)];
	if (spin_trylock_irqsave(&bkt->lock, flags)) {
		for (i = 0; i < SI_HOT_WAYS; i++) {
			struct si_hot_entry *e = &bkt->ways[i];

			if (e->used && e->pid == tsk->pid) {
				slot = e;
				break;
			}
			if (!slot && !e->used)
				slot = e;
			if (!min_slot || e->runtime_ns < min_slot->runtime_ns)
				min_slot = e;
		}
		if (!slot)
			slot = min_slot;
		if (!slot->used || slot->pid != tsk->pid) {
			slot->used = true;
			slot->pid = tsk->pid;
			memcpy(slot->comm, tsk->comm, TASK_COMM_LEN);
			slot->comm[TASK_COMM_LEN - 1] = '\0';
			slot->runtime_ns = 0;
		}
		slot->runtime_ns += runtime;
		spin_unlock_irqrestore(&bkt->lock, flags);
	}
}

static int si_show(struct seq_file *m, void *unused)
{
	enum si_node node = (unsigned long)m->private;
	int cpu, i;

	if (!si_privileged())
		return -EPERM;
	switch (node) {
	case SI_VERSION:
		seq_puts(m, "marble-schedinfo-v1\n");
		break;
	case SI_ENABLE:
		seq_printf(m, "%u\n", READ_ONCE(si_enabled));
		break;
	case SI_CPU_LOADING:
		for_each_possible_cpu(cpu) {
			const struct si_cpu_stat *st = &per_cpu(si_cpu_stats, cpu);

			seq_printf(m, "cpu%d run_ms=%llu\n", cpu,
				   div_u64(READ_ONCE(st->runtime_ns), NSEC_PER_MSEC));
		}
		break;
	case SI_SCHED_STAT:
		for_each_possible_cpu(cpu) {
			const struct si_cpu_stat *st = &per_cpu(si_cpu_stats, cpu);

			seq_printf(m, "cpu%d switches=%llu preempts=%llu run_us=%llu max_slice_us=%llu\n",
				   cpu, READ_ONCE(st->switches), READ_ONCE(st->preempts),
				   div_u64(READ_ONCE(st->runtime_ns), 1000),
				   div_u64(READ_ONCE(st->max_slice_ns), 1000));
		}
		break;
	case SI_HOT_THREADS: {
		struct si_hot_entry *snap;
		unsigned long flags;

		snap = kmalloc_array(SI_HOT_SLOTS, sizeof(*snap), GFP_KERNEL);
		if (!snap)
			return -ENOMEM;
		for (i = 0; i < SI_HOT_BUCKETS; i++) {
			struct si_hot_bucket *bkt = &si_hot_buckets[i];

			spin_lock_irqsave(&bkt->lock, flags);
			memcpy(&snap[i * SI_HOT_WAYS], bkt->ways, sizeof(bkt->ways));
			spin_unlock_irqrestore(&bkt->lock, flags);
		}
		for (i = 0; i < SI_HOT_SLOTS; i++) {
			if (!snap[i].used)
				continue;
			seq_printf(m, "pid=%d comm=%s run_ms=%llu\n",
				   snap[i].pid, snap[i].comm,
				   div_u64(snap[i].runtime_ns, NSEC_PER_MSEC));
		}
		kfree(snap);
		break;
	}
	}
	return 0;
}

static int si_open(struct inode *inode, struct file *file)
{
	return single_open(file, si_show, pde_data(inode));
}

static ssize_t si_write(struct file *f, const char __user *buf, size_t n, loff_t *pos)
{
	enum si_node node = (unsigned long)pde_data(file_inode(f));
	char text[16];
	unsigned int val;

	if (!si_privileged() || node != SI_ENABLE)
		return -EPERM;
	if (!n || n >= sizeof(text))
		return -EINVAL;
	if (copy_from_user(text, buf, n))
		return -EFAULT;
	if (memchr(text, 0, n))
		return -EINVAL;
	text[n] = '\0';
	if (kstrtouint(strim(text), 10, &val) || val > 1)
		return -EINVAL;
	WRITE_ONCE(si_enabled, val != 0);
	return n;
}

static const struct proc_ops si_ops = {
	.proc_open = si_open,
	.proc_read = seq_read,
	.proc_write = si_write,
	.proc_lseek = seq_lseek,
	.proc_release = single_release,
};

static void schedinfo_cleanup(void)
{
	int i;

	si_close_loop_exit();
	si_waker_identify_exit();
	si_task_load_exit();
	si_task_cpustats_exit();
	for (i = ARRAY_SIZE(si_entries) - 1; i >= 0; i--) {
		proc_remove(si_entries[i]);
		si_entries[i] = NULL;
	}
	proc_remove(si_dir);
	si_dir = NULL;
	WRITE_ONCE(si_enabled, false);
	if (si_hooked) {
		unregister_trace_sched_stat_runtime(si_on_stat_runtime, NULL);
		unregister_trace_sched_switch(si_on_sched_switch, NULL);
		tracepoint_synchronize_unregister();
		si_hooked = false;
	}
}

static int __init schedinfo_init(void)
{
	static const char * const names[5] = {
		[SI_VERSION] = "version",
		[SI_ENABLE] = "enable",
		[SI_CPU_LOADING] = "cpu_loading",
		[SI_SCHED_STAT] = "sched_stat",
		[SI_HOT_THREADS] = "hot_threads",
	};
	unsigned long i;
	int ret;

	for (i = 0; i < SI_HOT_BUCKETS; i++)
		spin_lock_init(&si_hot_buckets[i].lock);

	si_dir = proc_mkdir("oplus_sched_info", NULL);
	if (!si_dir)
		return -ENOMEM;
	for (i = 0; i < ARRAY_SIZE(names); i++) {
		si_entries[i] = proc_create_data(names[i],
						 i == SI_ENABLE ? 0660 : 0440,
						 si_dir, &si_ops, (void *)i);
		if (!si_entries[i]) {
			ret = -ENOMEM;
			goto fail;
		}
		proc_set_user(si_entries[i], GLOBAL_ROOT_UID, KGIDT_INIT(1000));
	}
	ret = si_task_cpustats_init();
	if (ret)
		goto fail;
	ret = si_task_load_init();
	if (ret)
		goto fail;
	ret = si_waker_identify_init();
	if (ret)
		goto fail;
	ret = si_close_loop_init();
	if (ret)
		goto fail;
	ret = register_trace_sched_switch(si_on_sched_switch, NULL);
	if (ret)
		goto fail;
	ret = register_trace_sched_stat_runtime(si_on_stat_runtime, NULL);
	if (ret) {
		unregister_trace_sched_switch(si_on_sched_switch, NULL);
		tracepoint_synchronize_unregister();
		goto fail;
	}
	si_hooked = true;
	return 0;
fail:
	schedinfo_cleanup();
	return ret;
}

module_init(schedinfo_init);
module_exit(schedinfo_cleanup);
MODULE_SOFTDEP("pre: sched-walt");
MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("Marble ColorOS sched_info, task_cpustats, task_load, waker_identify and close_loop");
