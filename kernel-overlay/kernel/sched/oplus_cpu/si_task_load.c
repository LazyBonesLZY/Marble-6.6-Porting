// SPDX-License-Identifier: GPL-2.0-only
/*
 * Marble task_load (/proc/task_info/task_load_info nodes).
 * Tracks target TGID running time, capacity/freq normalized running time,
 * real wall time, and max RT runtime.
 */
#include <linux/cpufreq.h>
#include <linux/math64.h>
#include <linux/proc_fs.h>
#include <linux/sched/rt.h>
#include <linux/sched/topology.h>
#include <linux/seq_file.h>
#include <linux/spinlock.h>
#include <linux/uaccess.h>
#include "schedinfo_internal.h"

static DEFINE_RAW_SPINLOCK(tl_lock);
static bool tl_monitor_status;
static pid_t tl_target_tgid;
static u64 tl_start_ns;
static u64 tl_running_ns;
static u64 tl_norm_running_ns;
static u64 tl_max_rt_ns;
static struct proc_dir_entry *tl_dir;
static struct proc_dir_entry *tl_entries[7];

enum tl_node {
	TL_STATUS = 0,
	TL_RUNNING_TIME,
	TL_NORM_RUNNING_TIME,
	TL_REAL_TIME,
	TL_MAX_RT_RUNTIME,
	TL_NORM_REAL_TIME,
	TL_TARGET_PROCESS,
};

void si_task_load_on_runtime(struct task_struct *tsk, u64 runtime)
{
	int cpu;
	unsigned long cap, freq_cap, flags;
	u64 norm;

	if (!READ_ONCE(tl_monitor_status) || !tsk || !runtime)
		return;
	if (tsk->tgid != READ_ONCE(tl_target_tgid))
		return;
	cpu = task_cpu(tsk);
	if (cpu < 0 || cpu >= nr_cpu_ids)
		return;
	cap = arch_scale_cpu_capacity(cpu);
	freq_cap = arch_scale_freq_capacity(cpu);
	norm = mul_u64_u32_shr(runtime,
			       (u32)((cap * freq_cap) >> SCHED_CAPACITY_SHIFT),
			       SCHED_CAPACITY_SHIFT);

	if (!raw_spin_trylock_irqsave(&tl_lock, flags))
		return;
	tl_running_ns += runtime;
	tl_norm_running_ns += norm;
	if (rt_task(tsk) && runtime > tl_max_rt_ns)
		tl_max_rt_ns = runtime;
	raw_spin_unlock_irqrestore(&tl_lock, flags);
}

static int tl_show(struct seq_file *m, void *unused)
{
	enum tl_node node = (unsigned long)m->private;
	unsigned long flags;
	u64 run, nrun, mrt, real_ns, now;
	pid_t tgid;
	bool en;

	if (!si_privileged())
		return -EPERM;
	now = ktime_get_ns();
	raw_spin_lock_irqsave(&tl_lock, flags);
	en = tl_monitor_status;
	tgid = tl_target_tgid;
	run = tl_running_ns;
	nrun = tl_norm_running_ns;
	mrt = tl_max_rt_ns;
	real_ns = (en && tl_start_ns && now > tl_start_ns) ? now - tl_start_ns : 0;
	raw_spin_unlock_irqrestore(&tl_lock, flags);

	switch (node) {
	case TL_STATUS:
		seq_printf(m, "%u\n", en);
		break;
	case TL_RUNNING_TIME:
		seq_printf(m, "%llu\n", div_u64(run, NSEC_PER_MSEC));
		break;
	case TL_NORM_RUNNING_TIME:
		seq_printf(m, "%llu\n", div_u64(nrun, NSEC_PER_MSEC));
		break;
	case TL_REAL_TIME:
		seq_printf(m, "%llu\n", div_u64(real_ns, NSEC_PER_MSEC));
		break;
	case TL_MAX_RT_RUNTIME:
		seq_printf(m, "%llu\n", div_u64(mrt, 1000));
		break;
	case TL_NORM_REAL_TIME: {
		u32 cap_sum = 0;
		int cpu;

		for_each_possible_cpu(cpu)
			cap_sum += arch_scale_cpu_capacity(cpu);
		seq_printf(m, "%llu\n", mul_u64_u32_shr(real_ns, cap_sum, 30));
		break;
	}
	case TL_TARGET_PROCESS:
		seq_printf(m, "%d\n", tgid);
		break;
	}
	return 0;
}

