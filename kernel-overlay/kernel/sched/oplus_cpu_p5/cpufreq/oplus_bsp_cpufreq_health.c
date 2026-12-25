// SPDX-License-Identifier: GPL-2.0-only
/*
 * Marble SM7475 (4+3+1: 0-3/4-6/7) cpufreq health telemetry.
 * Reads real cpufreq_policy limits and dev_pm_opp voltages dynamically.
 * Placed under /sys/kernel/oplus_cpufreq_health/cpuN to avoid colliding with
 * qcom-cpufreq-hw.c's /sys/devices/system/cpu/cpuN/cpufreq_health/cpu_voltage.
 */
#include <linux/cpu.h>
#include <linux/cpufreq.h>
#include <linux/export.h>
#include <linux/kobject.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/pm_opp.h>
#include <linux/slab.h>
#include <linux/spinlock.h>
#include <linux/sysfs.h>
#include <linux/tracepoint.h>
#include <linux/units.h>
#include <trace/events/power.h>
#include <trace/hooks/cpufreq.h>

#define OCH_MAX_CLUSTERS	3U
#define OCH_MAX_OPPS		48U

struct oplus_och_state {
	raw_spinlock_t stat_lock;
	bool valid;
	int first_cpu;
	cpumask_t cpus;
	unsigned int nr_opps;
	unsigned int floor_limit;
	unsigned int ceiling_limit;
	u64 floor_count;
	u64 ceiling_count;
	unsigned int freq_khz[OCH_MAX_OPPS];
	unsigned int voltage_mv[OCH_MAX_OPPS];
	u64 hit_count[OCH_MAX_OPPS];
	struct kobject kobj;
	bool kobj_added;
};

struct oplus_och_info_out {
	unsigned int freq_khz;
	unsigned int voltage_mv;
	u64 hit_count;
};

static DEFINE_MUTEX(och_lock);
static struct kobject *och_root_kobj;
static struct oplus_och_state *och_clusters[OCH_MAX_CLUSTERS];
static struct oplus_och_state *och_cpu_map[NR_CPUS];
static unsigned int och_nr_clusters;
static bool och_fs_hooked;
static bool och_lim_hooked;

static struct oplus_och_state *och_find_by_cpu(int cpu)
{
	if (cpu < 0 || cpu >= NR_CPUS)
		return NULL;
	return READ_ONCE(och_cpu_map[cpu]);
}

static void och_populate_opps(struct oplus_och_state *st, struct cpufreq_policy *pol)
{
	struct device *cpu_dev = get_cpu_device(st->first_cpu);
	const struct cpufreq_frequency_table *pos;
	unsigned int n = 0;

	if (!pol || !pol->freq_table)
		return;
	cpufreq_for_each_valid_entry(pos, pol->freq_table) {
		unsigned long mv = 0;

		if (n >= OCH_MAX_OPPS)
			break;
		if (cpu_dev) {
			struct dev_pm_opp *opp =
				dev_pm_opp_find_freq_exact(cpu_dev,
					(unsigned long)pos->frequency * HZ_PER_KHZ, true);
			if (!IS_ERR(opp)) {
				mv = dev_pm_opp_get_voltage(opp) / 1000;
				dev_pm_opp_put(opp);
			}
		}
		st->freq_khz[n] = pos->frequency;
		st->voltage_mv[n] = (unsigned int)mv;
		n++;
	}
	st->nr_opps = n;
	st->floor_limit = pol->min;
	st->ceiling_limit = pol->max;
}

int cpufreq_health_get_state(int cpu, unsigned int *floor_khz, unsigned int *ceiling_khz);
int cpufreq_health_get_newtask_state(int cpu);
int cpufreq_health_get_edtask_state(int cpu);
unsigned int freq_to_voltage(int cpu, unsigned int freq_khz);
int get_cpufreq_health_info(int cpu, unsigned int *cnt, void *buf, unsigned int max_cnt);

