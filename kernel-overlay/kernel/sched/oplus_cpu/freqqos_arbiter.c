// SPDX-License-Identifier: GPL-2.0-only
/*
 * Marble safe FreqQoS arbiter.
 * Strictly honors MI DCVS and thermal ceilings: requested min is always
 * clamped <= thermal_max_freq and policy->max, and requested max is always
 * clamped via min(requested, thermal_max_freq, policy->cpuinfo.max_freq).
 */
#include <linux/cpufreq.h>
#include <linux/export.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/notifier.h>
#include <linux/pm_qos.h>
#include <linux/proc_fs.h>
#include <linux/seq_file.h>
#include <linux/uaccess.h>
#include "freqqos_internal.h"

static DEFINE_MUTEX(arb_lock);
static ATOMIC_NOTIFIER_HEAD(sbe_notifier_chain);
static s32 arb_min_freq[NR_CPUS];
static s32 arb_max_freq[NR_CPUS];
static s32 arb_thermal_max[NR_CPUS];
static u64 arb_add_cnt, arb_upd_cnt, arb_rm_cnt;
static atomic64_t arb_clamp_cnt = ATOMIC64_INIT(0);
static struct proc_dir_entry *arb_dir;
static struct proc_dir_entry *arb_entries[4];

enum arb_node {
	ARB_MIN = 0,
	ARB_MAX,
	ARB_THERMAL_MAX,
	ARB_STATS,
};

static s32 arb_clamp_value(struct freq_constraints *qos, enum freq_qos_req_type type,
			   s32 value)
{
	unsigned int cpu, c;
	s32 therm = FREQ_QOS_MAX_DEFAULT_VALUE;
	s32 user_max = FREQ_QOS_MAX_DEFAULT_VALUE;
	s32 user_min = 0;
	s32 cap = FREQ_QOS_MAX_DEFAULT_VALUE;
	s32 floor = 0;
	s32 out = value;

	if (qos) {
		for_each_online_cpu(cpu) {
			struct cpufreq_policy *pol = cpufreq_cpu_get(cpu);

			if (!pol)
				continue;
			if (&pol->constraints == qos) {
				for_each_cpu(c, pol->related_cpus) {
					if (c >= NR_CPUS)
						continue;
					therm = min(therm, READ_ONCE(arb_thermal_max[c]));
					user_max = min(user_max, READ_ONCE(arb_max_freq[c]));
					user_min = max(user_min, READ_ONCE(arb_min_freq[c]));
				}
				cap = min3((s32)READ_ONCE(pol->cpuinfo.max_freq), therm, user_max);
				floor = min_t(s32, max_t(s32, 0, user_min), cap);
				cpufreq_cpu_put(pol);
				break;
			}
			cpufreq_cpu_put(pol);
		}
	}

	if (type == FREQ_QOS_MAX) {
		if (value == PM_QOS_DEFAULT_VALUE || value > cap) {
			if (value != PM_QOS_DEFAULT_VALUE && value > cap)
				atomic64_inc(&arb_clamp_cnt);
			out = cap;
		}
	} else {
		if (value < 0 && value != PM_QOS_DEFAULT_VALUE)
			out = 0;
		if (floor > 0 && (out == PM_QOS_DEFAULT_VALUE || out < floor)) {
			if (out != PM_QOS_DEFAULT_VALUE)
				atomic64_inc(&arb_clamp_cnt);
			out = floor;
		}
		if (out != PM_QOS_DEFAULT_VALUE && out > cap) {
			atomic64_inc(&arb_clamp_cnt);
			out = cap;
		}
	}
	return out;
}

int oplus_add_freq_qos_request(struct freq_constraints *qos,
			       struct freq_qos_request *req,
			       enum freq_qos_req_type type, s32 value)
{
	s32 clamped;
	int ret;

	if (!qos || !req)
		return -EINVAL;
	clamped = arb_clamp_value(qos, type, value);
	ret = freq_qos_add_request(qos, req, type, clamped);
	if (ret >= 0) {
		mutex_lock(&arb_lock);
		arb_add_cnt++;
		mutex_unlock(&arb_lock);
	}
	return ret;
}
EXPORT_SYMBOL_GPL(oplus_add_freq_qos_request);

int oplus_update_freq_qos_request(struct freq_qos_request *req, s32 new_value)
{
	s32 clamped;
	int ret;

	if (!req || !freq_qos_request_active(req))
		return -EINVAL;
	clamped = arb_clamp_value(req->qos, req->type, new_value);
	ret = freq_qos_update_request(req, clamped);
	if (ret >= 0) {
		mutex_lock(&arb_lock);
		arb_upd_cnt++;
		mutex_unlock(&arb_lock);
	}
	return ret;
}
EXPORT_SYMBOL_GPL(oplus_update_freq_qos_request);

int oplus_remove_freq_qos_request(struct freq_qos_request *req)
{
	int ret;

	if (!req || !freq_qos_request_active(req))
		return -EINVAL;
	ret = freq_qos_remove_request(req);
	if (ret >= 0) {
		mutex_lock(&arb_lock);
		arb_rm_cnt++;
		mutex_unlock(&arb_lock);
	}
	return ret;
}
EXPORT_SYMBOL_GPL(oplus_remove_freq_qos_request);

int oplus_restore_freq_qos_request(struct freq_qos_request *req)
{
	if (!req || !freq_qos_request_active(req))
		return -EINVAL;
	return oplus_update_freq_qos_request(req, req->type == FREQ_QOS_MIN ?
					     FREQ_QOS_MIN_DEFAULT_VALUE :
					     FREQ_QOS_MAX_DEFAULT_VALUE);
}
EXPORT_SYMBOL_GPL(oplus_restore_freq_qos_request);

