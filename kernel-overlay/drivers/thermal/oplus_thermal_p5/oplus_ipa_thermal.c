// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2022-2023 Oplus. All rights reserved.
 *
 * Marble (SM7475) Linux 6.6 port:
 * - Non-destructive thermal power telemetry and opt-in PID budget estimator.
 * - Never binds cooling devices, never calls thermal_cdev_update(), never
 *   modifies governors, cpufreq policies, or mi_thermal_interface behavior.
 * - Default disabled (enabled=0, sustainable_power=9999, polling delays 0).
 * - Exposes donor sysfs attributes plus opt-in enable and power_telemetry on
 *   its own platform device (creates one automatically if no DT match).
 * - Computes cluster power from the real Linux 6.6 Energy Model (em_cpu_get +
 *   RCU em_table) and live cpufreq frequencies; zero hardcoded SM8850 tables.
 */

#define pr_fmt(fmt) "%s:%s " fmt, KBUILD_MODNAME, __func__

#include <linux/atomic.h>
#include <linux/cpufreq.h>
#include <linux/cpumask.h>
#include <linux/device.h>
#include <linux/energy_model.h>
#include <linux/err.h>
#include <linux/init.h>
#include <linux/jiffies.h>
#include <linux/kernel.h>
#include <linux/limits.h>
#include <linux/list.h>
#include <linux/math64.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/rcupdate.h>
#include <linux/string.h>
#include <linux/suspend.h>
#include <linux/sysfs.h>
#include <linux/thermal.h>
#include <linux/types.h>
#include <linux/workqueue.h>

#include "oplus_ipa_thermal.h"

#define FRAC_BITS		10
#define int_to_frac(x)		((s64)(x) * (1LL << FRAC_BITS))
#define frac_to_int(x)		((s64)(x) >> FRAC_BITS)

static inline s64 mul_frac(s64 x, s64 y)
{
	s64 prod;

	if (check_mul_overflow(x, y, &prod))
		prod = ((x < 0) ^ (y < 0)) ? S64_MIN : S64_MAX;
	return prod >> FRAC_BITS;
}

static inline s64 div_frac(s64 x, s32 y)
{
	u64 ux;

	if (y == 0)
		return 0;
	if (x > (S64_MAX >> FRAC_BITS))
		x = S64_MAX >> FRAC_BITS;
	else if (x < (S64_MIN >> FRAC_BITS))
		x = S64_MIN >> FRAC_BITS;
	ux = (u64)x << FRAC_BITS;
	return div_s64((s64)ux, y);
}

static const char *const shell_zone_candidates[] = {
	"shell_front",
	"shell_frame",
	"shell_back",
};

static const char *const fallback_zone_candidates[] = {
	"quiet-therm",
	"quiet_therm",
	"skin-msm-therm",
	"skin-therm",
	"skin_therm",
	"chg-skin-therm",
	"xo-therm",
	"xo_therm",
	"battery",
	"batt-therm",
	"batt_therm",
	"sys-therm-0",
	"sys-therm-1",
	"sys_therm1",
	"sys_therm2",
	"pa-therm-0",
	"pa_therm0",
	"board-therm",
};

static DEFINE_MUTEX(thermal_list_lock);
static LIST_HEAD(thermal_instance_list);
static atomic_t oplus_thermal_in_suspend = ATOMIC_INIT(0);
static atomic_t oplus_thermal_dt_probed = ATOMIC_INIT(0);
static struct platform_device *oplus_fallback_pdev;

static int oplus_ipa_read_temp(const char **out_source)
{
	int max_temp = INT_MIN;
	bool found_shell = false;
	size_t i;

	for (i = 0; i < ARRAY_SIZE(shell_zone_candidates); i++) {
		int temp = 0;

		if (thermal_zone_get_temp_by_name(shell_zone_candidates[i], &temp))
			continue;

		if (temp < IPA_TEMP_MIN_MC || temp > IPA_TEMP_MAX_MC)
			continue;

		if (temp > max_temp)
			max_temp = temp;
		found_shell = true;
	}

	if (found_shell) {
		*out_source = "shell_max";
		return max_temp;
	}

	for (i = 0; i < ARRAY_SIZE(fallback_zone_candidates); i++) {
		int temp = 0;

		if (thermal_zone_get_temp_by_name(fallback_zone_candidates[i], &temp))
			continue;

		if (temp < IPA_TEMP_MIN_MC || temp > IPA_TEMP_MAX_MC)
			continue;

		*out_source = fallback_zone_candidates[i];
		return temp;
	}

	*out_source = "unavailable";
	return IPA_DEFAULT_TEMP_MC;
}

