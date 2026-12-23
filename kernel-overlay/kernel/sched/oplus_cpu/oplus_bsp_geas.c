// SPDX-License-Identifier: GPL-2.0-only
/*
 * Marble Game Energy-Aware Scheduling (oplus_bsp_geas.ko).
 * Adapted dynamically to Marble SM7475 4+3+1 (0-3 Silver / 4-6 Gold / 7 Prime)
 * using real cpufreq_policy OPP tables, dev_pm_opp voltages, and Linux 6.6
 * Energy Model tables (em_perf_table under RCU). Only the wire ABI uses
 * SM8850 array sizes, never its OPP, voltage or power data.
 */
#include <linux/compat.h>
#include <linux/cpu.h>
#include <linux/cpufreq.h>
#include <linux/cred.h>
#include <linux/energy_model.h>
#include <linux/export.h>
#include <linux/math64.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/pid.h>
#include <linux/pm_opp.h>
#include <linux/proc_fs.h>
#include <linux/rcupdate.h>
#include <linux/sched/task.h>
#include <linux/sched/topology.h>
#include <linux/sched/walt.h>
#include <linux/seq_file.h>
#include <linux/slab.h>
#include <linux/sysctl.h>
#include <linux/uaccess.h>
#include <linux/units.h>

#define GEAS_CLUSTER_NR		3U
#define GEAS_MAX_PIPELINE_TASKS	16U

#include "../walt/game_opt_internal.h"
#include "geas_assist.h"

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
static u64 geas_frame_cnt, geas_recommendations, geas_fallbacks;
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
		c->max_khz = READ_ONCE(pol->max);
		pd = em_cpu_get(c->first_cpu);
		c->nr_opps = pd ? (unsigned int)pd->nr_perf_states : 0;
		cpufreq_cpu_put(pol);
		geas_nr_clusters++;
	}
	WRITE_ONCE(geas_cpu_inited, geas_nr_clusters == GEAS_CLUSTER_NR);
}

/* Called with geas_lock and the CPU hotplug read lock. Keep cluster indices
 * stable even if the first CPU in a shared policy is offline.
 */
static bool geas_limits(unsigned int idx, struct geas_domain *d, u32 lo, u32 hi)
{
	struct geas_cluster_state *c = &geas_clusters[idx];
	unsigned int cpu = cpumask_first_and(&c->cpus, cpu_active_mask);
	struct cpufreq_policy *p;
	unsigned long pressure, capacity;

	if (!c->valid || cpu >= nr_cpu_ids)
		return false;
	p = cpufreq_cpu_get(cpu);
	if (!p)
		return false;
	down_read(&p->rwsem);
	d->min = max(p->min, lo);
	d->max = min(p->max, hi ?: U32_MAX);
	/* Catch a cooling request before the asynchronous policy update runs. */
	d->max = min_t(u32, d->max, READ_ONCE(p->constraints.max_freq.target_value));
	capacity = arch_scale_cpu_capacity(cpu);
	pressure = min_t(unsigned long, capacity, arch_scale_thermal_pressure(cpu));
	if (capacity && pressure) {
		u32 limit = div_u64((u64)p->cpuinfo.max_freq * (capacity - pressure), capacity);

		d->max = min(d->max, max(p->cpuinfo.min_freq, limit));
	}
	c->max_khz = p->max;
	up_read(&p->rwsem);
	cpufreq_cpu_put(p);
	d->targetload = clamp_t(u32, READ_ONCE(geas_targetload[idx]), 20, 100);
	return d->min <= d->max;
}

/* No EM pointer survives rcu_read_unlock(). */
static bool geas_states(unsigned int idx, struct geas_domain *d)
{
	struct em_perf_domain *pd = em_cpu_get(geas_clusters[idx].first_cpu);
	struct em_perf_table *tbl;
	int first, last;

	if (!pd || !cpumask_equal(em_span_cpus(pd), &geas_clusters[idx].cpus))
		return false;
	tbl = rcu_dereference(pd->em_table);
	first = READ_ONCE(pd->min_ps);
	last = READ_ONCE(pd->max_ps);
	if (!tbl || first < 0 || last < first || last >= pd->nr_perf_states)
		return false;
	d->states = &tbl->state[first];
	d->nr = last - first + 1;
	return true;
}

unsigned int oplus_geas_get_target_freq(int cluster, unsigned long util);

