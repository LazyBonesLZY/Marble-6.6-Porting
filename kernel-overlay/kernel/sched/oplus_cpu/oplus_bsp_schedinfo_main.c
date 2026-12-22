// SPDX-License-Identifier: GPL-2.0-only
/*
 * Marble ColorOS sched_info suite (/proc/oplus_sched_info nodes).
 * Aggregates sched_info, task_cpustats, task_load, waker_identify, and
 * close_loop without colliding with built-in /proc/jank_info,
 * /proc/oplus_healthinfo, or power-dfr /proc/oplus_power/top_process.
 */
#include <linux/cred.h>
#include <linux/hash.h>
#include <linux/ktime.h>
#include <linux/module.h>
#include <linux/mutex.h>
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
#define SI_LAT_BUCKETS	64U
#define SI_LAT_WAYS	4U
#define SI_LAT_HIST_NR	8U

struct si_cpu_stat {
	u64 switches;
	u64 preempts;
	u64 runtime_ns;
	u64 last_switch_ns;
	u64 max_slice_ns;
};

struct si_lat_cpu_stat {
	u64 samples;
	u64 over_thresh;
	u64 max_ns;
	u64 hist[SI_LAT_HIST_NR];
};

struct si_wake_slot {
	pid_t pid;
	u64 wake_ns;
};

struct si_wake_bucket {
	raw_spinlock_t lock;
	struct si_wake_slot ways[SI_LAT_WAYS];
};

struct si_hot_entry {
	pid_t pid;
	char comm[TASK_COMM_LEN];
	u64 runtime_ns;
	bool used;
};

struct si_hot_bucket {
	raw_spinlock_t lock;
	struct si_hot_entry ways[SI_HOT_WAYS];
};

static DEFINE_PER_CPU(struct si_cpu_stat, si_cpu_stats);
static DEFINE_PER_CPU(struct si_lat_cpu_stat, si_lat_stats);
static struct si_hot_bucket si_hot_buckets[SI_HOT_BUCKETS];
static struct si_wake_bucket si_wake_buckets[SI_LAT_BUCKETS];
static DEFINE_MUTEX(si_lat_lock);
static bool si_enabled = true;
static bool si_lat_enabled;
static bool si_lat_hooked;
static unsigned int si_lat_thresh_ms = 10;
static bool si_hooked;
static struct proc_dir_entry *si_dir;
static struct proc_dir_entry *si_entries[8];

enum si_node {
	SI_VERSION = 0,
	SI_ENABLE,
	SI_CPU_LOADING,
	SI_SCHED_STAT,
	SI_HOT_THREADS,
	SI_SCHED_LATENCY,
	SI_SCHED_LATENCY_THRESH,
	SI_LATENCY_DIST,
};

bool si_privileged(void)
{
	return uid_eq(current_uid(), GLOBAL_ROOT_UID) ||
	       uid_eq(current_uid(), KUIDT_INIT(1000));
}

static void si_on_sched_waking(void *unused, struct task_struct *p)
{
	struct si_wake_bucket *bkt;
	struct si_wake_slot *slot = NULL, *oldest = NULL;
	unsigned long flags;
	u64 now;
	int i;

	if (!READ_ONCE(si_lat_enabled) || !p || !p->pid)
		return;
	now = ktime_get_mono_fast_ns();
	bkt = &si_wake_buckets[hash_32((u32)p->pid, 6)];
	if (!raw_spin_trylock_irqsave(&bkt->lock, flags))
		return;
	for (i = 0; i < SI_LAT_WAYS; i++) {
		struct si_wake_slot *s = &bkt->ways[i];

		if (s->pid == p->pid) {
			slot = s;
			break;
		}
		if (!slot && !s->pid)
			slot = s;
		if (!oldest || s->wake_ns < oldest->wake_ns)
			oldest = s;
	}
	if (!slot)
		slot = oldest;
	slot->pid = p->pid;
	slot->wake_ns = now;
	raw_spin_unlock_irqrestore(&bkt->lock, flags);
}

