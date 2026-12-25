// SPDX-License-Identifier: GPL-2.0-only
/*
 * Power diagnostic sampler adapted for Marble 6.6.165 (QCOM).
 * Uses sched_stat_runtime tracepoint, energy_model, cpufreq_quick_get,
 * and pm_get_active_wakeup_sources (no MTK cmdq, no internal sched.h).
 */
#define pr_fmt(fmt) "oplus_power_diag: " fmt

#include <linux/cpufreq.h>
#include <linux/energy_model.h>
#include <linux/jiffies.h>
#include <linux/kobject.h>
#include <linux/sched.h>
#include <linux/slab.h>
#include <linux/sort.h>
#include <linux/spinlock.h>
#include <linux/suspend.h>
#include <linux/sysfs.h>
#include <linux/timer.h>
#include <linux/tracepoint.h>
#include <linux/vmalloc.h>

#include "oplus_dfr_power_internal.h"

#define DIAG_MAX_SAMPLES	256
#define DIAG_MAX_TASKS		256
#define DIAG_WS_BUF_LEN		256
#define DIAG_TOP_PRINT		10
#define DIAG_INTERVAL_MIN_S	5
#define DIAG_INTERVAL_MAX_S	600
#define DIAG_WINDOW_S		5

struct diag_sample {
	pid_t pid;
	pid_t tgid;
	u64 runtime_ns;
	unsigned long jiff;
	unsigned int freq_khz;
	bool little_core;
	char comm[TASK_COMM_LEN];
};

struct diag_cpu_buf {
	unsigned int idx;
	unsigned int cur_freq_khz;
	struct diag_sample samples[DIAG_MAX_SAMPLES];
};

struct diag_task_stat {
	pid_t pid;
	pid_t tgid;
	u64 runtime_ns;
	u64 energy_proxy;
	u64 lcore_energy;
	char comm[TASK_COMM_LEN];
};

static struct diag_cpu_buf *cpu_bufs;
static struct diag_task_stat *task_stats;
static DEFINE_MUTEX(diag_stat_lock);
static DEFINE_MUTEX(diag_toggle_lock);

static struct timer_list diag_timer;
static struct notifier_block diag_pm_nb;
static bool diag_suspended;
static bool diag_unloading;
static bool diag_sysfs_added;
static bool diag_pm_registered;
static struct tracepoint *tp_sched_stat;
static struct tracepoint *tp_cpu_freq;
static bool diag_tp_registered;
static bool diag_freq_registered;

static unsigned int diag_interval_s = 30;
static unsigned int pm_qos_debug_flag;

static void diag_cpu_freq_probe(void *unused, unsigned int frequency,
				unsigned int cpu_id)
{
	struct diag_cpu_buf *bufs = READ_ONCE(cpu_bufs);

	if (bufs && cpu_id < nr_cpu_ids)
		WRITE_ONCE(bufs[cpu_id].cur_freq_khz, frequency);
}

static u64 diag_get_power(int cpu, unsigned int freq_khz)
{
	struct em_perf_domain *domain;
	struct em_perf_table *table;
	u64 power = 0;
	int i;

	domain = em_cpu_get(cpu);
	if (!domain)
		return 0;

	rcu_read_lock();
	table = rcu_dereference(domain->em_table);
	if (table) {
		for (i = domain->nr_perf_states - 1; i >= 0; i--) {
			if (table->state[i].frequency == freq_khz) {
				power = table->state[i].power;
				break;
			}
		}
	}
	rcu_read_unlock();
	return power;
}