int cpufreq_health_get_state(int cpu, unsigned int *floor_khz, unsigned int *ceiling_khz)
{
	struct oplus_och_state *st;
	unsigned long flags;

	if (cpu < 0 || cpu >= nr_cpu_ids)
		return -EINVAL;
	st = och_find_by_cpu(cpu);
	if (!st)
		return -ENODEV;
	raw_spin_lock_irqsave(&st->stat_lock, flags);
	if (floor_khz)
		*floor_khz = st->floor_limit;
	if (ceiling_khz)
		*ceiling_khz = st->ceiling_limit;
	raw_spin_unlock_irqrestore(&st->stat_lock, flags);
	return 0;
}
EXPORT_SYMBOL_GPL(cpufreq_health_get_state);

int cpufreq_health_get_newtask_state(int cpu)
{
	return (cpu >= 0 && cpu < nr_cpu_ids && och_find_by_cpu(cpu)) ? 0 : -ENODEV;
}
EXPORT_SYMBOL_GPL(cpufreq_health_get_newtask_state);

int cpufreq_health_get_edtask_state(int cpu)
{
	return (cpu >= 0 && cpu < nr_cpu_ids && och_find_by_cpu(cpu)) ? 0 : -ENODEV;
}
EXPORT_SYMBOL_GPL(cpufreq_health_get_edtask_state);

unsigned int freq_to_voltage(int cpu, unsigned int freq_khz)
{
	struct oplus_och_state *st;
	unsigned long flags;
	unsigned int i, mv = 0;

	if (cpu < 0 || cpu >= nr_cpu_ids)
		return 0;
	st = och_find_by_cpu(cpu);
	if (!st)
		return 0;
	raw_spin_lock_irqsave(&st->stat_lock, flags);
	for (i = 0; i < st->nr_opps; i++) {
		if (st->freq_khz[i] == freq_khz) {
			mv = st->voltage_mv[i];
			break;
		}
	}
	raw_spin_unlock_irqrestore(&st->stat_lock, flags);
	return mv;
}
EXPORT_SYMBOL_GPL(freq_to_voltage);

int get_cpufreq_health_info(int cpu, unsigned int *cnt, void *buf, unsigned int max_cnt)
{
	struct oplus_och_state *st;
	struct oplus_och_info_out *out = buf;
	unsigned long flags;
	unsigned int i, n;

	if (!cnt || !out || !max_cnt)
		return -EINVAL;
	st = och_find_by_cpu(cpu);
	if (!st) {
		*cnt = 0;
		return -ENODEV;
	}
	raw_spin_lock_irqsave(&st->stat_lock, flags);
	n = min(st->nr_opps, max_cnt);
	for (i = 0; i < n; i++) {
		out[i].freq_khz = st->freq_khz[i];
		out[i].voltage_mv = st->voltage_mv[i];
		out[i].hit_count = st->hit_count[i];
	}
	*cnt = n;
	raw_spin_unlock_irqrestore(&st->stat_lock, flags);
	return 0;
}
EXPORT_SYMBOL_GPL(get_cpufreq_health_info);

static ssize_t floor_limit_show(struct kobject *kobj, struct kobj_attribute *attr, char *buf)
{
	struct oplus_och_state *st = container_of(kobj, struct oplus_och_state, kobj);

	return sysfs_emit(buf, "%u\n", READ_ONCE(st->floor_limit));
}

static ssize_t ceiling_limit_show(struct kobject *kobj, struct kobj_attribute *attr, char *buf)
{
	struct oplus_och_state *st = container_of(kobj, struct oplus_och_state, kobj);

	return sysfs_emit(buf, "%u\n", READ_ONCE(st->ceiling_limit));
}

static ssize_t floor_count_show(struct kobject *kobj, struct kobj_attribute *attr, char *buf)
{
	struct oplus_och_state *st = container_of(kobj, struct oplus_och_state, kobj);

	return sysfs_emit(buf, "%llu\n", READ_ONCE(st->floor_count));
}

static ssize_t ceiling_count_show(struct kobject *kobj, struct kobj_attribute *attr, char *buf)
{
	struct oplus_och_state *st = container_of(kobj, struct oplus_och_state, kobj);

	return sysfs_emit(buf, "%llu\n", READ_ONCE(st->ceiling_count));
}