static u32 em_power_to_mw(const struct em_perf_domain *pd, unsigned long power)
{
	u64 mw;

	if (pd->flags & EM_PERF_DOMAIN_MICROWATTS)
		mw = DIV_ROUND_CLOSEST_ULL((u64)power, 1000ULL);
	else
		mw = (u64)power;

	return (u32)min_t(u64, mw, U32_MAX);
}

static u32 em_lookup_power_mw(struct em_perf_domain *pd, u32 freq_khz,
			      bool upper_bound, bool *microwatts)
{
	struct em_perf_table *table;
	u32 power_mw = 0;
	int i, idx = 0;

	if (!pd || pd->nr_perf_states <= 0)
		return 0;

	*microwatts = !!(pd->flags & EM_PERF_DOMAIN_MICROWATTS);

	rcu_read_lock();
	table = rcu_dereference(pd->em_table);
	if (table) {
		if (upper_bound) {
			/* Highest state with frequency <= freq_khz. */
			idx = 0;
			for (i = 0; i < pd->nr_perf_states; i++) {
				if (table->state[i].frequency <= freq_khz)
					idx = i;
				else
					break;
			}
		} else {
			/* Lowest state with frequency >= freq_khz. */
			idx = pd->nr_perf_states - 1;
			for (i = 0; i < pd->nr_perf_states; i++) {
				if (table->state[i].frequency >= freq_khz) {
					idx = i;
					break;
				}
			}
		}
		power_mw = em_power_to_mw(pd, table->state[idx].power);
	}
	rcu_read_unlock();

	return power_mw;
}

static u32 scale_cluster_mw(u32 per_cpu_mw, u32 ncpus)
{
	return (u32)min_t(u64, (u64)per_cpu_mw * ncpus, U32_MAX);
}

static void oplus_ipa_sample_clusters_locked(struct oplus_thermal_data *data)
{
	struct oplus_ipa_param *params = &data->ipa_param;
	struct oplus_ipa_telemetry *telem = &data->telem;
	cpumask_t visited;
	int cpu;
	u32 idx = 0;

	cpumask_clear(&visited);
	memset(telem->clusters, 0, sizeof(telem->clusters));
	telem->total_req_power = 0;
	telem->total_max_power = 0;

	for_each_possible_cpu(cpu) {
		struct oplus_ipa_cluster_stat *cs;
		struct cpufreq_policy *policy;
		struct em_perf_domain *pd;
		cpumask_t span;
		u32 cur_freq, max_freq, eff_max_freq;
		u32 per_cpu_req, per_cpu_max;
		u32 ncpus;
		int first_cpu;
		bool em_uw = false;

		if (cpumask_test_cpu(cpu, &visited))
			continue;

		if (idx >= CLUSTER_NUM)
			break;

		policy = cpufreq_cpu_get(cpu);
		if (!policy) {
			cpumask_set_cpu(cpu, &visited);
			continue;
		}

		cpumask_copy(&span, policy->related_cpus);
		first_cpu = policy->cpu;
		max_freq = policy->max;
		cur_freq = cpufreq_quick_get(first_cpu);
		if (!cur_freq)
			cur_freq = policy->cur;
		cpufreq_cpu_put(policy);

		cpumask_or(&visited, &visited, &span);
		ncpus = cpumask_weight(&span);
		if (!ncpus)
			continue;

		if (!max_freq)
			max_freq = cpufreq_quick_get_max(first_cpu);

		cs = &telem->clusters[idx];
		cs->first_cpu = first_cpu;
		cs->ncpus = ncpus;
		cs->cur_freq_khz = cur_freq;
		cs->max_freq_khz = max_freq;

		eff_max_freq = max_freq;
		if (params->use_thermalcontrol_limit &&
		    params->clt_state_limit[idx] > 0 &&
		    params->sustainable_power < CPU_POWER_MAX &&
		    params->clt_state_limit[idx] < eff_max_freq) {
			eff_max_freq = params->clt_state_limit[idx];
		}

		pd = em_cpu_get(first_cpu);
		if (pd && pd->nr_perf_states > 0) {
			per_cpu_req = em_lookup_power_mw(pd, cur_freq,
							 false, &em_uw);
			per_cpu_max = em_lookup_power_mw(pd, eff_max_freq,
							 true, &em_uw);
			cs->em_valid = true;
			cs->em_microwatts = em_uw;
			cs->req_power_mw = scale_cluster_mw(per_cpu_req, ncpus);
			cs->max_power_mw = scale_cluster_mw(per_cpu_max, ncpus);
		}

		telem->total_req_power += cs->req_power_mw;
		telem->total_max_power += cs->max_power_mw;
		idx++;
	}

	telem->num_clusters = idx;
}

