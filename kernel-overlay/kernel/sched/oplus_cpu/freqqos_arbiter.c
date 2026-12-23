// SPDX-License-Identifier: GPL-2.0-only
/*
 * OnePlusOSS SM8850 freq_qos_arbiter/qos_arbiter.c userspace ABI.
 * Marble has shared cpufreq policies. Aggregate per-CPU inputs into one
 * native MIN/MAX pair per policy, never edit another owner's request.
 */
#include <linux/cpu.h>
#include <linux/kobject.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/notifier.h>
#include <linux/seq_file.h>
#include <linux/sysfs.h>
#include <linux/uaccess.h>
#include "freqqos_internal.h"

enum arb_node {
	ARB_MIN,
	ARB_MAX,
	ARB_THERMAL_MAX,
	ARB_STATS,
};

struct arb_vote {
	struct freq_qos_request floor, ceiling;
};

struct arb_plan {
	struct cpufreq_policy *policy;
	struct arb_vote *vote;
	s32 lo, hi, old_lo, old_hi;
};

static DEFINE_MUTEX(arb_lock);
static ATOMIC_NOTIFIER_HEAD(sbe_notifier_chain);
static struct arb_vote arb_votes[NR_CPUS];
static s32 arb_khz[ARB_STATS][NR_CPUS];
static atomic64_t arb_add_cnt, arb_upd_cnt, arb_rm_cnt, arb_clamp_cnt;
static struct proc_dir_entry *arb_dir;
static struct kobject *arb_kobj;
static bool arb_ready;

/* Independent requests are arbitrated by the native QoS lists. Baking a
 * snapshot of our current ceiling into other clients would strand them at
 * that ceiling after a thermal limit is removed.
 */
int oplus_add_freq_qos_request(struct freq_constraints *qos,
			       struct freq_qos_request *req,
			       enum freq_qos_req_type type, s32 value)
{
	int ret;

	if (!qos || !req)
		return -EINVAL;
	ret = freq_qos_add_request(qos, req, type, value);
	if (ret >= 0)
		atomic64_inc(&arb_add_cnt);
	return ret;
}
EXPORT_SYMBOL_GPL(oplus_add_freq_qos_request);

int oplus_update_freq_qos_request(struct freq_qos_request *req, s32 value)
{
	int ret;

	if (!req || !freq_qos_request_active(req))
		return -EINVAL;
	ret = freq_qos_update_request(req, value);
	if (ret >= 0)
		atomic64_inc(&arb_upd_cnt);
	return ret;
}
EXPORT_SYMBOL_GPL(oplus_update_freq_qos_request);

