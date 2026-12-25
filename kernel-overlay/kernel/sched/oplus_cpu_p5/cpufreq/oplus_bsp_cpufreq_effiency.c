// SPDX-License-Identifier: GPL-2.0-only
/*
 * Marble SM7475 (4+3+1: 0-3/4-6/7) dynamic cpufreq efficiency helper.
 * Derives power-efficiency curves live from cpufreq_policy and Linux 6.6
 * Energy Model (em_perf_table under RCU). Zero hardcoded SM8350/SM8450/SM8550/
 * SM8850 tables. Never raises ceilings above policy->max or thermal limits.
 */
#include <linux/atomic.h>
#include <linux/cpu.h>
#include <linux/cpufreq.h>
#include <linux/cred.h>
#include <linux/energy_model.h>
#include <linux/export.h>
#include <linux/irq_work.h>
#include <linux/math64.h>
#include <linux/mutex.h>
#include <linux/spinlock.h>
#include <linux/workqueue.h>
#include <linux/module.h>
#include <linux/percpu.h>
#include <linux/proc_fs.h>
#include <linux/rcupdate.h>
#include <linux/sched/topology.h>
#include <linux/seq_file.h>
#include <linux/slab.h>
#include <linux/tracepoint.h>
#include <trace/hooks/cpufreq.h>

#define MAX_CLUSTER_PARAMETERS	5
#define MARBLE_EFF_CLUSTERS	3

struct eff_cpu_stats {
	u64 resolve_cnt;
	u64 adjust_cnt;
};

static int debug_mode;
module_param(debug_mode, int, 0664);

static int affect_mode;

/* { affect_freq1, affect_thres1, affect_freq2, affect_thres2, mask_freq } */
static int cluster0_effiency[MAX_CLUSTER_PARAMETERS];
module_param_array(cluster0_effiency, int, NULL, 0664);

static int cluster1_effiency[MAX_CLUSTER_PARAMETERS];
module_param_array(cluster1_effiency, int, NULL, 0664);

static int cluster2_effiency[MAX_CLUSTER_PARAMETERS];
module_param_array(cluster2_effiency, int, NULL, 0664);

static DEFINE_MUTEX(eff_hook_lock);
static struct eff_cpu_stats __percpu *eff_stats;
static bool eff_ready;
static bool eff_exiting;
static bool eff_hooked;
static struct proc_dir_entry *eff_dir;
static struct proc_dir_entry *eff_status_entry;

static int eff_cluster_of_cpu(int cpu)
{
	if (cpu <= 3)
		return 0;
	if (cpu <= 6)
		return 1;
	return 2;
}

static const int *eff_params_for_cluster(int clus)
{
	switch (clus) {
	case 0:
		return cluster0_effiency;
	case 1:
		return cluster1_effiency;
	case 2:
		return cluster2_effiency;
	default:
		return NULL;
	}
}

unsigned int oplus_cpufreq_effiency_adjust(struct cpufreq_policy *policy,
					   unsigned int target_freq);

unsigned int oplus_cpufreq_effiency_adjust(struct cpufreq_policy *policy,
					   unsigned int target_freq)
{
	const int *params;
	struct em_perf_domain *pd;
	struct em_perf_table *tbl;
	unsigned int first, out = target_freq, best = 0;
	int clus, i;

	if (!policy || !READ_ONCE(affect_mode))
		return target_freq;
	first = cpumask_first(policy->related_cpus);
	if (first >= nr_cpu_ids)
		return target_freq;
	clus = eff_cluster_of_cpu((int)first);
	params = eff_params_for_cluster(clus);
	if (!params)
		return target_freq;

	/* Optional userspace-configured step clamp (never exceeds policy->max). */
	if (params[4] > 0 && out == (unsigned int)params[4]) {
		pd = em_cpu_get((int)first);
		if (pd) {
			rcu_read_lock();
			tbl = rcu_dereference(pd->em_table);
			if (tbl) {
				for (i = 0; i < pd->nr_perf_states; i++) {
					unsigned int f = (unsigned int)tbl->state[i].frequency;

					if (f >= out && !(tbl->state[i].flags & EM_PERF_STATE_INEFFICIENT)) {
						best = f;
						break;
					}
				}
			}
			rcu_read_unlock();
		}
		if (best && best <= policy->max)
			out = best;
	} else if (params[0] > 0 && params[1] > 0 &&
		   out > (unsigned int)params[0] &&
		   out <= (unsigned int)params[0] + (unsigned int)params[1]) {
		out = min((unsigned int)params[0], policy->max);
	} else if (params[2] > 0 && params[3] > 0 &&
		   out > (unsigned int)params[2] &&
		   out <= (unsigned int)params[2] + (unsigned int)params[3]) {
		out = min((unsigned int)params[2], policy->max);
	}

	out = clamp_t(unsigned int, out, policy->min, policy->max);
	return out;
}
EXPORT_SYMBOL_GPL(oplus_cpufreq_effiency_adjust);