static void divvy_up_power(const u32 *req_power, const u32 *max_power,
			   u32 num_actors, u32 total_req_power,
			   u32 power_range, u32 *granted_power,
			   u32 *extra_actor_power)
{
	u32 extra_power = 0;
	u32 capped_extra_power = 0;
	u32 i;

	if (!num_actors)
		return;

	if (!total_req_power)
		total_req_power = 1;

	for (i = 0; i < num_actors; i++) {
		u64 req_range = (u64)req_power[i] * power_range;

		granted_power[i] = DIV_ROUND_CLOSEST_ULL(req_range,
							 total_req_power);
		if (granted_power[i] > max_power[i]) {
			extra_power += granted_power[i] - max_power[i];
			granted_power[i] = max_power[i];
		}

		extra_actor_power[i] = max_power[i] - granted_power[i];
		capped_extra_power += extra_actor_power[i];
	}

	if (!extra_power || !capped_extra_power)
		return;

	extra_power = min(extra_power, capped_extra_power);
	for (i = 0; i < num_actors; i++) {
		u64 extra_range = (u64)extra_actor_power[i] * extra_power;

		granted_power[i] += DIV_ROUND_CLOSEST_ULL(extra_range,
							  capped_extra_power);
	}
}

static u32 pid_controller(struct oplus_thermal_data *data,
			  u32 max_allocatable_power)
{
	struct oplus_ipa_param *params = &data->ipa_param;
	s64 p, i_term, d, power_range, max_power_frac, i_limit;
	s64 err;
	s32 period_ms;

	max_power_frac = int_to_frac(max_allocatable_power);
	i_limit = params->i_max > 0 ?
		  min(int_to_frac(params->i_max), max_power_frac) :
		  max_power_frac;

	err = int_to_frac(params->control_temp - data->telem.temp_mc);
	p = mul_frac(err < 0 ? params->k_po : params->k_pu, err);

	i_term = mul_frac(params->k_i, params->err_integral);
	if (err < int_to_frac(params->integral_cutoff)) {
		s64 i_next = i_term + mul_frac(params->k_i, err);

		if (i_limit >= 0 &&
		    (i_next < 0 ? -(u64)i_next : (u64)i_next) <= (u64)i_limit) {
			i_term = i_next;
			params->err_integral += err;
		}
	}

	period_ms = params->polling_delay_on ?
		    (s32)params->polling_delay_on : 100;
	d = mul_frac(params->k_d, err - params->prev_err);
	d = div_frac(d, max_t(s32, period_ms, 1));
	params->prev_err = (s32)clamp_t(s64, err, INT_MIN, INT_MAX);

	power_range = (s64)params->sustainable_power +
		      frac_to_int(p + i_term + d);
	power_range = clamp_t(s64, power_range, 0, max_allocatable_power);

	return (u32)power_range;
}

static void reset_ipa_params_locked(struct oplus_thermal_data *data)
{
	data->ipa_param.err_integral = 0;
	data->ipa_param.prev_err = 0;
	data->ipa_param.switched_on = false;
}

static void oplus_ipa_compute_locked(struct oplus_thermal_data *data)
{
	struct oplus_ipa_param *params = &data->ipa_param;
	struct oplus_ipa_telemetry *telem = &data->telem;
	u32 req_power[CLUSTER_NUM] = { 0 };
	u32 max_power[CLUSTER_NUM] = { 0 };
	u32 granted_power[CLUSTER_NUM] = { 0 };
	u32 extra_power[CLUSTER_NUM] = { 0 };
	u32 total_granted = 0;
	u32 power_range;
	u32 i;

	telem->temp_mc = oplus_ipa_read_temp(&telem->temp_source);
	oplus_ipa_sample_clusters_locked(data);

	/*
	 * Pure telemetry computation: never calls thermal_cdev_update(),
	 * power2state(), or cpufreq/FreqQoS setters.
	 */
	if (!data->enabled ||
	    params->sustainable_power >= CPU_POWER_MAX ||
	    telem->temp_mc < params->switch_on_temp ||
	    telem->num_clusters == 0) {
		reset_ipa_params_locked(data);
		telem->pid_power_range = telem->total_max_power;
		for (i = 0; i < telem->num_clusters; i++) {
			telem->clusters[i].granted_power_mw =
				telem->clusters[i].max_power_mw;
			total_granted += telem->clusters[i].granted_power_mw;
		}
		telem->total_granted_power = total_granted;
		return;
	}

	params->switched_on = true;
	for (i = 0; i < telem->num_clusters; i++) {
		req_power[i] = telem->clusters[i].req_power_mw;
		max_power[i] = telem->clusters[i].max_power_mw;
	}

	power_range = pid_controller(data, telem->total_max_power);
	telem->pid_power_range = power_range;

	divvy_up_power(req_power, max_power, telem->num_clusters,
		       telem->total_req_power, power_range,
		       granted_power, extra_power);

	for (i = 0; i < telem->num_clusters; i++) {
		if (i < CDEV_GRANT_NUM &&
		    params->cdev_min_power[i] > granted_power[i])
			granted_power[i] = params->cdev_min_power[i];

		telem->clusters[i].granted_power_mw = granted_power[i];
		total_granted += granted_power[i];
	}
	telem->total_granted_power = total_granted;

	if (params->use_power_budget) {
		s64 gap = (s64)telem->total_req_power - (s64)power_range;
		s64 next_budget = (s64)params->power_budget - gap;

		params->power_budget = (int)clamp_t(s64, next_budget,
						    MIN_POWER_BUDGET,
						    MAX_POWER_BUDGET);
	}
}

