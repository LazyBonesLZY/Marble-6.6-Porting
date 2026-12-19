// SPDX-License-Identifier: GPL-2.0-only
/*
 * Marble OMRG inter-cluster advisory margin coordinator (4+3+1: 0-3/4-6/7).
 * Observes dynamic cpufreq limits and never overrides thermal or MI DCVS max.
 */
#include <linux/cpufreq.h>
#include <linux/export.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/proc_fs.h>
#include <linux/sched/topology.h>
#include <linux/seq_file.h>
#include <linux/uaccess.h>
#include "freqqos_internal.h"

struct omrg_cluster_rule {
	unsigned int first_cpu;
	unsigned int min_khz;
	unsigned int max_khz;
	unsigned int cur_khz;
	unsigned int ratio_pct;
	bool valid;
};

static DEFINE_MUTEX(omrg_lock);
static bool omrg_enabled = true;
static bool omrg_ceiling_free_state;
static u64 omrg_check_cnt;
static struct omrg_cluster_rule omrg_rules[MARBLE_MAX_CLUSTERS];
static unsigned int omrg_nr_clusters;
static struct proc_dir_entry *omrg_dir;
static struct proc_dir_entry *omrg_entries[4];

enum omrg_node {
	OMRG_ENABLE = 0,
	OMRG_CEILING_FREE,
	OMRG_STATUS,
	OMRG_RULES,
};

static void omrg_refresh_clusters_locked(void)
{
	cpumask_t seen;
	int cpu;

	cpumask_clear(&seen);
	omrg_nr_clusters = 0;
	for_each_online_cpu(cpu) {
		struct cpufreq_policy *pol;
		struct omrg_cluster_rule *r;

		if (cpumask_test_cpu(cpu, &seen) || omrg_nr_clusters >= MARBLE_MAX_CLUSTERS)
			continue;
		pol = cpufreq_cpu_get(cpu);
		if (!pol)
			continue;
		cpumask_or(&seen, &seen, pol->related_cpus);
		r = &omrg_rules[omrg_nr_clusters];
		r->first_cpu = cpumask_first(pol->related_cpus);
		r->min_khz = pol->min;
		r->max_khz = pol->max;
		r->cur_khz = pol->cur;
		if (!r->ratio_pct)
			r->ratio_pct = 100;
		r->valid = true;
		cpufreq_cpu_put(pol);
		omrg_nr_clusters++;
	}
}

int omrg_cpufreq_check_limit(int cpu, unsigned int *min_freq, unsigned int *max_freq)
{
	struct cpufreq_policy *pol;
	unsigned int therm_cap;
	unsigned long cap_orig, therm;

	if (cpu < 0 || cpu >= nr_cpu_ids || !min_freq || !max_freq)
		return -EINVAL;
	if (!READ_ONCE(omrg_enabled))
		return 0;
	pol = cpufreq_cpu_get(cpu);
	if (!pol)
		return -ENODEV;
	cap_orig = arch_scale_cpu_capacity(cpu);
	therm = arch_scale_thermal_pressure(cpu);
	if (cap_orig && therm < cap_orig)
		therm_cap = (unsigned int)div_u64((u64)pol->cpuinfo.max_freq *
						  (cap_orig - therm), cap_orig);
	else
		therm_cap = pol->cpuinfo.min_freq;
	/* Never bypass MI DCVS policy->max or thermal headroom. */
	therm_cap = min(therm_cap, pol->max);
	if (*max_freq > therm_cap)
		*max_freq = therm_cap;
	if (*min_freq > *max_freq)
		*min_freq = *max_freq;
	cpufreq_cpu_put(pol);

	mutex_lock(&omrg_lock);
	omrg_check_cnt++;
	mutex_unlock(&omrg_lock);
	return 0;
}
EXPORT_SYMBOL_GPL(omrg_cpufreq_check_limit);

void omrg_ceiling_free(bool enable)
{
	mutex_lock(&omrg_lock);
	omrg_ceiling_free_state = enable;
	mutex_unlock(&omrg_lock);
}
EXPORT_SYMBOL_GPL(omrg_ceiling_free);