unsigned int oplus_geas_get_target_freq(int cluster, unsigned long util)
{
	struct geas_domain domain;
	const struct em_perf_state *ps = NULL;
	unsigned int target = 0;

	if (!READ_ONCE(geas_cpu_enable) || cluster < 0 || cluster >= GEAS_CLUSTER_NR ||
	    util > SCHED_CAPACITY_SCALE)
		return 0;
	cpus_read_lock();
	mutex_lock(&geas_lock);
	if (geas_nr_clusters != GEAS_CLUSTER_NR)
		geas_probe_clusters_locked();
	if (geas_nr_clusters == GEAS_CLUSTER_NR && geas_limits(cluster, &domain, 0, 0)) {
		rcu_read_lock();
		if (geas_states(cluster, &domain))
			ps = geas_pick_state(&domain, util);
		if (ps)
			target = ps->frequency;
		geas_clusters[cluster].last_dyn_power_uw = ps ? ps->power : 0;
		rcu_read_unlock();
	}
	geas_clusters[cluster].last_target_khz = target;
	mutex_unlock(&geas_lock);
	cpus_read_unlock();
	return target;
}
EXPORT_SYMBOL_GPL(oplus_geas_get_target_freq);

#if IS_REACHABLE(CONFIG_OPLUS_FEATURE_SCHED_ASSIST)
static struct proc_dir_entry *geas_assist_entry;
static struct geas_pipeline geas_pipe;

static void geas_drop_pipeline(struct geas_pipeline *pipe)
{
	unsigned int i;

	for (i = 0; i < GEAS_TASKS; i++)
		put_pid(pipe->pid[i]);
	memset(pipe, 0, sizeof(*pipe));
}

static int geas_set_base(const struct geas_base __user *base)
{
	struct geas_pipeline next = {};
	s32 tid[GEAS_TASKS];
	unsigned int i, j;

	if (get_user(next.threads, &base->threads) || get_user(next.mask, &base->map_mask) ||
	    copy_from_user(tid, base->tid, sizeof(tid)) ||
	    copy_from_user(&next.maps, &base->maps, sizeof(next.maps)))
		return -EFAULT;
	if (!next.threads || next.threads > GEAS_TASKS || next.maps.count > GEAS_MAPS)
		return -EINVAL;
	if (!next.maps.count)
		next.maps = geas_default_maps[next.threads - 1];
	next.mask = next.mask ?: 0x3;
	if (!(next.mask & (BIT(next.maps.count) - 1)))
		return -EINVAL;
	for (i = 0; i < next.threads; i++) {
		if (tid[i] <= 0)
			return -EINVAL;
		for (j = 0; j < i; j++)
			if (tid[i] == tid[j])
				return -EINVAL;
	}
	for (i = 0; i < next.threads; i++) {
		next.pid[i] = find_get_pid(tid[i]);
		if (!next.pid[i]) {
			geas_drop_pipeline(&next);
			return -ESRCH;
		}
	}
	mutex_lock(&geas_lock);
	geas_drop_pipeline(&geas_pipe);
	geas_pipe = next;
	mutex_unlock(&geas_lock);
	return 0;
}

static bool geas_recommend(struct geas_load *load)
{
	struct geas_domain domains[GEAS_CLUSTER_NR];
	cpumask_t halted = walt_get_halted_cpus();
	u8 allowed[GEAS_TASKS] = {}, online = 0;
	unsigned int i, cpu;
	bool ok;

	if (!READ_ONCE(geas_cpu_enable) || !geas_pipe.threads)
		return false;
	if (geas_nr_clusters != GEAS_CLUSTER_NR)
		geas_probe_clusters_locked();
	if (geas_nr_clusters != GEAS_CLUSTER_NR || num_possible_cpus() != GEAS_CPUS)
		return false;
	for (cpu = 0; cpu < GEAS_CPUS; cpu++) {
		if (!cpumask_test_cpu(cpu, &geas_clusters[geas_cluster(cpu)].cpus))
			return false;
		if (cpu_active(cpu) && !cpumask_test_cpu(cpu, &halted))
			online |= BIT(cpu);
	}
	for (i = 0; i < geas_pipe.threads; i++) {
		struct task_struct *p = get_pid_task(geas_pipe.pid[i], PIDTYPE_PID);

		if (!p)
			return false;
		if (!(READ_ONCE(p->flags) & (PF_KTHREAD | PF_EXITING))) {
			bool compat = is_compat_thread(task_thread_info(p));

			for (cpu = 0; cpu < GEAS_CPUS; cpu++) {
				if (!cpumask_test_cpu(cpu, &p->cpus_mask))
					continue;
				if (!compat || cpumask_test_cpu(cpu, system_32bit_el0_cpumask()))
					allowed[i] |= BIT(cpu);
			}
		}
		put_task_struct(p);
		if (!(allowed[i] & online))
			return false;
	}
	for (i = 0; i < GEAS_CLUSTER_NR; i++)
		if (!geas_limits(i, &domains[i], load->soft_min[i], load->soft_max[i]))
			return false;
	rcu_read_lock();
	for (i = 0; i < GEAS_CLUSTER_NR; i++)
		if (!geas_states(i, &domains[i]))
			break;
	ok = i == GEAS_CLUSTER_NR && geas_choose(&geas_pipe, load, domains, allowed, online);
	if (ok) {
		for (i = 0; i < GEAS_CLUSTER_NR; i++) {
			const struct geas_domain *d = &domains[i];
			int j;

			geas_clusters[i].last_target_khz = load->out.khz[i];
			for (j = 0; j < d->nr; j++)
				if (d->states[j].frequency == load->out.khz[i]) {
					geas_clusters[i].last_dyn_power_uw = d->states[j].power;
					break;
				}
		}
		geas_frame_cnt++;
		geas_last_frame_ns = ktime_get_ns();
	}
	rcu_read_unlock();
	return ok;
}