static void start_ipa_polling_locked(struct oplus_thermal_data *data, u32 delay)
{
	if (data->exiting || !data->enabled ||
	    atomic_read(&oplus_thermal_in_suspend))
		return;

	if (!delay)
		return;

	mod_delayed_work(system_power_efficient_wq, &data->ipa_work,
			 msecs_to_jiffies(delay));
}

static void oplus_ipa_polling_work(struct work_struct *work)
{
	struct oplus_thermal_data *data =
		container_of(work, struct oplus_thermal_data, ipa_work.work);
	u32 delay;

	mutex_lock(&data->lock);
	if (data->exiting || !data->enabled ||
	    atomic_read(&oplus_thermal_in_suspend)) {
		mutex_unlock(&data->lock);
		return;
	}

	oplus_ipa_compute_locked(data);
	delay = data->ipa_param.switched_on ?
		data->ipa_param.polling_delay_on :
		data->ipa_param.polling_delay_off;
	start_ipa_polling_locked(data, delay);
	mutex_unlock(&data->lock);
}

static int oplus_thermal_pm_notify(struct notifier_block *nb,
				   unsigned long mode, void *_unused)
{
	struct oplus_thermal_data *data;

	switch (mode) {
	case PM_HIBERNATION_PREPARE:
	case PM_RESTORE_PREPARE:
	case PM_SUSPEND_PREPARE:
		atomic_set(&oplus_thermal_in_suspend, 1);
		mutex_lock(&thermal_list_lock);
		list_for_each_entry(data, &thermal_instance_list, node)
			cancel_delayed_work_sync(&data->ipa_work);
		mutex_unlock(&thermal_list_lock);
		break;
	case PM_POST_HIBERNATION:
	case PM_POST_RESTORE:
	case PM_POST_SUSPEND:
		atomic_set(&oplus_thermal_in_suspend, 0);
		mutex_lock(&thermal_list_lock);
		list_for_each_entry(data, &thermal_instance_list, node) {
			u32 delay;

			mutex_lock(&data->lock);
			delay = data->ipa_param.switched_on ?
				data->ipa_param.polling_delay_on :
				data->ipa_param.polling_delay_off;
			start_ipa_polling_locked(data, delay);
			mutex_unlock(&data->lock);
		}
		mutex_unlock(&thermal_list_lock);
		break;
	default:
		break;
	}

	return NOTIFY_OK;
}

static struct notifier_block oplus_thermal_pm_nb = {
	.notifier_call = oplus_thermal_pm_notify,
};

static int parse_u32_array_buf(const char *buf, size_t count,
			       u32 *out, size_t max_elems, u32 max_val)
{
	char tmp[128];
	char *p, *tok;
	size_t n = 0;

	if (!count || count >= sizeof(tmp))
		return -EINVAL;

	memcpy(tmp, buf, count);
	tmp[count] = '\0';
	p = strim(tmp);
	if (*p == '\0')
		return -EINVAL;

	memset(out, 0, max_elems * sizeof(*out));

	while (p && *p != '\0') {
		u32 val = 0;

		if (n >= max_elems)
			return -EINVAL;

		tok = strsep(&p, " \t");
		if (!tok || *tok == '\0') {
			if (p)
				p = skip_spaces(p);
			continue;
		}

		if (kstrtouint(tok, 10, &val))
			return -EINVAL;

		if (val > max_val)
			return -ERANGE;

		out[n++] = val;
		if (p)
			p = skip_spaces(p);
	}

	return n ? (int)n : -EINVAL;
}

static u32 clamp_poll_delay(u32 val)
{
	if (!val)
		return 0;
	return clamp_t(u32, val, IPA_POLL_MIN_MS, IPA_POLL_MAX_MS);
}

static ssize_t sustainable_power_show(struct device *dev,
				      struct device_attribute *attr, char *buf)
{
	struct oplus_thermal_data *data = dev_get_drvdata(dev);
	u32 val;

	mutex_lock(&data->lock);
	val = data->ipa_param.sustainable_power;
	mutex_unlock(&data->lock);

	return sysfs_emit(buf, "%u\n", val);
}