static int tl_open(struct inode *inode, struct file *file)
{
	return single_open(file, tl_show, pde_data(inode));
}

static ssize_t tl_write(struct file *f, const char __user *buf, size_t n, loff_t *pos)
{
	enum tl_node node = (unsigned long)pde_data(file_inode(f));
	char text[32];
	int val;
	unsigned long flags;

	if (!si_privileged())
		return -EPERM;
	if (node != TL_STATUS && node != TL_TARGET_PROCESS)
		return -EPERM;
	if (!n || n >= sizeof(text))
		return -EINVAL;
	if (copy_from_user(text, buf, n))
		return -EFAULT;
	if (memchr(text, 0, n))
		return -EINVAL;
	text[n] = '\0';
	if (kstrtoint(strim(text), 10, &val))
		return -EINVAL;

	raw_spin_lock_irqsave(&tl_lock, flags);
	if (node == TL_STATUS) {
		if (val != 0 && val != 1) {
			raw_spin_unlock_irqrestore(&tl_lock, flags);
			return -EINVAL;
		}
		WRITE_ONCE(tl_monitor_status, val != 0);
		if (val) {
			tl_start_ns = ktime_get_ns();
			tl_running_ns = 0;
			tl_norm_running_ns = 0;
			tl_max_rt_ns = 0;
		} else {
			tl_start_ns = 0;
		}
	} else {
		if (val < 0) {
			raw_spin_unlock_irqrestore(&tl_lock, flags);
			return -EINVAL;
		}
		WRITE_ONCE(tl_target_tgid, val);
		tl_running_ns = 0;
		tl_norm_running_ns = 0;
		tl_max_rt_ns = 0;
		if (tl_monitor_status)
			tl_start_ns = ktime_get_ns();
	}
	raw_spin_unlock_irqrestore(&tl_lock, flags);
	return n;
}

static const struct proc_ops tl_ops = {
	.proc_open = tl_open,
	.proc_read = seq_read,
	.proc_write = tl_write,
	.proc_lseek = seq_lseek,
	.proc_release = single_release,
};

int si_task_load_init(void)
{
	static const char * const names[7] = {
		[TL_STATUS] = "monitor_status",
		[TL_RUNNING_TIME] = "running_time",
		[TL_NORM_RUNNING_TIME] = "normalize_running_time",
		[TL_REAL_TIME] = "real_time",
		[TL_MAX_RT_RUNTIME] = "max_rt_runtime",
		[TL_NORM_REAL_TIME] = "normalize_real_time",
		[TL_TARGET_PROCESS] = "target_process",
	};
	unsigned long i;

	/* Keep the supplemental sampler separate from sched-walt's native nodes. */
	tl_dir = proc_mkdir("oplus_task_load_info", NULL);
	if (!tl_dir)
		return -ENOMEM;
	for (i = 0; i < ARRAY_SIZE(names); i++) {
		umode_t mode = (i == TL_STATUS || i == TL_TARGET_PROCESS) ? 0660 : 0440;

		tl_entries[i] = proc_create_data(names[i], mode, tl_dir, &tl_ops, (void *)i);
		if (!tl_entries[i]) {
			si_task_load_exit();
			return -ENOMEM;
		}
		proc_set_user(tl_entries[i], GLOBAL_ROOT_UID, KGIDT_INIT(1000));
	}
	return 0;
}

void si_task_load_exit(void)
{
	int i;

	WRITE_ONCE(tl_monitor_status, false);
	for (i = ARRAY_SIZE(tl_entries) - 1; i >= 0; i--) {
		proc_remove(tl_entries[i]);
		tl_entries[i] = NULL;
	}
	proc_remove(tl_dir);
	tl_dir = NULL;
}
