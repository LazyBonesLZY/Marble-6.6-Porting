// SPDX-License-Identifier: GPL-2.0-only
/*
 * Marble Game Energy-Aware Scheduling (oplus_bsp_geas.ko).
 * Adapted dynamically to Marble SM7475 4+3+1 (0-3 Silver / 4-6 Gold / 7 Prime)
 * using real cpufreq_policy OPP tables, dev_pm_opp voltages, and Linux 6.6
 * Energy Model tables (em_perf_table under RCU). Zero SM8850 constants.
 */
#include <linux/cpu.h>
#include <linux/cpufreq.h>
#include <linux/cred.h>
#include <linux/energy_model.h>
#include <linux/export.h>
#include <linux/math64.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/pm_opp.h>
#include <linux/proc_fs.h>
#include <linux/rcupdate.h>
#include <linux/sched/topology.h>
#include <linux/seq_file.h>
#include <linux/slab.h>
#include <linux/sysctl.h>
#include <linux/uaccess.h>
#include <linux/units.h>

#define GEAS_CLUSTER_NR		3U
#define GEAS_MAX_PIPELINE_TASKS	16U

struct geas_cluster_state {
	bool valid;
	unsigned int first_cpu;
	cpumask_t cpus;
	unsigned long cap_orig;
	unsigned int nr_opps;
	unsigned int min_khz;
	unsigned int max_khz;
	unsigned int last_target_khz;
	unsigned long last_dyn_power_uw;
};

static DEFINE_MUTEX(geas_lock);
static int geas_cpu_inited;
static unsigned int geas_cpu_enable = 1;
static unsigned int geas_targetload[GEAS_CLUSTER_NR] = { 85, 80, 75 };
static unsigned int geas_pipeline_pids[GEAS_MAX_PIPELINE_TASKS];
static unsigned int geas_debug_mask;
static u64 geas_frame_cnt;
static u64 geas_last_frame_ns;
static struct geas_cluster_state geas_clusters[GEAS_CLUSTER_NR];
static unsigned int geas_nr_clusters;

static struct ctl_table_header *geas_sysctl_hdr;
static struct proc_dir_entry *geas_dir;
static struct proc_dir_entry *geas_entries[4];
static unsigned int geas_zero;
static unsigned int geas_one = 1;
static unsigned int geas_hundred = 100;

enum geas_node {
	GEAS_FRAME_ARRIVE = 0,
	GEAS_OPP_TABLE,
	GEAS_DYN_EM,
	GEAS_STATS,
};

static bool geas_privileged(void)
{
	return uid_eq(current_uid(), GLOBAL_ROOT_UID) ||
	       uid_eq(current_uid(), KUIDT_INIT(1000));
}

static void geas_probe_clusters_locked(void)
{
	cpumask_t seen;
	int cpu;

	cpumask_clear(&seen);
	memset(geas_clusters, 0, sizeof(geas_clusters));
	geas_nr_clusters = 0;

	for_each_online_cpu(cpu) {
		struct cpufreq_policy *pol;
		struct geas_cluster_state *c;
		struct em_perf_domain *pd;

		if (cpumask_test_cpu(cpu, &seen) || geas_nr_clusters >= GEAS_CLUSTER_NR)
			continue;
		pol = cpufreq_cpu_get(cpu);
		if (!pol)
			continue;
		cpumask_or(&seen, &seen, pol->related_cpus);
		c = &geas_clusters[geas_nr_clusters];
		c->valid = true;
		c->first_cpu = cpumask_first(pol->related_cpus);
		cpumask_copy(&c->cpus, pol->related_cpus);
		c->cap_orig = arch_scale_cpu_capacity(c->first_cpu);
		c->min_khz = pol->cpuinfo.min_freq;
		c->max_khz = pol->max;
		pd = em_cpu_get(c->first_cpu);
		c->nr_opps = pd ? (unsigned int)pd->nr_perf_states : 0;
		cpufreq_cpu_put(pol);
		geas_nr_clusters++;
	}
	WRITE_ONCE(geas_cpu_inited, geas_nr_clusters > 0 ? 1 : 0);
}