static ssize_t sustainable_power_store(struct device *dev,
				       struct device_attribute *attr,
				       const char *buf, size_t count)
{
	struct oplus_thermal_data *data = dev_get_drvdata(dev);
	u32 val;

	if (kstrtouint(buf, 10, &val))
		return -EINVAL;

	mutex_lock(&data->lock);
	data->ipa_param.sustainable_power = val;
	if (val >= CPU_POWER_MAX)
		reset_ipa_params_locked(data);
	if (data->enabled && data->ipa_param.polling_delay_on)
		start_ipa_polling_locked(data,
					 data->ipa_param.polling_delay_on);
	mutex_unlock(&data->lock);

	return count;
}
static DEVICE_ATTR_RW(sustainable_power);

static ssize_t polling_delay_on_show(struct device *dev,
				     struct device_attribute *attr, char *buf)
{
	struct oplus_thermal_data *data = dev_get_drvdata(dev);
	u32 val;

	mutex_lock(&data->lock);
	val = data->ipa_param.polling_delay_on;
	mutex_unlock(&data->lock);

	return sysfs_emit(buf, "%u\n", val);
}

static ssize_t polling_delay_on_store(struct device *dev,
				      struct device_attribute *attr,
				      const char *buf, size_t count)
{
	struct oplus_thermal_data *data = dev_get_drvdata(dev);
	u32 val;

	if (kstrtouint(buf, 10, &val))
		return -EINVAL;

	if (val > IPA_POLL_MAX_MS)
		return -ERANGE;

	mutex_lock(&data->lock);
	data->ipa_param.polling_delay_on = clamp_poll_delay(val);
	if (data->enabled && data->ipa_param.polling_delay_on)
		start_ipa_polling_locked(data,
					 data->ipa_param.polling_delay_on);
	mutex_unlock(&data->lock);

	return count;
}
static DEVICE_ATTR_RW(polling_delay_on);

static ssize_t polling_delay_off_show(struct device *dev,
				      struct device_attribute *attr, char *buf)
{
	struct oplus_thermal_data *data = dev_get_drvdata(dev);
	u32 val;

	mutex_lock(&data->lock);
	val = data->ipa_param.polling_delay_off;
	mutex_unlock(&data->lock);

	return sysfs_emit(buf, "%u\n", val);
}

static ssize_t polling_delay_off_store(struct device *dev,
				       struct device_attribute *attr,
				       const char *buf, size_t count)
{
	struct oplus_thermal_data *data = dev_get_drvdata(dev);
	u32 val;

	if (kstrtouint(buf, 10, &val))
		return -EINVAL;

	if (val > IPA_POLL_MAX_MS)
		return -ERANGE;

	mutex_lock(&data->lock);
	data->ipa_param.polling_delay_off = clamp_poll_delay(val);
	if (data->enabled && !data->ipa_param.switched_on &&
	    data->ipa_param.polling_delay_off)
		start_ipa_polling_locked(data,
					 data->ipa_param.polling_delay_off);
	mutex_unlock(&data->lock);

	return count;
}
static DEVICE_ATTR_RW(polling_delay_off);

static ssize_t cdev_min_power_show(struct device *dev,
				   struct device_attribute *attr, char *buf)
{
	struct oplus_thermal_data *data = dev_get_drvdata(dev);
	int len = 0;
	int i;

	mutex_lock(&data->lock);
	for (i = 0; i < CDEV_GRANT_NUM; i++) {
		len += sysfs_emit_at(buf, len, "%u%s",
				     data->ipa_param.cdev_min_power[i],
				     i == CDEV_GRANT_NUM - 1 ? "\n" : " ");
	}
	mutex_unlock(&data->lock);

	return len;
}

static ssize_t cdev_min_power_store(struct device *dev,
				    struct device_attribute *attr,
				    const char *buf, size_t count)
{
	struct oplus_thermal_data *data = dev_get_drvdata(dev);
	u32 values[CDEV_GRANT_NUM];
	int ret;

	ret = parse_u32_array_buf(buf, count, values, CDEV_GRANT_NUM,
				  IPA_MAX_MIN_POWER_MW);
	if (ret < 0)
		return ret;

	mutex_lock(&data->lock);
	memcpy(data->ipa_param.cdev_min_power, values, sizeof(values));
	mutex_unlock(&data->lock);

	return count;
}
static DEVICE_ATTR_RW(cdev_min_power);

static ssize_t clt_state_limit_show(struct device *dev,
				    struct device_attribute *attr, char *buf)
{
	struct oplus_thermal_data *data = dev_get_drvdata(dev);
	int len = 0;
	int i;