static void diag_sched_runtime_probe(void *unused, struct task_struct *tsk,
				     u64 runtime, u64 vruntime)
{
	struct diag_cpu_buf *bufs = READ_ONCE(cpu_bufs);
	int cpu;
	unsigned int idx;
	struct diag_sample *s;

	if (!tsk || !bufs)
		return;
	if (!READ_ONCE(pm_qos_debug_flag))
		return;

	cpu = smp_processor_id();
	if (cpu < 0 || cpu >= nr_cpu_ids)
		return;

	idx = bufs[cpu].idx % DIAG_MAX_SAMPLES;
	s = &bufs[cpu].samples[idx];
	s->pid = tsk->pid;
	s->tgid = tsk->tgid;
	s->runtime_ns = runtime;
	s->jiff = jiffies;
	s->freq_khz = READ_ONCE(bufs[cpu].cur_freq_khz);
	s->little_core = arch_scale_cpu_capacity(cpu) < SCHED_CAPACITY_SCALE;
	strscpy(s->comm, tsk->comm, sizeof(s->comm));
	WRITE_ONCE(bufs[cpu].idx, idx + 1);
}

static int diag_stat_cmp(const void *a, const void *b)
{
	const struct diag_task_stat *sa = a;
	const struct diag_task_stat *sb = b;

	if (sb->energy_proxy > sa->energy_proxy)
		return 1;
	if (sb->energy_proxy < sa->energy_proxy)
		return -1;
	return 0;
}

static void diag_accumulate_and_log(void)
{
	struct diag_cpu_buf *bufs = smp_load_acquire(&cpu_bufs);
	struct diag_task_stat *stats = smp_load_acquire(&task_stats);
	unsigned long cutoff = jiffies - DIAG_WINDOW_S * HZ;
	unsigned int count = 0;
	int cpu, i, j;
	char ws_buf[DIAG_WS_BUF_LEN];

	if (!bufs || !stats)
		return;

	mutex_lock(&diag_stat_lock);
	memset(stats, 0, DIAG_MAX_TASKS * sizeof(*stats));

	for_each_possible_cpu(cpu) {
		for (i = 0; i < DIAG_MAX_SAMPLES; i++) {
			struct diag_sample *s = &bufs[cpu].samples[i];
			struct diag_task_stat *ts = NULL;
			u64 pwr;

			if (!s->pid || time_before(s->jiff, cutoff))
				continue;

			for (j = 0; j < count; j++) {
				if (stats[j].pid == s->pid) {
					ts = &stats[j];
					break;
				}
			}
			if (!ts) {
				if (count >= DIAG_MAX_TASKS)
					continue;
				ts = &stats[count++];
				ts->pid = s->pid;
				ts->tgid = s->tgid;
				strscpy(ts->comm, s->comm, sizeof(ts->comm));
			}

			pwr = diag_get_power(cpu, s->freq_khz) * (s->runtime_ns >> 20);
			ts->runtime_ns += s->runtime_ns;
			ts->energy_proxy += pwr;
			if (s->little_core)
				ts->lcore_energy += pwr;
		}
	}

	sort(stats, count, sizeof(*stats), diag_stat_cmp, NULL);
	for (i = 0; i < min_t(unsigned int, count, DIAG_TOP_PRINT); i++) {
		pr_info("top[%d] %s pid=%d tgid=%d energy=%llu lcore=%llu rt_ms=%llu\n",
			i, stats[i].comm, stats[i].pid, stats[i].tgid,
			stats[i].energy_proxy, stats[i].lcore_energy,
			div_u64(stats[i].runtime_ns, NSEC_PER_MSEC));
	}
	mutex_unlock(&diag_stat_lock);

	memset(ws_buf, 0, sizeof(ws_buf));
	pm_get_active_wakeup_sources(ws_buf, sizeof(ws_buf));
	pr_info("active_ws: %s\n", ws_buf);
}

static void diag_work_fn(struct work_struct *work)
{
	if (!READ_ONCE(diag_suspended) && READ_ONCE(pm_qos_debug_flag))
		diag_accumulate_and_log();
}

static DECLARE_WORK(diag_work, diag_work_fn);

static void diag_timer_cb(struct timer_list *t)
{
	if (READ_ONCE(diag_suspended) || !READ_ONCE(pm_qos_debug_flag))
		return;
	schedule_work(&diag_work);
	mod_timer(&diag_timer, jiffies + READ_ONCE(diag_interval_s) * HZ);
}