unsigned int oplus_geas_get_target_freq(int cluster, unsigned long util);

unsigned int oplus_geas_get_target_freq(int cluster, unsigned long util)
{
	struct geas_cluster_state *c;
	struct cpufreq_policy *pol;
	struct em_perf_domain *pd;
	struct em_perf_table *tbl;
	unsigned long cap_orig, therm, avail_cap, req_util, power = 0;
	unsigned int target_khz = 0, tload, i;

	if (!READ_ONCE(geas_cpu_enable) || cluster < 0 ||
	    (unsigned int)cluster >= GEAS_CLUSTER_NR)
		return 0;

	mutex_lock(&geas_lock);
	if (!geas_nr_clusters)
		geas_probe_clusters_locked();
	if ((unsigned int)cluster >= geas_nr_clusters || !geas_clusters[cluster].valid) {
		mutex_unlock(&geas_lock);
		return 0;
	}
	c = &geas_clusters[cluster];
	pol = cpufreq_cpu_get(c->first_cpu);
	if (!pol) {
		mutex_unlock(&geas_lock);
		return 0;
	}
	cap_orig = c->cap_orig ?: SCHED_CAPACITY_SCALE;
	therm = arch_scale_thermal_pressure(c->first_cpu);
	avail_cap = therm < cap_orig ? cap_orig - therm : 0;
	tload = clamp_t(unsigned int, READ_ONCE(geas_targetload[cluster]), 20U, 100U);
	req_util = div_u64(util * 100ULL, tload);
	req_util = min(req_util, avail_cap);

	pd = em_cpu_get(c->first_cpu);
	if (pd) {
		rcu_read_lock();
		tbl = rcu_dereference(pd->em_table);
		if (tbl) {
			for (i = 0; i < (unsigned int)pd->nr_perf_states; i++) {
				target_khz = (unsigned int)tbl->state[i].frequency;
				power = tbl->state[i].power;
				if (tbl->state[i].performance >= req_util)
					break;
			}
		}
		rcu_read_unlock();
	}
	if (!target_khz)
		target_khz = (unsigned int)div_u64((u64)pol->cpuinfo.max_freq * req_util,
						   cap_orig);
	/* Always clamp to policy->max and thermal headroom. */
	target_khz = clamp_t(unsigned int, target_khz, pol->cpuinfo.min_freq, pol->max);
	c->max_khz = pol->max;
	c->last_target_khz = target_khz;
	c->last_dyn_power_uw = power;
	if (READ_ONCE(geas_debug_mask) & BIT(cluster))
		pr_info_ratelimited("geas: c%d util=%lu req=%lu target=%u max=%u power=%lu\n",
				    cluster, util, req_util, target_khz, pol->max, power);
	cpufreq_cpu_put(pol);
	mutex_unlock(&geas_lock);
	return target_khz;
}
EXPORT_SYMBOL_GPL(oplus_geas_get_target_freq);