	mutex_lock(&data->lock);
	for (i = 0; i < CLUSTER_NUM; i++) {
		len += sysfs_emit_at(buf, len, "%u%s",
				     data->ipa_param.clt_state_limit[i],
				     i == CLUSTER_NUM - 1 ? "\n" : " ");
	}
	mutex_unlock(&data->lock);

	return len;
}

static ssize_t clt_state_limit_store(struct device *dev,
				     struct device_attribute *attr,
				     const char *buf, size_t count)
{
	struct oplus_thermal_data *data = dev_get_drvdata(dev);
	u32 values[CLUSTER_NUM];
	int ret;

	ret = parse_u32_array_buf(buf, count, values, CLUSTER_NUM,
				  IPA_MAX_LIMIT_KHZ);
	if (ret < 0)
		return ret;

	mutex_lock(&data->lock);
	memcpy(data->ipa_param.clt_state_limit, values, sizeof(values));
	mutex_unlock(&data->lock);

	return count;
}
static DEVICE_ATTR_RW(clt_state_limit);

#define CREATE_S32_PARAM_ATTR(name)					\
	static ssize_t name##_show(struct device *dev,			\
				   struct device_attribute *attr,	\
				   char *buf)				\
	{								\
		struct oplus_thermal_data *data = dev_get_drvdata(dev);	\
		s32 val;						\
									\
		mutex_lock(&data->lock);				\
		val = data->ipa_param.name;				\
		mutex_unlock(&data->lock);				\
									\
		return sysfs_emit(buf, "%d\n", val);			\
	}								\
	static ssize_t name##_store(struct device *dev,			\
				    struct device_attribute *attr,	\
				    const char *buf, size_t count)	\
	{								\
		struct oplus_thermal_data *data = dev_get_drvdata(dev);	\
		int val;						\
									\
		if (kstrtoint(buf, 10, &val))				\
			return -EINVAL;					\
									\
		mutex_lock(&data->lock);				\
		data->ipa_param.name = val;				\
		mutex_unlock(&data->lock);				\
									\
		return count;						\
	}								\
	static DEVICE_ATTR_RW(name)

#define CREATE_BOOL_PARAM_ATTR(attr_name, field)			\
	static ssize_t attr_name##_show(struct device *dev,		\
					struct device_attribute *attr,	\
					char *buf)			\
	{								\
		struct oplus_thermal_data *data = dev_get_drvdata(dev);	\
		bool val;						\
									\
		mutex_lock(&data->lock);				\
		val = data->field;					\
		mutex_unlock(&data->lock);				\
									\
		return sysfs_emit(buf, "%d\n", val ? 1 : 0);		\
	}								\
	static ssize_t attr_name##_store(struct device *dev,		\
					 struct device_attribute *attr,	\
					 const char *buf, size_t count)	\
	{								\
		struct oplus_thermal_data *data = dev_get_drvdata(dev);	\
		bool val;						\
									\
		if (kstrtobool(buf, &val))				\
			return -EINVAL;					\
									\
		mutex_lock(&data->lock);				\
		data->field = val;					\
		mutex_unlock(&data->lock);				\
									\
		return count;						\
	}								\
	static DEVICE_ATTR_RW(attr_name)

CREATE_S32_PARAM_ATTR(k_po);
CREATE_S32_PARAM_ATTR(k_pu);
CREATE_S32_PARAM_ATTR(k_i);
CREATE_S32_PARAM_ATTR(k_d);
CREATE_S32_PARAM_ATTR(i_max);
CREATE_S32_PARAM_ATTR(integral_cutoff);
CREATE_BOOL_PARAM_ATTR(use_power_budget, ipa_param.use_power_budget);
CREATE_BOOL_PARAM_ATTR(use_thermalcontrol_limit,
		       ipa_param.use_thermalcontrol_limit);

static ssize_t enable_show(struct device *dev, struct device_attribute *attr,
			   char *buf)
{
	struct oplus_thermal_data *data = dev_get_drvdata(dev);
	bool val;

	mutex_lock(&data->lock);
	val = data->enabled;
	mutex_unlock(&data->lock);

	return sysfs_emit(buf, "%d\n", val ? 1 : 0);
}

static ssize_t enable_store(struct device *dev, struct device_attribute *attr,
			    const char *buf, size_t count)
{
	struct oplus_thermal_data *data = dev_get_drvdata(dev);
	bool val;

	if (kstrtobool(buf, &val))
		return -EINVAL;

	mutex_lock(&data->lock);
	data->enabled = val;
	if (val) {
		u32 delay = data->ipa_param.polling_delay_on ?
			    data->ipa_param.polling_delay_on :
			    data->ipa_param.polling_delay_off;
		oplus_ipa_compute_locked(data);
		start_ipa_polling_locked(data, delay);
	} else {
		/* The worker takes data->lock before computing or rearming.
		 * Don't cancel a concurrent re-enable after dropping that lock.
		 */
		cancel_delayed_work(&data->ipa_work);
		reset_ipa_params_locked(data);
	}
	mutex_unlock(&data->lock);

	return count;
}
static DEVICE_ATTR_RW(enable);