static ssize_t cpu_voltage_show(struct kobject *kobj, struct kobj_attribute *attr, char *buf)
{
	struct oplus_och_state *st = container_of(kobj, struct oplus_och_state, kobj);
	int len = 0;
	unsigned int i = st->nr_opps;

	while (i)
		len += sysfs_emit_at(buf, len, "%u,", st->voltage_mv[--i]);
	return len;
}

static ssize_t cpu_health_info_show(struct kobject *kobj, struct kobj_attribute *attr, char *buf)
{
	struct oplus_och_state *st = container_of(kobj, struct oplus_och_state, kobj);
	u64 hits[OCH_MAX_OPPS];
	unsigned long flags;
	unsigned int i, n;
	int len = 0;

	raw_spin_lock_irqsave(&st->stat_lock, flags);
	n = min(st->nr_opps, OCH_MAX_OPPS);
	for (i = 0; i < n; i++)
		hits[i] = st->hit_count[i];
	raw_spin_unlock_irqrestore(&st->stat_lock, flags);

	for (i = 0; i < n; i++)
		len += sysfs_emit_at(buf, len, "%u %u %llu\n",
				     st->freq_khz[i], st->voltage_mv[i], hits[i]);
	return len;
}

static struct kobj_attribute och_attr_floor = __ATTR_RO(floor_limit);
static struct kobj_attribute och_attr_ceil = __ATTR_RO(ceiling_limit);
static struct kobj_attribute och_attr_fcnt = __ATTR_RO(floor_count);
static struct kobj_attribute och_attr_ccnt = __ATTR_RO(ceiling_count);
static struct kobj_attribute och_attr_volt = __ATTR_RO(cpu_voltage);
static struct kobj_attribute och_attr_info = __ATTR_RO(cpu_health_info);

static struct attribute *och_attrs[] = {
	&och_attr_floor.attr,
	&och_attr_ceil.attr,
	&och_attr_fcnt.attr,
	&och_attr_ccnt.attr,
	&och_attr_volt.attr,
	&och_attr_info.attr,
	NULL,
};
ATTRIBUTE_GROUPS(och);

static void och_kobj_release(struct kobject *kobj)
{
	struct oplus_och_state *st = container_of(kobj, struct oplus_och_state, kobj);

	kfree(st);
}

static const struct kobj_type och_ktype = {
	.sysfs_ops = &kobj_sysfs_ops,
	.release = och_kobj_release,
	.default_groups = och_groups,
};

static void och_update_limits_locked(struct oplus_och_state *st,
				     const struct cpufreq_policy *pol)
{
	if (pol->min != st->floor_limit) {
		st->floor_limit = pol->min;
		st->floor_count++;
	}
	if (pol->max != st->ceiling_limit) {
		st->ceiling_limit = pol->max;
		st->ceiling_count++;
	}
}

static void och_fast_switch_cb(void *unused, struct cpufreq_policy *pol,
			       unsigned int *target_freq,
			       unsigned int old_target_freq)
{
	struct oplus_och_state *st;
	unsigned long flags;
	unsigned int freq, idx, i;

	if (!pol || !target_freq)
		return;
	st = och_find_by_cpu(pol->cpu);
	if (!st)
		return;
	freq = *target_freq;
	raw_spin_lock_irqsave(&st->stat_lock, flags);
	och_update_limits_locked(st, pol);
	idx = READ_ONCE(pol->cached_resolved_idx);
	if (idx < st->nr_opps && st->freq_khz[idx] == freq) {
		st->hit_count[idx]++;
	} else {
		for (i = 0; i < st->nr_opps; i++) {
			if (st->freq_khz[i] == freq) {
				st->hit_count[i]++;
				break;
			}
		}
	}
	raw_spin_unlock_irqrestore(&st->stat_lock, flags);
}