static int diag_pm_event(struct notifier_block *nb, unsigned long event, void *unused)
{
	switch (event) {
	case PM_SUSPEND_PREPARE:
		mutex_lock(&diag_toggle_lock);
		WRITE_ONCE(diag_suspended, true);
		timer_delete_sync(&diag_timer);
		cancel_work_sync(&diag_work);
		mutex_unlock(&diag_toggle_lock);
		break;
	case PM_POST_SUSPEND:
		mutex_lock(&diag_toggle_lock);
		if (!READ_ONCE(diag_unloading)) {
			WRITE_ONCE(diag_suspended, false);
			if (READ_ONCE(pm_qos_debug_flag))
				mod_timer(&diag_timer,
					  jiffies + READ_ONCE(diag_interval_s) * HZ);
		}
		mutex_unlock(&diag_toggle_lock);
		break;
	default:
		break;
	}
	return NOTIFY_DONE;
}

static ssize_t power_debug_interval_show(struct kobject *kobj,
					 struct kobj_attribute *attr, char *buf)
{
	return sysfs_emit(buf, "%u\n", READ_ONCE(diag_interval_s));
}

static ssize_t power_debug_interval_store(struct kobject *kobj,
					  struct kobj_attribute *attr,
					  const char *buf, size_t count)
{
	unsigned int val;

	if (kstrtouint(buf, 0, &val))
		return -EINVAL;
	if (val < DIAG_INTERVAL_MIN_S || val > DIAG_INTERVAL_MAX_S)
		return -EINVAL;

	WRITE_ONCE(diag_interval_s, val);
	return count;
}

static struct kobj_attribute power_debug_interval_attr =
	__ATTR_RW(power_debug_interval);

static ssize_t pm_qos_flag_show(struct kobject *kobj,
				struct kobj_attribute *attr, char *buf)
{
	return sysfs_emit(buf, "%u\n", READ_ONCE(pm_qos_debug_flag));
}

static int diag_ensure_buffers_locked(void)
{
	struct diag_cpu_buf *bufs;
	struct diag_task_stat *stats;

	if (cpu_bufs && task_stats)
		return 0;

	bufs = cpu_bufs;
	if (!bufs) {
		bufs = vzalloc(array_size(nr_cpu_ids, sizeof(*bufs)));
		if (!bufs)
			return -ENOMEM;
	}

	stats = task_stats;
	if (!stats) {
		stats = vzalloc(DIAG_MAX_TASKS * sizeof(*stats));
		if (!stats) {
			if (!cpu_bufs)
				vfree(bufs);
			return -ENOMEM;
		}
	}

	smp_store_release(&cpu_bufs, bufs);
	smp_store_release(&task_stats, stats);
	return 0;
}