static ssize_t power_telemetry_show(struct device *dev,
				    struct device_attribute *attr, char *buf)
{
	struct oplus_thermal_data *data = dev_get_drvdata(dev);
	const struct oplus_ipa_telemetry *t = &data->telem;
	int len = 0;
	u32 i;

	mutex_lock(&data->lock);
	oplus_ipa_compute_locked(data);

	len += sysfs_emit_at(buf, len,
			     "enabled=%d switched_on=%d temp_mc=%d temp_src=%s "
			     "num_clusters=%u sustainable_mw=%u "
			     "total_req_mw=%u total_max_mw=%u "
			     "pid_budget_mw=%u total_granted_mw=%u "
			     "power_budget_mw=%d\n",
			     data->enabled ? 1 : 0,
			     data->ipa_param.switched_on ? 1 : 0,
			     t->temp_mc,
			     t->temp_source ? t->temp_source : "unavailable",
			     t->num_clusters,
			     data->ipa_param.sustainable_power,
			     t->total_req_power,
			     t->total_max_power,
			     t->pid_power_range,
			     t->total_granted_power,
			     data->ipa_param.power_budget);

	for (i = 0; i < t->num_clusters; i++) {
		const struct oplus_ipa_cluster_stat *c = &t->clusters[i];

		len += sysfs_emit_at(buf, len,
				     "cluster%u cpu=%d ncpus=%u cur_khz=%u "
				     "max_khz=%u req_mw=%u max_mw=%u "
				     "granted_mw=%u clt_limit_khz=%u "
				     "min_mw=%u em=%s\n",
				     i, c->first_cpu, c->ncpus,
				     c->cur_freq_khz, c->max_freq_khz,
				     c->req_power_mw, c->max_power_mw,
				     c->granted_power_mw,
				     data->ipa_param.clt_state_limit[i],
				     data->ipa_param.cdev_min_power[i],
				     !c->em_valid ? "none" :
				     (c->em_microwatts ? "uW" : "mW"));
	}
	mutex_unlock(&data->lock);

	return len;
}
static DEVICE_ATTR_RO(power_telemetry);

static struct attribute *oplus_thermal_attrs[] = {
	&dev_attr_enable.attr,
	&dev_attr_sustainable_power.attr,
	&dev_attr_polling_delay_on.attr,
	&dev_attr_polling_delay_off.attr,
	&dev_attr_cdev_min_power.attr,
	&dev_attr_clt_state_limit.attr,
	&dev_attr_k_po.attr,
	&dev_attr_k_pu.attr,
	&dev_attr_k_i.attr,
	&dev_attr_k_d.attr,
	&dev_attr_i_max.attr,
	&dev_attr_integral_cutoff.attr,
	&dev_attr_use_power_budget.attr,
	&dev_attr_use_thermalcontrol_limit.attr,
	&dev_attr_power_telemetry.attr,
	NULL,
};

static const struct attribute_group oplus_thermal_attr_group = {
	.attrs = oplus_thermal_attrs,
};

static void oplus_ipa_init_defaults(struct oplus_thermal_data *data,
				    struct device_node *np)
{
	struct oplus_ipa_param *params = &data->ipa_param;
	u32 val;

	params->switch_on_temp = DEFAULT_SWITCH_ON_TEMP;
	params->control_temp = VIRTUAL_TEMP;
	params->sustainable_power = CPU_POWER_MAX;
	params->polling_delay_on = 0;
	params->polling_delay_off = 0;
	params->switched_on = false;
	params->use_power_budget = false;
	params->use_thermalcontrol_limit = false;
	params->power_budget = 0;

	/* Opt-in only: remain disabled by default even if DT exists. */
	data->enabled = false;
	data->exiting = false;
	data->from_dt = !!np;

	if (!np)
		return;

	if (!of_property_read_u32(np, "polling_delay_on", &val))
		params->polling_delay_on =
			clamp_poll_delay(min_t(u32, val, IPA_POLL_MAX_MS));
	if (!of_property_read_u32(np, "polling_delay_off", &val))
		params->polling_delay_off =
			clamp_poll_delay(min_t(u32, val, IPA_POLL_MAX_MS));
	if (!of_property_read_u32(np, "k_po", &val))
		params->k_po = (s32)val;
	if (!of_property_read_u32(np, "k_pu", &val))
		params->k_pu = (s32)val;
	if (!of_property_read_u32(np, "k_i", &val))
		params->k_i = (s32)val;
	if (!of_property_read_u32(np, "k_d", &val))
		params->k_d = (s32)val;
	if (!of_property_read_u32(np, "i_max", &val))
		params->i_max = (s32)val;
	if (!of_property_read_u32(np, "integral_cutoff", &val))
		params->integral_cutoff = (s32)val;
	if (!of_property_read_u32(np, "sustainable_power", &val))
		params->sustainable_power = val;
	of_property_read_u32_array(np, "cdev_min_power",
				   params->cdev_min_power, CDEV_GRANT_NUM);
	of_property_read_u32_array(np, "clt_state_limit",
				   params->clt_state_limit, CLUSTER_NUM);
}