static void si_lat_record_switch(struct task_struct *next)
{
	struct si_wake_bucket *bkt;
	struct si_lat_cpu_stat *ls;
	unsigned long flags;
	u64 now, wake_ns = 0, delta, thresh_ns;
	unsigned int idx;
	int i;

	if (!next || !next->pid)
		return;
	bkt = &si_wake_buckets[hash_32((u32)next->pid, 6)];
	if (!raw_spin_trylock_irqsave(&bkt->lock, flags))
		return;
	for (i = 0; i < SI_LAT_WAYS; i++) {
		if (bkt->ways[i].pid == next->pid) {
			wake_ns = bkt->ways[i].wake_ns;
			bkt->ways[i].pid = 0;
			bkt->ways[i].wake_ns = 0;
			break;
		}
	}
	raw_spin_unlock_irqrestore(&bkt->lock, flags);
	if (!wake_ns)
		return;
	now = ktime_get_mono_fast_ns();
	if (now <= wake_ns)
		return;
	delta = now - wake_ns;
	if (delta > 10ULL * NSEC_PER_SEC)
		return;
	ls = this_cpu_ptr(&si_lat_stats);
	ls->samples++;
	if (delta > ls->max_ns)
		ls->max_ns = delta;
	thresh_ns = (u64)READ_ONCE(si_lat_thresh_ms) * NSEC_PER_MSEC;
	if (thresh_ns && delta >= thresh_ns)
		ls->over_thresh++;
	if (delta < NSEC_PER_MSEC)
		idx = 0;
	else if (delta < 2ULL * NSEC_PER_MSEC)
		idx = 1;
	else if (delta < 4ULL * NSEC_PER_MSEC)
		idx = 2;
	else if (delta < 8ULL * NSEC_PER_MSEC)
		idx = 3;
	else if (delta < 16ULL * NSEC_PER_MSEC)
		idx = 4;
	else if (delta < 32ULL * NSEC_PER_MSEC)
		idx = 5;
	else if (delta < 64ULL * NSEC_PER_MSEC)
		idx = 6;
	else
		idx = 7;
	ls->hist[idx]++;
}

static void si_lat_reset(void)
{
	unsigned long flags;
	int i, cpu;

	for (i = 0; i < SI_LAT_BUCKETS; i++) {
		raw_spin_lock_irqsave(&si_wake_buckets[i].lock, flags);
		memset(si_wake_buckets[i].ways, 0, sizeof(si_wake_buckets[i].ways));
		raw_spin_unlock_irqrestore(&si_wake_buckets[i].lock, flags);
	}
	for_each_possible_cpu(cpu)
		memset(&per_cpu(si_lat_stats, cpu), 0, sizeof(struct si_lat_cpu_stat));
}

static int si_lat_set_enabled(bool on)
{
	int ret = 0;

	mutex_lock(&si_lat_lock);
	if (on == si_lat_enabled) {
		mutex_unlock(&si_lat_lock);
		return 0;
	}
	if (on) {
		si_lat_reset();
		if (!si_lat_hooked) {
			ret = register_trace_sched_waking(si_on_sched_waking, NULL);
			if (ret) {
				mutex_unlock(&si_lat_lock);
				return ret;
			}
			si_lat_hooked = true;
		}
		WRITE_ONCE(si_lat_enabled, true);
	} else {
		WRITE_ONCE(si_lat_enabled, false);
		if (si_lat_hooked) {
			unregister_trace_sched_waking(si_on_sched_waking, NULL);
			tracepoint_synchronize_unregister();
			si_lat_hooked = false;
		}
		si_lat_reset();
	}
	mutex_unlock(&si_lat_lock);
	return 0;
}