static long geas_assist_ioctl(struct file *file, unsigned int cmd, unsigned long arg)
{
	struct geas_msg __user *msg = (void __user *)arg;
	struct geas_load load;
	bool ok;

	if (!geas_privileged())
		return -EPERM;
	if (cmd != GEAS_SET_BASE && cmd != GEAS_UPDATE_LOAD)
		return -ENOTTY;
	if (!access_ok(msg, sizeof(*msg)))
		return -EFAULT;
	if (cmd == GEAS_SET_BASE)
		return geas_set_base(&msg->base);
	if (copy_from_user(&load, &msg->load, offsetof(struct geas_load, out)))
		return -EFAULT;
	cpus_read_lock();
	mutex_lock(&geas_lock);
	ok = geas_recommend(&load);
	if (ok)
		geas_recommendations++;
	else
		geas_fallbacks++;
	mutex_unlock(&geas_lock);
	cpus_read_unlock();
	/* Donor: zero requests userspace fallback, one supplies a fresh result. */
	if (!ok)
		return 0;
	return copy_to_user(&msg->load.out, &load.out, sizeof(load.out)) ? -EFAULT : 1;
}

#ifdef CONFIG_COMPAT
static long geas_assist_compat(struct file *f, unsigned int cmd, unsigned long arg)
{
	return geas_assist_ioctl(f, cmd, (unsigned long)compat_ptr(arg));
}
#endif

static const struct proc_ops geas_assist_ops = {
	.proc_ioctl = geas_assist_ioctl,
#ifdef CONFIG_COMPAT
	.proc_compat_ioctl = geas_assist_compat,
#endif
};
#endif

static int geas_show(struct seq_file *m, void *unused)
{
	enum geas_node node = (unsigned long)m->private;
	unsigned int i;

	if (!geas_privileged())
		return -EPERM;
	cpus_read_lock();
	mutex_lock(&geas_lock);
	if (geas_nr_clusters != GEAS_CLUSTER_NR)
		geas_probe_clusters_locked();
	switch (node) {
	case GEAS_FRAME_ARRIVE:
		seq_printf(m, "frames=%llu last_ns=%llu\n", geas_frame_cnt, geas_last_frame_ns);
		break;
	case GEAS_STATS:
		seq_printf(m, "inited=%d enable=%u clusters=%u frames=%llu debug=0x%x\n",
			   geas_cpu_inited, geas_cpu_enable, geas_nr_clusters,
			   geas_frame_cnt, geas_debug_mask);
		seq_printf(m, "assist=%llu fallback=%llu\n", geas_recommendations, geas_fallbacks);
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
			unsigned int cpu = cpumask_first_and(&c->cpus, cpu_active_mask);
			struct cpufreq_policy *pol = cpu < nr_cpu_ids ? cpufreq_cpu_get(cpu) : NULL;
			struct device *cpu_dev = get_cpu_device(c->first_cpu);
			const struct cpufreq_frequency_table *pos;

			if (!pol)
				continue;
			seq_printf(m, "cluster=%u cpus=%*pbl\n", i, cpumask_pr_args(&c->cpus));
			down_read(&pol->rwsem);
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
			up_read(&pol->rwsem);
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
	cpus_read_unlock();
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

#if IS_REACHABLE(CONFIG_OPLUS_FEATURE_SCHED_ASSIST)
	proc_remove(geas_assist_entry);
	geas_assist_entry = NULL;
	geas_drop_pipeline(&geas_pipe);
#endif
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

	cpus_read_lock();
	mutex_lock(&geas_lock);
	geas_probe_clusters_locked();
	mutex_unlock(&geas_lock);
	cpus_read_unlock();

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
#if IS_REACHABLE(CONFIG_OPLUS_FEATURE_SCHED_ASSIST)
	geas_assist_entry = marble_game_create_geas(&geas_assist_ops);
	if (!geas_assist_entry)
		goto fail;
#endif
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