static int oplus_thermal_probe(struct platform_device *pdev)
{
	struct oplus_thermal_data *data;
	int ret;

	data = devm_kzalloc(&pdev->dev, sizeof(*data), GFP_KERNEL);
	if (!data)
		return -ENOMEM;

	mutex_init(&data->lock);
	INIT_LIST_HEAD(&data->node);
	INIT_DEFERRABLE_WORK(&data->ipa_work, oplus_ipa_polling_work);
	oplus_ipa_init_defaults(data, pdev->dev.of_node);
	platform_set_drvdata(pdev, data);

	ret = sysfs_create_group(&pdev->dev.kobj, &oplus_thermal_attr_group);
	if (ret) {
		/* Partial publication may have allowed a write to enable. */
		cancel_delayed_work_sync(&data->ipa_work);
		dev_err(&pdev->dev, "failed to create sysfs group: %d\n", ret);
		return ret;
	}

	mutex_lock(&data->lock);
	oplus_ipa_compute_locked(data);
	mutex_unlock(&data->lock);

	mutex_lock(&thermal_list_lock);
	list_add_tail(&data->node, &thermal_instance_list);
	mutex_unlock(&thermal_list_lock);

	if (pdev->dev.of_node)
		atomic_inc(&oplus_thermal_dt_probed);

	dev_info(&pdev->dev,
		 "telemetry ready (opt-in disabled, %u clusters discovered)\n",
		 data->telem.num_clusters);
	return 0;
}

static int oplus_thermal_remove(struct platform_device *pdev)
{
	struct oplus_thermal_data *data = platform_get_drvdata(pdev);

	if (!data)
		return 0;

	sysfs_remove_group(&pdev->dev.kobj, &oplus_thermal_attr_group);

	mutex_lock(&thermal_list_lock);
	list_del_init(&data->node);
	mutex_unlock(&thermal_list_lock);

	mutex_lock(&data->lock);
	data->exiting = true;
	data->enabled = false;
	mutex_unlock(&data->lock);

	cancel_delayed_work_sync(&data->ipa_work);
	platform_set_drvdata(pdev, NULL);
	return 0;
}

static const struct of_device_id oplus_thermal_match[] = {
	{ .compatible = "oplus,oplus-thermal" },
	{},
};
MODULE_DEVICE_TABLE(of, oplus_thermal_match);

static struct platform_driver oplus_thermal_driver = {
	.driver = {
		.name			= "oplus-thermal",
		.of_match_table		= oplus_thermal_match,
		.suppress_bind_attrs	= true,
	},
	.probe	= oplus_thermal_probe,
	.remove	= oplus_thermal_remove,
};

static int __init oplus_thermal_init(void)
{
	struct platform_device *pdev;
	int ret;

	ret = register_pm_notifier(&oplus_thermal_pm_nb);
	if (ret)
		return ret;

	ret = platform_driver_register(&oplus_thermal_driver);
	if (ret) {
		unregister_pm_notifier(&oplus_thermal_pm_nb);
		return ret;
	}

	if (!atomic_read(&oplus_thermal_dt_probed)) {
		pdev = platform_device_alloc("oplus-thermal",
					     PLATFORM_DEVID_NONE);
		if (!pdev) {
			ret = -ENOMEM;
			goto err_unreg_drv;
		}
		ret = platform_device_add(pdev);
		if (ret) {
			platform_device_put(pdev);
			goto err_unreg_drv;
		}
		oplus_fallback_pdev = pdev;
	}

	return 0;

err_unreg_drv:
	platform_driver_unregister(&oplus_thermal_driver);
	unregister_pm_notifier(&oplus_thermal_pm_nb);
	return ret;
}

static void __exit oplus_thermal_exit(void)
{
	if (oplus_fallback_pdev) {
		platform_device_unregister(oplus_fallback_pdev);
		oplus_fallback_pdev = NULL;
	}
	platform_driver_unregister(&oplus_thermal_driver);
	unregister_pm_notifier(&oplus_thermal_pm_nb);
}

module_init(oplus_thermal_init);
module_exit(oplus_thermal_exit);

MODULE_LICENSE("GPL v2");
MODULE_DESCRIPTION("OPlus IPA thermal telemetry helper for Marble");