static int geas_show(struct seq_file *m, void *unused)
{
	enum geas_node node = (unsigned long)m->private;
	unsigned int i;

	if (!geas_privileged())
		return -EPERM;
	mutex_lock(&geas_lock);
	if (!geas_nr_clusters)
		geas_probe_clusters_locked();
	switch (node) {
	case GEAS_FRAME_ARRIVE:
		seq_printf(m, "frames=%llu last_ns=%llu\n", geas_frame_cnt, geas_last_frame_ns);
		break;
	case GEAS_STATS:
		seq_printf(m, "inited=%d enable=%u clusters=%u frames=%llu debug=0x%x\n",
			   geas_cpu_inited, geas_cpu_enable, geas_nr_clusters,
			   geas_frame_cnt, geas_debug_mask);
		for (i = 0; i < geas_nr_clusters; i++) {
			const struct geas_cluster_state *c = &geas_clusters[i];

			seq_printf(m, "cluster=%u cpus=%*pbl cap=%lu targetload=%u opps=%u max_khz=%u rec_khz=%u dyn_power=%lu\n",
				   i, cpumask_pr_args(&c->cpus), c->cap_orig,
				   geas_targetload[i], c->nr_opps, c->max_khz,
				   c->last_target_khz, c->last_dyn_power_uw);
		}
		break;
	case GEAS_OPP_TABLE:
		for (i = 0; i < geas_nr_clusters; i++) {
			const struct geas_cluster_state *c = &geas_clusters[i];
			struct cpufreq_policy *pol = cpufreq_cpu_get(c->first_cpu);
			struct device *cpu_dev = get_cpu_device(c->first_cpu);
			const struct cpufreq_frequency_table *pos;

			if (!pol)
				continue;
			seq_printf(m, "cluster=%u cpus=%*pbl\n", i, cpumask_pr_args(&c->cpus));
			if (pol->freq_table) {
				cpufreq_for_each_valid_entry(pos, pol->freq_table) {
					unsigned long mv = 0;

					if (cpu_dev) {
						struct dev_pm_opp *opp =
							dev_pm_opp_find_freq_exact(cpu_dev,
								(unsigned long)pos->frequency * HZ_PER_KHZ,
								true);
						if (!IS_ERR(opp)) {
							mv = dev_pm_opp_get_voltage(opp) / 1000;
							dev_pm_opp_put(opp);
						}
					}
					seq_printf(m, "  khz=%u mv=%lu\n", pos->frequency, mv);
				}
			}
			cpufreq_cpu_put(pol);
		}
		break;
	case GEAS_DYN_EM:
		for (i = 0; i < geas_nr_clusters; i++) {
			const struct geas_cluster_state *c = &geas_clusters[i];
			struct em_perf_domain *pd = em_cpu_get(c->first_cpu);
			struct em_perf_table *tbl;
			int j;

			if (!pd)
				continue;
			seq_printf(m, "cluster=%u cpus=%*pbl states=%d\n",
				   i, cpumask_pr_args(&c->cpus), pd->nr_perf_states);
			if (pd->nr_perf_states > 0) {
				struct em_perf_state *snap =
					kcalloc(pd->nr_perf_states, sizeof(*snap), GFP_KERNEL);
				int nr_states = 0;

				if (snap) {
					rcu_read_lock();
					tbl = rcu_dereference(pd->em_table);
					if (tbl) {
						nr_states = pd->nr_perf_states;
						memcpy(snap, tbl->state, nr_states * sizeof(*snap));
					}
					rcu_read_unlock();
					for (j = 0; j < nr_states; j++)
						seq_printf(m, "  ps=%d khz=%lu perf=%lu power=%lu cost=%lu\n",
							   j, snap[j].frequency,
							   snap[j].performance,
							   snap[j].power,
							   snap[j].cost);
					kfree(snap);
				}
			}
		}
		break;
	}
	mutex_unlock(&geas_lock);
	return 0;
}

static int geas_open(struct inode *inode, struct file *file)
{
	return single_open(file, geas_show, pde_data(inode));
}

static ssize_t geas_write(struct file *f, const char __user *buf, size_t n, loff_t *pos)
{
	enum geas_node node = (unsigned long)pde_data(file_inode(f));
	char text[32];
	unsigned long util = 0;
	unsigned int i;

	if (!geas_privileged() || node != GEAS_FRAME_ARRIVE)
		return -EPERM;
	if (!n || n >= sizeof(text))
		return -EINVAL;
	if (copy_from_user(text, buf, n))
		return -EFAULT;
	if (memchr(text, 0, n))
		return -EINVAL;
	text[n] = '\0';
	if (kstrtoul(strim(text), 10, &util) || util > SCHED_CAPACITY_SCALE)
		return -EINVAL;

	mutex_lock(&geas_lock);
	geas_frame_cnt++;
	geas_last_frame_ns = ktime_get_ns();
	mutex_unlock(&geas_lock);

	for (i = 0; i < GEAS_CLUSTER_NR; i++)
		oplus_geas_get_target_freq((int)i, util);
	return n;
}