int oplus_remove_freq_qos_request(struct freq_qos_request *req)
{
	int ret;

	if (!req || !freq_qos_request_active(req))
		return -EINVAL;
	ret = freq_qos_remove_request(req);
	if (ret >= 0)
		atomic64_inc(&arb_rm_cnt);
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

static s32 arb_default(enum arb_node node)
{
	return node == ARB_MIN ? FREQ_QOS_MIN_DEFAULT_VALUE : FREQ_QOS_MAX_DEFAULT_VALUE;
}

static int arb_parse(enum arb_node node, char *text, s32 *staged, cpumask_t *changed)
{
	char *pair, *id;
	unsigned int cpu, val;

	cpumask_clear(changed);
	while ((pair = strsep(&text, " \t\n"))) {
		if (!*pair)
			continue;
		id = strsep(&pair, ":");
		if (!pair || kstrtouint(id, 10, &cpu) || cpu >= nr_cpu_ids ||
		    !cpu_present(cpu) || cpumask_test_cpu(cpu, changed))
			return -EINVAL;
		if (node != ARB_MIN && !strcmp(pair, "-1"))
			val = FREQ_QOS_MAX_DEFAULT_VALUE;
		else if (kstrtouint(pair, 10, &val))
			return -EINVAL;
		if (node != ARB_MIN && (!val || val == U32_MAX))
			val = FREQ_QOS_MAX_DEFAULT_VALUE;
		if (val > S32_MAX)
			return -ERANGE;
		staged[cpu] = val;
		cpumask_set_cpu(cpu, changed);
	}
	return cpumask_empty(changed) ? -EINVAL : 0;
}

/* Resolve against hardware, not policy->max (which includes our OLD vote).
 * The native cpufreq verifier still applies all independent thermal/DCVS
 * maxima before choosing the actual minimum. Never request a boost OPP.
 */
static int arb_resolve(struct cpufreq_policy *p, enum arb_node node,
		       const s32 *staged, struct arb_plan *plan)
{
	const s32 *mins = node == ARB_MIN ? staged : arb_khz[ARB_MIN];
	const s32 *maxs = node == ARB_MAX ? staged : arb_khz[ARB_MAX];
	const s32 *thermal = node == ARB_THERMAL_MAX ? staged : arb_khz[ARB_THERMAL_MAX];
	struct cpufreq_frequency_table *opp;
	unsigned int cpu, floor = 0, cap = FREQ_QOS_MAX_DEFAULT_VALUE;
	unsigned int low = UINT_MAX, high = 0, best = UINT_MAX;

	for_each_cpu(cpu, p->related_cpus) {
		floor = max_t(unsigned int, floor, mins[cpu]);
		cap = min_t(unsigned int, cap, min(maxs[cpu], thermal[cpu]));
	}
	plan->lo = FREQ_QOS_MIN_DEFAULT_VALUE;
	plan->hi = FREQ_QOS_MAX_DEFAULT_VALUE;
	if (!floor && cap == FREQ_QOS_MAX_DEFAULT_VALUE)
		return 0;
	if (!p->freq_table)
		return -ENODEV;
	cpufreq_for_each_valid_entry(opp, p->freq_table) {
		unsigned int freq = opp->frequency;

		if (freq < p->cpuinfo.min_freq || freq > p->cpuinfo.max_freq ||
		    (opp->flags & CPUFREQ_BOOST_FREQ))
			continue;
		low = min(low, freq);
		if (freq <= cap)
			high = max(high, freq);
		if (freq >= floor)
			best = min(best, freq);
	}
	if (low == UINT_MAX)
		return -ENODEV;
	high = max(high, low);
	if (cap < p->cpuinfo.max_freq)
		plan->hi = high;
	if (floor > high)
		atomic64_inc(&arb_clamp_cnt);
	if (min(best, high) > low)
		plan->lo = min(best, high);
	return 0;
}

static int arb_request(struct cpufreq_policy *p, struct freq_qos_request *req,
		       enum freq_qos_req_type type, s32 value)
{
	bool active = freq_qos_request_active(req);
	s32 reset = type == FREQ_QOS_MIN ? FREQ_QOS_MIN_DEFAULT_VALUE : FREQ_QOS_MAX_DEFAULT_VALUE;

	if (value == reset)
		return active ? oplus_remove_freq_qos_request(req) : 0;
	if (!active)
		return oplus_add_freq_qos_request(&p->constraints, req, type, value);
	return req->pnode.prio == value ? 0 : oplus_update_freq_qos_request(req, value);
}

static int arb_apply(struct arb_plan *plan, s32 lo, s32 hi)
{
	int ret;

	ret = arb_request(plan->policy, &plan->vote->ceiling, FREQ_QOS_MAX, hi);
	if (ret < 0)
		return ret;
	return arb_request(plan->policy, &plan->vote->floor, FREQ_QOS_MIN, lo);
}

/* Preflight the whole vector, including offline siblings of active policies.
 * Hold refs until rollback completes. REMOVE_POLICY detaches persistent votes.
 */
static int arb_commit(enum arb_node node, char *text)
{
	/* Writers are serialized. Avoid allocating on repeated HAL updates. */
	static struct arb_plan plans[NR_CPUS];
	struct arb_plan *plan;
	cpumask_t changed;
	s32 staged[NR_CPUS];
	int cpu, nr = 0, i, ret;

	if (node >= ARB_STATS)
		return -EINVAL;
	cpus_read_lock();
	mutex_lock(&arb_lock);
	ret = -ENODEV;
	if (!arb_ready)
		goto out;
	memcpy(staged, arb_khz[node], sizeof(staged));
	ret = arb_parse(node, text, staged, &changed);
	if (ret)
		goto out;
	for_each_online_cpu(cpu) {
		struct cpufreq_policy *p = cpufreq_cpu_get(cpu);
		struct arb_vote *v;

		if (!p)
			continue;
		if (!cpumask_intersects(&changed, p->related_cpus)) {
			cpufreq_cpu_put(p);
			continue;
		}
		cpumask_andnot(&changed, &changed, p->related_cpus);
		v = &arb_votes[cpumask_first(p->related_cpus)];
		plan = &plans[nr++];
		plan->policy = p;
		plan->vote = v;
		plan->old_lo = freq_qos_request_active(&v->floor) ? v->floor.pnode.prio :
			FREQ_QOS_MIN_DEFAULT_VALUE;
		plan->old_hi = freq_qos_request_active(&v->ceiling) ? v->ceiling.pnode.prio :
			FREQ_QOS_MAX_DEFAULT_VALUE;
		down_read(&p->rwsem);
		ret = arb_resolve(p, node, staged, plan);
		up_read(&p->rwsem);
		if (ret || cpumask_empty(&changed))
			break;
	}
	if (ret || !cpumask_empty(&changed)) {
		ret = ret ?: -ENODEV;
		goto out;
	}
	for (i = 0; i < nr; i++) {
		plan = &plans[i];
		ret = arb_apply(plan, plan->lo, plan->hi);
		if (ret < 0) {
			for (; i >= 0; i--)
				WARN_ON_ONCE(arb_apply(&plans[i], plans[i].old_lo,
						       plans[i].old_hi) < 0);
			goto out;
		}
	}
	memcpy(arb_khz[node], staged, sizeof(staged));
	ret = 0;
out:
	while (nr) {
		plan = &plans[--nr];
		cpufreq_cpu_put(plan->policy);
		plan->policy = NULL;
	}
	mutex_unlock(&arb_lock);
	cpus_read_unlock();
	return ret;
}

static void arb_drop(struct arb_vote *v)
{
	if (freq_qos_request_active(&v->floor))
		oplus_remove_freq_qos_request(&v->floor);
	if (freq_qos_request_active(&v->ceiling))
		oplus_remove_freq_qos_request(&v->ceiling);
}

void freqqos_arbiter_remove_policy(struct cpufreq_policy *p)
{
	int cpu, node;

	mutex_lock(&arb_lock);
	arb_drop(&arb_votes[cpumask_first(p->related_cpus)]);
	for_each_cpu(cpu, p->related_cpus)
		for (node = ARB_MIN; node < ARB_STATS; node++)
			arb_khz[node][cpu] = arb_default(node);
	mutex_unlock(&arb_lock);
}

static ssize_t arb_format(enum arb_node node, char *buf)
{
	int cpu, len = 0;

	mutex_lock(&arb_lock);
	for_each_present_cpu(cpu)
		len += sysfs_emit_at(buf, len, "%d:%d ", cpu, arb_khz[node][cpu]);
	mutex_unlock(&arb_lock);
	return len + sysfs_emit_at(buf, len, "\n");
}

static int arb_show(struct seq_file *m, void *unused)
{
	enum arb_node node = (unsigned long)m->private;
	int cpu;

	if (!fqm_privileged())
		return -EPERM;
	if (node == ARB_STATS) {
		seq_printf(m, "add=%lld update=%lld remove=%lld clamped=%lld\n",
			   atomic64_read(&arb_add_cnt), atomic64_read(&arb_upd_cnt),
			   atomic64_read(&arb_rm_cnt), atomic64_read(&arb_clamp_cnt));
		return 0;
	}
	mutex_lock(&arb_lock);
	for_each_present_cpu(cpu)
		seq_printf(m, "%d:%d ", cpu, arb_khz[node][cpu]);
	mutex_unlock(&arb_lock);
	seq_putc(m, '\n');
	return 0;
}

static int arb_open(struct inode *inode, struct file *file)
{
	return single_open(file, arb_show, pde_data(inode));
}

static ssize_t arb_write(struct file *f, const char __user *buf, size_t n, loff_t *pos)
{
	enum arb_node node = (unsigned long)pde_data(file_inode(f));
	char text[256];
	int ret;

	if (!fqm_privileged() || node == ARB_STATS)
		return -EPERM;
	if (!n || n >= sizeof(text))
		return -EINVAL;
	if (copy_from_user(text, buf, n))
		return -EFAULT;
	if (memchr(text, 0, n))
		return -EINVAL;
	text[n] = '\0';
	ret = arb_commit(node, text);
	return ret ? ret : n;
}

static const struct proc_ops arb_ops = {
	.proc_open = arb_open,
	.proc_read = seq_read,
	.proc_write = arb_write,
	.proc_lseek = seq_lseek,
	.proc_release = single_release,
};

/* Keep the legacy Marble proc aliases and the donor sysfs ABI in sync. */
static ssize_t arb_attr_show(struct kobject *kobj, struct kobj_attribute *attr, char *buf);
static ssize_t arb_attr_store(struct kobject *kobj, struct kobj_attribute *attr,
			      const char *buf, size_t count);
static struct kobj_attribute arb_attrs[] = {
	[ARB_MIN] = __ATTR(cpu_min_freq, 0644, arb_attr_show, arb_attr_store),
	[ARB_MAX] = __ATTR(cpu_max_freq, 0644, arb_attr_show, arb_attr_store),
	[ARB_THERMAL_MAX] = __ATTR(thermal_max_freq, 0644, arb_attr_show, arb_attr_store),
};
static struct attribute *arb_files[] = {
	&arb_attrs[ARB_MIN].attr, &arb_attrs[ARB_MAX].attr, &arb_attrs[ARB_THERMAL_MAX].attr, NULL,
};
static const struct attribute_group arb_group = { .name = "parameters", .attrs = arb_files };

static ssize_t arb_attr_show(struct kobject *kobj, struct kobj_attribute *attr, char *buf)
{
	return arb_format(attr - arb_attrs, buf);
}

static ssize_t arb_attr_store(struct kobject *kobj, struct kobj_attribute *attr,
			      const char *buf, size_t count)
{
	char text[256];
	int ret;

	if (!fqm_privileged())
		return -EPERM;
	if (!count || count >= sizeof(text) || memchr(buf, 0, count))
		return -EINVAL;
	memcpy(text, buf, count);
	text[count] = '\0';
	ret = arb_commit(attr - arb_attrs, text);
	return ret ? ret : count;
}

int freqqos_arbiter_init(void)
{
	unsigned long i;
	int cpu, ret;

	mutex_lock(&arb_lock);
	for_each_possible_cpu(cpu) {
		arb_khz[ARB_MAX][cpu] = arb_default(ARB_MAX);
		arb_khz[ARB_THERMAL_MAX][cpu] = arb_default(ARB_THERMAL_MAX);
	}
	mutex_unlock(&arb_lock);
	arb_dir = proc_mkdir("oplus_freq_arbiter", NULL);
	if (!arb_dir)
		return -ENOMEM;
	for (i = 0; i <= ARB_STATS; i++) {
		const char *name = i == ARB_STATS ? "stats" : arb_attrs[i].attr.name;
		struct proc_dir_entry *entry;

		entry = proc_create_data(name, i == ARB_STATS ? 0440 : 0660,
					 arb_dir, &arb_ops, (void *)i);
		if (!entry)
			return -ENOMEM;
		proc_set_user(entry, GLOBAL_ROOT_UID, KGIDT_INIT(1000));
	}
	arb_kobj = kobject_create_and_add("qos_arbiter", kernel_kobj);
	if (!arb_kobj)
		return -ENOMEM;
	ret = sysfs_create_group(arb_kobj, &arb_group);
	if (ret) {
		kobject_put(arb_kobj);
		arb_kobj = NULL;
		return ret;
	}
	mutex_lock(&arb_lock);
	arb_ready = true;
	mutex_unlock(&arb_lock);
	return 0;
}

void freqqos_arbiter_exit(void)
{
	int cpu;

	if (arb_kobj) {
		sysfs_remove_group(arb_kobj, &arb_group);
		kobject_put(arb_kobj);
		arb_kobj = NULL;
	}
	proc_remove(arb_dir);
	arb_dir = NULL;
	mutex_lock(&arb_lock);
	arb_ready = false;
	for_each_possible_cpu(cpu)
		arb_drop(&arb_votes[cpu]);
	mutex_unlock(&arb_lock);
}