static int omrg_show(struct seq_file *m, void *unused)
{
	enum omrg_node node = (unsigned long)m->private;
	unsigned int i;

	if (!fqm_privileged())
		return -EPERM;
	mutex_lock(&omrg_lock);
	omrg_refresh_clusters_locked();
	switch (node) {
	case OMRG_ENABLE:
		seq_printf(m, "%u\n", omrg_enabled);
		break;
	case OMRG_CEILING_FREE:
		seq_printf(m, "%u\n", omrg_ceiling_free_state);
		break;
	case OMRG_STATUS:
		seq_printf(m, "enabled=%u ceiling_free=%u clusters=%u checks=%llu\n",
			   omrg_enabled, omrg_ceiling_free_state,
			   omrg_nr_clusters, omrg_check_cnt);
		break;
	case OMRG_RULES:
		for (i = 0; i < omrg_nr_clusters; i++) {
			const struct omrg_cluster_rule *r = &omrg_rules[i];

			seq_printf(m, "cluster=%u first_cpu=%u cur=%u min=%u max=%u ratio_pct=%u\n",
				   i, r->first_cpu, r->cur_khz, r->min_khz,
				   r->max_khz, r->ratio_pct);
		}
		break;
	}
	mutex_unlock(&omrg_lock);
	return 0;
}

static int omrg_open(struct inode *inode, struct file *file)
{
	return single_open(file, omrg_show, pde_data(inode));
}

static ssize_t omrg_write(struct file *f, const char __user *buf, size_t n, loff_t *pos)
{
	enum omrg_node node = (unsigned long)pde_data(file_inode(f));
	char text[32];
	unsigned int val;

	if (!fqm_privileged() || node == OMRG_STATUS)
		return -EPERM;
	if (!n || n >= sizeof(text))
		return -EINVAL;
	if (copy_from_user(text, buf, n))
		return -EFAULT;
	if (memchr(text, 0, n))
		return -EINVAL;
	text[n] = '\0';

	if (node == OMRG_RULES) {
		unsigned int clus, ratio;

		if (sscanf(strim(text), "%u %u", &clus, &ratio) != 2 ||
		    clus >= MARBLE_MAX_CLUSTERS || ratio < 20 || ratio > 100)
			return -EINVAL;
		mutex_lock(&omrg_lock);
		omrg_rules[clus].ratio_pct = ratio;
		mutex_unlock(&omrg_lock);
		return n;
	}
	if (kstrtouint(strim(text), 10, &val) || val > 1)
		return -EINVAL;
	mutex_lock(&omrg_lock);
	if (node == OMRG_ENABLE)
		omrg_enabled = val;
	else
		omrg_ceiling_free_state = val;
	mutex_unlock(&omrg_lock);
	return n;
}

static const struct proc_ops omrg_ops = {
	.proc_open = omrg_open,
	.proc_read = seq_read,
	.proc_write = omrg_write,
	.proc_lseek = seq_lseek,
	.proc_release = single_release,
};

int freqqos_omrg_init(void)
{
	static const char * const names[4] = {
		[OMRG_ENABLE] = "enable",
		[OMRG_CEILING_FREE] = "ceiling_free",
		[OMRG_STATUS] = "status",
		[OMRG_RULES] = "rules",
	};
	unsigned long i;

	omrg_dir = proc_mkdir("oplus_omrg", NULL);
	if (!omrg_dir)
		return -ENOMEM;
	for (i = 0; i < ARRAY_SIZE(names); i++) {
		omrg_entries[i] = proc_create_data(names[i],
						   i == OMRG_STATUS ? 0440 : 0660,
						   omrg_dir, &omrg_ops, (void *)i);
		if (!omrg_entries[i]) {
			freqqos_omrg_exit();
			return -ENOMEM;
		}
		proc_set_user(omrg_entries[i], GLOBAL_ROOT_UID, KGIDT_INIT(1000));
	}
	mutex_lock(&omrg_lock);
	omrg_refresh_clusters_locked();
	mutex_unlock(&omrg_lock);
	return 0;
}

void freqqos_omrg_exit(void)
{
	int i;

	for (i = ARRAY_SIZE(omrg_entries) - 1; i >= 0; i--) {
		proc_remove(omrg_entries[i]);
		omrg_entries[i] = NULL;
	}
	proc_remove(omrg_dir);
	omrg_dir = NULL;
}