static void och_freq_limits_cb(void *unused, struct cpufreq_policy *pol)
{
	struct oplus_och_state *st;
	unsigned long flags;

	if (!pol)
		return;
	st = och_find_by_cpu(pol->cpu);
	if (!st)
		return;
	raw_spin_lock_irqsave(&st->stat_lock, flags);
	och_update_limits_locked(st, pol);
	raw_spin_unlock_irqrestore(&st->stat_lock, flags);
}

static void och_cleanup(void)
{
	struct oplus_och_state *dead[OCH_MAX_CLUSTERS];
	unsigned int i;

	if (och_lim_hooked) {
		unregister_trace_cpu_frequency_limits(och_freq_limits_cb, NULL);
		och_lim_hooked = false;
	}
	if (och_fs_hooked) {
		unregister_trace_android_vh_cpufreq_fast_switch(och_fast_switch_cb, NULL);
		och_fs_hooked = false;
	}
	tracepoint_synchronize_unregister();
	mutex_lock(&och_lock);
	for (i = 0; i < NR_CPUS; i++)
		WRITE_ONCE(och_cpu_map[i], NULL);
	for (i = 0; i < OCH_MAX_CLUSTERS; i++) {
		dead[i] = och_clusters[i];
		och_clusters[i] = NULL;
	}
	och_nr_clusters = 0;
	mutex_unlock(&och_lock);

	for (i = 0; i < OCH_MAX_CLUSTERS; i++) {
		if (!dead[i])
			continue;
		if (dead[i]->kobj_added)
			kobject_put(&dead[i]->kobj);
		else
			kfree(dead[i]);
	}
	if (och_root_kobj) {
		kobject_put(och_root_kobj);
		och_root_kobj = NULL;
	}
}

static void __exit och_exit(void)
{
	och_cleanup();
}

static int __init och_init(void)
{
	cpumask_t seen;
	int cpu, ret;

	och_root_kobj = kobject_create_and_add("oplus_cpufreq_health", kernel_kobj);
	if (!och_root_kobj)
		return -ENOMEM;

	cpumask_clear(&seen);
	mutex_lock(&och_lock);
	for_each_online_cpu(cpu) {
		struct cpufreq_policy *pol;
		struct oplus_och_state *st;

		if (cpumask_test_cpu(cpu, &seen) || och_nr_clusters >= OCH_MAX_CLUSTERS)
			continue;
		pol = cpufreq_cpu_get(cpu);
		if (!pol)
			continue;
		st = kzalloc(sizeof(*st), GFP_KERNEL);
		if (!st) {
			cpufreq_cpu_put(pol);
			mutex_unlock(&och_lock);
			och_cleanup();
			return -ENOMEM;
		}
		raw_spin_lock_init(&st->stat_lock);
		st->valid = true;
		st->first_cpu = (int)cpumask_first(pol->related_cpus);
		cpumask_copy(&st->cpus, pol->related_cpus);
		cpumask_or(&seen, &seen, pol->related_cpus);
		och_populate_opps(st, pol);
		cpufreq_cpu_put(pol);

		ret = kobject_init_and_add(&st->kobj, &och_ktype, och_root_kobj,
					   "cpu%d", st->first_cpu);
		if (ret) {
			kobject_put(&st->kobj);
			mutex_unlock(&och_lock);
			och_cleanup();
			return ret;
		}
		st->kobj_added = true;
		och_clusters[och_nr_clusters++] = st;
		{
			int rcpu;

			for_each_cpu(rcpu, &st->cpus) {
				if (rcpu >= 0 && rcpu < NR_CPUS)
					WRITE_ONCE(och_cpu_map[rcpu], st);
			}
		}
	}
	mutex_unlock(&och_lock);

	ret = register_trace_android_vh_cpufreq_fast_switch(och_fast_switch_cb, NULL);
	if (ret) {
		och_cleanup();
		return ret;
	}
	och_fs_hooked = true;
	ret = register_trace_cpu_frequency_limits(och_freq_limits_cb, NULL);
	if (ret) {
		och_cleanup();
		return ret;
	}
	och_lim_hooked = true;
	return 0;
}

module_init(och_init);
module_exit(och_exit);
MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("Marble SM7475 4+3+1 cpufreq health limit and voltage telemetry");