static const struct proc_ops geas_ops = {
	.proc_open = geas_open,
	.proc_read = seq_read,
	.proc_write = geas_write,
	.proc_lseek = seq_lseek,
	.proc_release = single_release,
};

static struct ctl_table geas_sysctl_table[] = {
	{
		.procname = "geas_cpu_inited",
		.data = &geas_cpu_inited,
		.maxlen = sizeof(int),
		.mode = 0444,
		.proc_handler = proc_dointvec_minmax,
		.extra1 = &geas_zero,
		.extra2 = &geas_one,
	},
	{
		.procname = "geas_cpu_enable",
		.data = &geas_cpu_enable,
		.maxlen = sizeof(unsigned int),
		.mode = 0664,
		.proc_handler = proc_dointvec_minmax,
		.extra1 = &geas_zero,
		.extra2 = &geas_one,
	},
	{
		.procname = "geas_targetload",
		.data = geas_targetload,
		.maxlen = sizeof(geas_targetload),
		.mode = 0664,
		.proc_handler = proc_dointvec_minmax,
		.extra1 = &geas_zero,
		.extra2 = &geas_hundred,
	},
	{
		.procname = "multitask_pid_list",
		.data = geas_pipeline_pids,
		.maxlen = sizeof(geas_pipeline_pids),
		.mode = 0664,
		.proc_handler = proc_dointvec,
	},
	{
		.procname = "pipline_debug_mask",
		.data = &geas_debug_mask,
		.maxlen = sizeof(unsigned int),
		.mode = 0664,
		.proc_handler = proc_dointvec,
	},
	{}
};

static void geas_cleanup(void)
{
	int i;

	if (geas_sysctl_hdr) {
		unregister_sysctl_table(geas_sysctl_hdr);
		geas_sysctl_hdr = NULL;
	}
	for (i = ARRAY_SIZE(geas_entries) - 1; i >= 0; i--) {
		proc_remove(geas_entries[i]);
		geas_entries[i] = NULL;
	}
	proc_remove(geas_dir);
	geas_dir = NULL;
}

static int __init geas_init(void)
{
	static const char * const names[4] = {
		[GEAS_FRAME_ARRIVE] = "frame_arrive",
		[GEAS_OPP_TABLE] = "opp_table",
		[GEAS_DYN_EM] = "dyn_em",
		[GEAS_STATS] = "stats",
	};
	unsigned long i;

	mutex_lock(&geas_lock);
	geas_probe_clusters_locked();
	mutex_unlock(&geas_lock);

	geas_dir = proc_mkdir("geas", NULL);
	if (!geas_dir)
		return -ENOMEM;
	for (i = 0; i < ARRAY_SIZE(names); i++) {
		geas_entries[i] = proc_create_data(names[i],
						   i == GEAS_FRAME_ARRIVE ? 0660 : 0440,
						   geas_dir, &geas_ops, (void *)i);
		if (!geas_entries[i])
			goto fail;
		proc_set_user(geas_entries[i], GLOBAL_ROOT_UID, KGIDT_INIT(1000));
	}
	geas_sysctl_hdr = register_sysctl("geas/cpu", geas_sysctl_table);
	if (!geas_sysctl_hdr)
		goto fail;
	return 0;
fail:
	geas_cleanup();
	return -ENOMEM;
}

module_init(geas_init);
module_exit(geas_cleanup);
MODULE_SOFTDEP("pre: sched-walt");
MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("Marble SM7475 4+3+1 Game Energy-Aware Scheduling telemetry and target OPP helper");