#define EFF_DBG_RING_SIZE	16U

struct eff_dbg_msg {
	unsigned int cpu;
	unsigned int old_freq;
	unsigned int new_freq;
};

static DEFINE_RAW_SPINLOCK(eff_dbg_lock);
static struct eff_dbg_msg eff_dbg_ring[EFF_DBG_RING_SIZE];
static unsigned int eff_dbg_head;
static unsigned int eff_dbg_tail;

static void eff_dbg_work_fn(struct work_struct *work)
{
	struct eff_dbg_msg msg;
	unsigned long flags;

	for (;;) {
		raw_spin_lock_irqsave(&eff_dbg_lock, flags);
		if (eff_dbg_tail == eff_dbg_head) {
			raw_spin_unlock_irqrestore(&eff_dbg_lock, flags);
			break;
		}
		msg = eff_dbg_ring[eff_dbg_tail % EFF_DBG_RING_SIZE];
		eff_dbg_tail++;
		raw_spin_unlock_irqrestore(&eff_dbg_lock, flags);

		pr_info_ratelimited("cpufreq_effiency: cpu%u %u->%u kHz\n",
				    msg.cpu, msg.old_freq, msg.new_freq);
	}
}

static DECLARE_WORK(eff_dbg_work, eff_dbg_work_fn);

static void eff_dbg_irq_fn(struct irq_work *work)
{
	schedule_work(&eff_dbg_work);
}

static DEFINE_IRQ_WORK(eff_dbg_irq_work, eff_dbg_irq_fn);

static void eff_defer_debug_log(unsigned int cpu, unsigned int old_freq,
				unsigned int new_freq)
{
	unsigned long flags;
	bool kick = false;

	raw_spin_lock_irqsave(&eff_dbg_lock, flags);
	if (eff_dbg_head - eff_dbg_tail < EFF_DBG_RING_SIZE) {
		eff_dbg_ring[eff_dbg_head % EFF_DBG_RING_SIZE] = (struct eff_dbg_msg){
			.cpu = cpu,
			.old_freq = old_freq,
			.new_freq = new_freq,
		};
		eff_dbg_head++;
		kick = true;
	}
	raw_spin_unlock_irqrestore(&eff_dbg_lock, flags);

	if (kick)
		irq_work_queue(&eff_dbg_irq_work);
}

static void eff_on_resolve_freq(void *unused, struct cpufreq_policy *policy,
				unsigned int *target_freq,
				unsigned int old_target_freq)
{
	unsigned int adj;

	if (!policy || !target_freq || unlikely(!eff_stats))
		return;
	this_cpu_inc(eff_stats->resolve_cnt);

	if (!READ_ONCE(affect_mode))
		return;
	adj = oplus_cpufreq_effiency_adjust(policy, *target_freq);
	if (adj != *target_freq) {
		*target_freq = adj;
		this_cpu_inc(eff_stats->adjust_cnt);
		if (READ_ONCE(debug_mode))
			eff_defer_debug_log(policy->cpu, old_target_freq, adj);
	}
}

static int eff_sync_hook_locked(void)
{
	bool need = eff_ready && !eff_exiting && READ_ONCE(affect_mode) != 0;
	int ret;

	if (need && !eff_hooked) {
		ret = register_trace_android_vh_cpufreq_resolve_freq(
			eff_on_resolve_freq, NULL);
		if (ret)
			return ret;
		eff_hooked = true;
	} else if (!need && eff_hooked) {
		eff_hooked = false;
		unregister_trace_android_vh_cpufreq_resolve_freq(
			eff_on_resolve_freq, NULL);
		tracepoint_synchronize_unregister();
	}
	return 0;
}

static int eff_affect_mode_set(const char *val, const struct kernel_param *kp)
{
	int v, old, ret;

	ret = kstrtoint(val, 0, &v);
	if (ret)
		return ret;

	mutex_lock(&eff_hook_lock);
	if (eff_exiting) {
		mutex_unlock(&eff_hook_lock);
		return -ENODEV;
	}
	old = READ_ONCE(affect_mode);
	WRITE_ONCE(affect_mode, v);
	ret = eff_sync_hook_locked();
	if (ret)
		WRITE_ONCE(affect_mode, old);
	mutex_unlock(&eff_hook_lock);
	return ret;
}

static const struct kernel_param_ops eff_affect_mode_ops = {
	.set = eff_affect_mode_set,
	.get = param_get_int,
};
module_param_cb(affect_mode, &eff_affect_mode_ops, &affect_mode, 0664);