int sbe_notify_event(unsigned long val, void *v)
{
	return atomic_notifier_call_chain(&sbe_notifier_chain, val, v);
}
EXPORT_SYMBOL_GPL(sbe_notify_event);

static int arb_show(struct seq_file *m, void *unused)
{
	enum arb_node node = (unsigned long)m->private;
	int cpu;

	if (!fqm_privileged())
		return -EPERM;
	mutex_lock(&arb_lock);
	switch (node) {
	case ARB_MIN:
		for_each_present_cpu(cpu)
			seq_printf(m, "%d:%d ", cpu, arb_min_freq[cpu]);
		seq_putc(m, '\n');
		break;
	case ARB_MAX:
		for_each_present_cpu(cpu)
			seq_printf(m, "%d:%d ", cpu, arb_max_freq[cpu]);
		seq_putc(m, '\n');
		break;
	case ARB_THERMAL_MAX:
		for_each_present_cpu(cpu)
			seq_printf(m, "%d:%d ", cpu, arb_thermal_max[cpu]);
		seq_putc(m, '\n');
		break;
	case ARB_STATS:
		seq_printf(m, "add=%llu update=%llu remove=%llu clamped=%lld\n",
			   arb_add_cnt, arb_upd_cnt, arb_rm_cnt,
			   (long long)atomic64_read(&arb_clamp_cnt));
		break;
	}
	mutex_unlock(&arb_lock);
	return 0;
}

static int arb_open(struct inode *inode, struct file *file)
{
	return single_open(file, arb_show, pde_data(inode));
}

static ssize_t arb_write(struct file *f, const char __user *buf, size_t n, loff_t *pos)
{
	enum arb_node node = (unsigned long)pde_data(file_inode(f));
	char text[128], *p, *pair, *id;
	unsigned int cpu, val;

	if (!fqm_privileged() || node == ARB_STATS)
		return -EPERM;
	if (!n || n >= sizeof(text))
		return -EINVAL;
	if (copy_from_user(text, buf, n))
		return -EFAULT;
	if (memchr(text, 0, n))
		return -EINVAL;
	text[n] = '\0';
	p = strim(text);

	mutex_lock(&arb_lock);
	while ((pair = strsep(&p, " \t"))) {
		if (!*pair)
			continue;
		id = strsep(&pair, ":");
		if (!pair || kstrtouint(id, 10, &cpu) || cpu >= NR_CPUS ||
		    !cpu_present(cpu) || kstrtouint(pair, 10, &val) ||
		    val > (unsigned int)S32_MAX) {
			mutex_unlock(&arb_lock);
			return -EINVAL;
		}
		if (node == ARB_THERMAL_MAX) {
			arb_thermal_max[cpu] = val ? (s32)val : FREQ_QOS_MAX_DEFAULT_VALUE;
			arb_max_freq[cpu] = min_t(s32, arb_max_freq[cpu], arb_thermal_max[cpu]);
			arb_min_freq[cpu] = min_t(s32, arb_min_freq[cpu], arb_thermal_max[cpu]);
		} else if (node == ARB_MAX) {
			/* Never let userspace max exceed configured thermal ceiling. */
			arb_max_freq[cpu] = min_t(s32, val ? (s32)val : FREQ_QOS_MAX_DEFAULT_VALUE,
						  arb_thermal_max[cpu]);
		} else {
			arb_min_freq[cpu] = min_t(s32, (s32)val, arb_thermal_max[cpu]);
		}
	}
	mutex_unlock(&arb_lock);
	return n;
}

static const struct proc_ops arb_ops = {
	.proc_open = arb_open,
	.proc_read = seq_read,
	.proc_write = arb_write,
	.proc_lseek = seq_lseek,
	.proc_release = single_release,
};

int freqqos_arbiter_init(void)
{
	static const char * const names[4] = {
		[ARB_MIN] = "cpu_min_freq",
		[ARB_MAX] = "cpu_max_freq",
		[ARB_THERMAL_MAX] = "thermal_max_freq",
		[ARB_STATS] = "stats",
	};
	unsigned long i;
	int cpu;

	for_each_possible_cpu(cpu) {
		arb_min_freq[cpu] = 0;
		arb_max_freq[cpu] = FREQ_QOS_MAX_DEFAULT_VALUE;
		arb_thermal_max[cpu] = FREQ_QOS_MAX_DEFAULT_VALUE;
	}
	arb_dir = proc_mkdir("oplus_freq_arbiter", NULL);
	if (!arb_dir)
		return -ENOMEM;
	for (i = 0; i < ARRAY_SIZE(names); i++) {
		arb_entries[i] = proc_create_data(names[i],
						  i == ARB_STATS ? 0440 : 0660,
						  arb_dir, &arb_ops, (void *)i);
		if (!arb_entries[i]) {
			freqqos_arbiter_exit();
			return -ENOMEM;
		}
		proc_set_user(arb_entries[i], GLOBAL_ROOT_UID, KGIDT_INIT(1000));
	}
	return 0;
}

void freqqos_arbiter_exit(void)
{
	int i;

	for (i = ARRAY_SIZE(arb_entries) - 1; i >= 0; i--) {
		proc_remove(arb_entries[i]);
		arb_entries[i] = NULL;
	}
	proc_remove(arb_dir);
	arb_dir = NULL;
}
