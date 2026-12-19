// SPDX-License-Identifier: GPL-2.0-only
/*
 * Marble SM7475 (4+3+1: 0-3/4-6/7) dynamic cpufreq efficiency helper.
 * Derives power-efficiency curves live from cpufreq_policy and Linux 6.6
 * Energy Model (em_perf_table under RCU). Zero hardcoded SM8350/SM8450/SM8550/
 * SM8850 tables. Never raises ceilings above policy->max or thermal limits.
 */
#include <linux/cpufreq.h>
#include <linux/cred.h>
#include <linux/energy_model.h>
#include <linux/export.h>
#include <linux/math64.h>
#include <linux/module.h>
#include <linux/proc_fs.h>
#include <linux/rcupdate.h>
#include <linux/sched/topology.h>
#include <linux/seq_file.h>
#include <linux/spinlock.h>
#include <linux/tracepoint.h>
#include <trace/hooks/cpufreq.h>

#define MAX_CLUSTER_PARAMETERS	5
#define MARBLE_EFF_CLUSTERS	3

static int debug_mode;
module_param(debug_mode, int, 0664);

static int affect_mode;
module_param(affect_mode, int, 0664);

/* { affect_freq1, affect_thres1, affect_freq2, affect_thres2, mask_freq } */
static int cluster0_effiency[MAX_CLUSTER_PARAMETERS];
module_param_array(cluster0_effiency, int, NULL, 0664);

static int cluster1_effiency[MAX_CLUSTER_PARAMETERS];
module_param_array(cluster1_effiency, int, NULL, 0664);

static int cluster2_effiency[MAX_CLUSTER_PARAMETERS];
module_param_array(cluster2_effiency, int, NULL, 0664);

static DEFINE_RAW_SPINLOCK(eff_lock);
static u64 eff_resolve_cnt;
static u64 eff_adjust_cnt;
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

static void eff_on_resolve_freq(void *unused, struct cpufreq_policy *policy,
				unsigned int *target_freq,
				unsigned int old_target_freq)
{
	unsigned int adj;
	unsigned long flags;

	if (!policy || !target_freq)
		return;
	raw_spin_lock_irqsave(&eff_lock, flags);
	eff_resolve_cnt++;
	raw_spin_unlock_irqrestore(&eff_lock, flags);

	if (!READ_ONCE(affect_mode))
		return;
	adj = oplus_cpufreq_effiency_adjust(policy, *target_freq);
	if (adj != *target_freq) {
		*target_freq = adj;
		raw_spin_lock_irqsave(&eff_lock, flags);
		eff_adjust_cnt++;
		raw_spin_unlock_irqrestore(&eff_lock, flags);
		if (READ_ONCE(debug_mode))
			pr_info_ratelimited("cpufreq_effiency: cpu%u %u->%u kHz\n",
					    policy->cpu, old_target_freq, adj);
	}
}

static int eff_status_show(struct seq_file *m, void *unused)
{
	cpumask_t seen;
	unsigned long flags;
	u64 rcnt, acnt;
	int cpu;

	if (!uid_eq(current_uid(), GLOBAL_ROOT_UID) &&
	    !uid_eq(current_uid(), KUIDT_INIT(1000)))
		return -EPERM;

	raw_spin_lock_irqsave(&eff_lock, flags);
	rcnt = eff_resolve_cnt;
	acnt = eff_adjust_cnt;
	raw_spin_unlock_irqrestore(&eff_lock, flags);

	seq_printf(m, "affect_mode=%d debug_mode=%d resolves=%llu adjusts=%llu\n",
		   READ_ONCE(affect_mode), READ_ONCE(debug_mode), rcnt, acnt);

	cpumask_clear(&seen);
	for_each_online_cpu(cpu) {
		struct cpufreq_policy *pol;
		struct em_perf_domain *pd;
		struct em_perf_table *tbl;
		int first, clus, i;

		if (cpumask_test_cpu(cpu, &seen))
			continue;
		pol = cpufreq_cpu_get(cpu);
		if (!pol)
			continue;
		cpumask_or(&seen, &seen, pol->related_cpus);
		first = (int)cpumask_first(pol->related_cpus);
		clus = eff_cluster_of_cpu(first);
		pd = em_cpu_get(first);
		seq_printf(m, "cluster=%d cpus=%*pbl cur=%u min=%u max=%u states=%d\n",
			   clus, cpumask_pr_args(pol->related_cpus),
			   pol->cur, pol->min, pol->max, pd ? pd->nr_perf_states : 0);
		if (pd) {
			rcu_read_lock();
			tbl = rcu_dereference(pd->em_table);
			if (tbl) {
				for (i = 0; i < pd->nr_perf_states; i++) {
					const struct em_perf_state *ps = &tbl->state[i];

					seq_printf(m, "  khz=%lu perf=%lu power=%lu cost=%lu ineff=%d\n",
						   ps->frequency, ps->performance, ps->power,
						   ps->cost, !!(ps->flags & EM_PERF_STATE_INEFFICIENT));
				}
			}
			rcu_read_unlock();
		}
		cpufreq_cpu_put(pol);
	}
	return 0;
}

static void eff_cleanup(void)
{
	proc_remove(eff_status_entry);
	proc_remove(eff_dir);
	eff_status_entry = NULL;
	eff_dir = NULL;
	if (eff_hooked) {
		unregister_trace_android_vh_cpufreq_resolve_freq(eff_on_resolve_freq, NULL);
		tracepoint_synchronize_unregister();
		eff_hooked = false;
	}
}

static void __exit eff_exit(void)
{
	eff_cleanup();
}

static int __init eff_init(void)
{
	int ret;

	eff_dir = proc_mkdir("oplus_cpufreq_effiency", NULL);
	if (!eff_dir)
		return -ENOMEM;
	eff_status_entry = proc_create_single("status", 0440, eff_dir, eff_status_show);
	if (!eff_status_entry) {
		proc_remove(eff_dir);
		eff_dir = NULL;
		return -ENOMEM;
	}
	proc_set_user(eff_status_entry, GLOBAL_ROOT_UID, KGIDT_INIT(1000));

	ret = register_trace_android_vh_cpufreq_resolve_freq(eff_on_resolve_freq, NULL);
	if (ret) {
		eff_cleanup();
		return ret;
	}
	eff_hooked = true;
	return 0;
}

module_init(eff_init);
module_exit(eff_exit);
MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("Marble SM7475 4+3+1 dynamic cpufreq efficiency helper");