static int eff_status_show(struct seq_file *m, void *unused)
{
	cpumask_t seen;
	u64 rcnt = 0, acnt = 0;
	int cpu;

	if (!uid_eq(current_uid(), GLOBAL_ROOT_UID) &&
	    !uid_eq(current_uid(), KUIDT_INIT(1000)))
		return -EPERM;

	if (likely(eff_stats)) {
		for_each_possible_cpu(cpu) {
			const struct eff_cpu_stats *s = per_cpu_ptr(eff_stats, cpu);

			rcnt += READ_ONCE(s->resolve_cnt);
			acnt += READ_ONCE(s->adjust_cnt);
		}
	}

	seq_printf(m, "affect_mode=%d debug_mode=%d resolves=%llu adjusts=%llu\n",
		   READ_ONCE(affect_mode), READ_ONCE(debug_mode), rcnt, acnt);

	cpumask_clear(&seen);
	cpus_read_lock();
	for_each_online_cpu(cpu) {
		struct cpufreq_policy *pol;
		struct em_perf_domain *pd;
		struct em_perf_table *tbl;
		struct em_perf_state *snap = NULL;
		unsigned int cur, min_f, max_f;
		int first, clus, i, nr_states = 0;

		if (cpumask_test_cpu(cpu, &seen))
			continue;
		pol = cpufreq_cpu_get(cpu);
		if (!pol)
			continue;
		down_read(&pol->rwsem);
		cpumask_or(&seen, &seen, pol->related_cpus);
		first = (int)cpumask_first(pol->related_cpus);
		cur = pol->cur;
		min_f = pol->min;
		max_f = pol->max;
		up_read(&pol->rwsem);
		clus = eff_cluster_of_cpu(first);
		pd = em_cpu_get(first);
		seq_printf(m, "cluster=%d cpus=%*pbl cur=%u min=%u max=%u states=%d\n",
			   clus, cpumask_pr_args(pol->related_cpus),
			   cur, min_f, max_f, pd ? pd->nr_perf_states : 0);
		if (pd && pd->nr_perf_states > 0) {
			snap = kcalloc(pd->nr_perf_states, sizeof(*snap), GFP_KERNEL);
			if (snap) {
				rcu_read_lock();
				tbl = rcu_dereference(pd->em_table);
				if (tbl) {
					nr_states = pd->nr_perf_states;
					memcpy(snap, tbl->state, nr_states * sizeof(*snap));
				}
				rcu_read_unlock();
				for (i = 0; i < nr_states; i++) {
					const struct em_perf_state *ps = &snap[i];

					seq_printf(m, "  khz=%lu perf=%lu power=%lu cost=%lu ineff=%d\n",
						   ps->frequency, ps->performance, ps->power,
						   ps->cost, !!(ps->flags & EM_PERF_STATE_INEFFICIENT));
				}
				kfree(snap);
			}
		}
		cpufreq_cpu_put(pol);
	}
	cpus_read_unlock();
	return 0;
}

static void eff_cleanup(void)
{
	proc_remove(eff_status_entry);
	proc_remove(eff_dir);
	eff_status_entry = NULL;
	eff_dir = NULL;
	mutex_lock(&eff_hook_lock);
	eff_exiting = true;
	eff_ready = false;
	eff_sync_hook_locked();
	mutex_unlock(&eff_hook_lock);
	irq_work_sync(&eff_dbg_irq_work);
	cancel_work_sync(&eff_dbg_work);
	free_percpu(eff_stats);
	eff_stats = NULL;
}

static void __exit eff_exit(void)
{
	eff_cleanup();
}

static int __init eff_init(void)
{
	int ret;

	eff_stats = alloc_percpu(struct eff_cpu_stats);
	if (!eff_stats)
		return -ENOMEM;

	eff_dir = proc_mkdir("oplus_cpufreq_effiency", NULL);
	if (!eff_dir) {
		free_percpu(eff_stats);
		eff_stats = NULL;
		return -ENOMEM;
	}
	eff_status_entry = proc_create_single("status", 0440, eff_dir, eff_status_show);
	if (!eff_status_entry) {
		eff_cleanup();
		return -ENOMEM;
	}
	proc_set_user(eff_status_entry, GLOBAL_ROOT_UID, KGIDT_INIT(1000));

	mutex_lock(&eff_hook_lock);
	eff_exiting = false;
	eff_ready = true;
	ret = eff_sync_hook_locked();
	mutex_unlock(&eff_hook_lock);
	if (ret) {
		eff_cleanup();
		return ret;
	}
	return 0;
}

module_init(eff_init);
module_exit(eff_exit);
MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("Marble SM7475 4+3+1 dynamic cpufreq efficiency helper");