static ssize_t pm_qos_flag_store(struct kobject *kobj,
				 struct kobj_attribute *attr,
				 const char *buf, size_t count)
{
	unsigned int val;
	int ret = 0;

	if (kstrtouint(buf, 0, &val))
		return -EINVAL;

	mutex_lock(&diag_toggle_lock);
	if (val) {
		bool freq_newly_registered = false;

		if (READ_ONCE(diag_unloading)) {
			ret = -ENODEV;
			goto out_unlock;
		}
		ret = diag_ensure_buffers_locked();
		if (ret)
			goto out_unlock;

		if (!diag_freq_registered && tp_cpu_freq) {
			int cpu;

			for_each_possible_cpu(cpu)
				WRITE_ONCE(cpu_bufs[cpu].cur_freq_khz, 0);
			if (!tracepoint_probe_register(tp_cpu_freq,
						       diag_cpu_freq_probe, NULL)) {
				diag_freq_registered = true;
				freq_newly_registered = true;
				for_each_possible_cpu(cpu) {
					unsigned int freq = cpufreq_quick_get(cpu);

					if (freq)
						cmpxchg(&cpu_bufs[cpu].cur_freq_khz, 0, freq);
				}
			}
		}
		if (!diag_tp_registered && tp_sched_stat) {
			ret = tracepoint_probe_register(tp_sched_stat,
							diag_sched_runtime_probe, NULL);
			if (ret) {
				if (freq_newly_registered && diag_freq_registered) {
					tracepoint_probe_unregister(tp_cpu_freq,
								    diag_cpu_freq_probe, NULL);
					diag_freq_registered = false;
					tracepoint_synchronize_unregister();
				}
				goto out_unlock;
			}
			diag_tp_registered = true;
		}
		WRITE_ONCE(pm_qos_debug_flag, val);
		if (!READ_ONCE(diag_suspended) && !READ_ONCE(diag_unloading))
			mod_timer(&diag_timer, jiffies + READ_ONCE(diag_interval_s) * HZ);
	} else {
		WRITE_ONCE(pm_qos_debug_flag, 0);
		timer_delete_sync(&diag_timer);
		cancel_work_sync(&diag_work);
		if (diag_tp_registered) {
			tracepoint_probe_unregister(tp_sched_stat,
						    diag_sched_runtime_probe, NULL);
			diag_tp_registered = false;
		}
		if (diag_freq_registered) {
			tracepoint_probe_unregister(tp_cpu_freq,
						    diag_cpu_freq_probe, NULL);
			diag_freq_registered = false;
		}
		tracepoint_synchronize_unregister();
	}
out_unlock:
	mutex_unlock(&diag_toggle_lock);
	return ret ? ret : (ssize_t)count;
}

static struct kobj_attribute pm_qos_flag_attr =
	__ATTR_RW(pm_qos_flag);

static struct attribute *power_diag_attrs[] = {
	&power_debug_interval_attr.attr,
	&pm_qos_flag_attr.attr,
	NULL,
};

static const struct attribute_group power_diag_group = {
	.attrs = power_diag_attrs,
};

int pm_power_diag_init(void)
{
	int ret;

	tp_sched_stat = oplus_find_tracepoint("sched_stat_runtime");
	tp_cpu_freq = oplus_find_tracepoint("cpu_frequency");

	timer_setup(&diag_timer, diag_timer_cb, TIMER_DEFERRABLE);

	diag_pm_nb.notifier_call = diag_pm_event;
	ret = register_pm_notifier(&diag_pm_nb);
	if (ret)
		return ret;
	diag_pm_registered = true;

	ret = sysfs_create_group(kernel_kobj, &power_diag_group);
	if (ret)
		goto err_pm;
	diag_sysfs_added = true;

	return 0;

err_pm:
	unregister_pm_notifier(&diag_pm_nb);
	diag_pm_registered = false;
	return ret;
}

void pm_power_diag_exit(void)
{
	WRITE_ONCE(diag_unloading, true);

	if (diag_sysfs_added) {
		sysfs_remove_group(kernel_kobj, &power_diag_group);
		diag_sysfs_added = false;
	}
	if (diag_pm_registered) {
		unregister_pm_notifier(&diag_pm_nb);
		diag_pm_registered = false;
	}

	mutex_lock(&diag_toggle_lock);
	WRITE_ONCE(diag_suspended, true);
	WRITE_ONCE(pm_qos_debug_flag, 0);
	timer_delete_sync(&diag_timer);
	cancel_work_sync(&diag_work);
	if (diag_tp_registered) {
		tracepoint_probe_unregister(tp_sched_stat,
					    diag_sched_runtime_probe, NULL);
		diag_tp_registered = false;
	}
	if (diag_freq_registered) {
		tracepoint_probe_unregister(tp_cpu_freq,
					    diag_cpu_freq_probe, NULL);
		diag_freq_registered = false;
	}
	tracepoint_synchronize_unregister();
	vfree(task_stats);
	vfree(cpu_bufs);
	task_stats = NULL;
	cpu_bufs = NULL;
	mutex_unlock(&diag_toggle_lock);
}