static void si_on_sched_switch(void *unused, bool preempt,
			       struct task_struct *prev,
			       struct task_struct *next,
			       unsigned int prev_state)
{
	struct si_cpu_stat *st;
	u64 now, delta;

	if (unlikely(READ_ONCE(si_lat_enabled)))
		si_lat_record_switch(next);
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
	if (raw_spin_trylock_irqsave(&bkt->lock, flags)) {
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
		raw_spin_unlock_irqrestore(&bkt->lock, flags);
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

			raw_spin_lock_irqsave(&bkt->lock, flags);
			memcpy(&snap[i * SI_HOT_WAYS], bkt->ways, sizeof(bkt->ways));
			raw_spin_unlock_irqrestore(&bkt->lock, flags);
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
	case SI_SCHED_LATENCY: {
		u64 samples = 0, over = 0, max_ns = 0;

		for_each_possible_cpu(cpu) {
			const struct si_lat_cpu_stat *ls = &per_cpu(si_lat_stats, cpu);

			samples += READ_ONCE(ls->samples);
			over += READ_ONCE(ls->over_thresh);
			max_ns = max(max_ns, READ_ONCE(ls->max_ns));
		}
		seq_printf(m, "enabled=%u thresh_ms=%u samples=%llu max_us=%llu over_thresh=%llu\n",
			   READ_ONCE(si_lat_enabled), READ_ONCE(si_lat_thresh_ms),
			   samples, div_u64(max_ns, 1000), over);
		break;
	}
	case SI_SCHED_LATENCY_THRESH:
		seq_printf(m, "%u\n", READ_ONCE(si_lat_thresh_ms));
		break;
	case SI_LATENCY_DIST: {
		static const char * const labels[SI_LAT_HIST_NR] = {
			"<1ms", "1-2ms", "2-4ms", "4-8ms",
			"8-16ms", "16-32ms", "32-64ms", ">=64ms",
		};
		u64 sum[SI_LAT_HIST_NR] = {};

		for_each_possible_cpu(cpu) {
			const struct si_lat_cpu_stat *ls = &per_cpu(si_lat_stats, cpu);

			for (i = 0; i < SI_LAT_HIST_NR; i++)
				sum[i] += READ_ONCE(ls->hist[i]);
		}
		for (i = 0; i < SI_LAT_HIST_NR; i++)
			seq_printf(m, "%-8s %llu\n", labels[i], sum[i]);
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

	if (!si_privileged() ||
	    (node != SI_ENABLE && node != SI_SCHED_LATENCY && node != SI_SCHED_LATENCY_THRESH))
		return -EPERM;
	if (!n || n >= sizeof(text))
		return -EINVAL;
	if (copy_from_user(text, buf, n))
		return -EFAULT;
	if (memchr(text, 0, n))
		return -EINVAL;
	text[n] = '\0';
	if (kstrtouint(strim(text), 10, &val))
		return -EINVAL;
	if (node == SI_SCHED_LATENCY_THRESH) {
		if (val < 1 || val > 5000)
			return -EINVAL;
		WRITE_ONCE(si_lat_thresh_ms, val);
		return n;
	}
	if (val > 1)
		return -EINVAL;
	if (node == SI_SCHED_LATENCY) {
		int ret = si_lat_set_enabled(val != 0);

		return ret ? ret : n;
	}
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
	si_lat_set_enabled(false);
	if (si_hooked) {
		unregister_trace_sched_stat_runtime(si_on_stat_runtime, NULL);
		unregister_trace_sched_switch(si_on_sched_switch, NULL);
		tracepoint_synchronize_unregister();
		si_hooked = false;
	}
}

static int __init schedinfo_init(void)
{
	static const char * const names[8] = {
		[SI_VERSION] = "version",
		[SI_ENABLE] = "enable",
		[SI_CPU_LOADING] = "cpu_loading",
		[SI_SCHED_STAT] = "sched_stat",
		[SI_HOT_THREADS] = "hot_threads",
		[SI_SCHED_LATENCY] = "sched_latency",
		[SI_SCHED_LATENCY_THRESH] = "sched_latency_thresh",
		[SI_LATENCY_DIST] = "latency_dist",
	};
	unsigned long i;
	int ret;

	for (i = 0; i < SI_HOT_BUCKETS; i++)
		raw_spin_lock_init(&si_hot_buckets[i].lock);
	for (i = 0; i < SI_LAT_BUCKETS; i++)
		raw_spin_lock_init(&si_wake_buckets[i].lock);

	si_dir = proc_mkdir("oplus_sched_info", NULL);
	if (!si_dir)
		return -ENOMEM;
	for (i = 0; i < ARRAY_SIZE(names); i++) {
		umode_t mode = (i == SI_ENABLE || i == SI_SCHED_LATENCY ||
				i == SI_SCHED_LATENCY_THRESH) ? 0660 : 0440;

		si_entries[i] = proc_create_data(names[i], mode,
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
