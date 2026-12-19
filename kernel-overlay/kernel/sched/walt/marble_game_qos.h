/* SPDX-License-Identifier: GPL-2.0-only */
/* OPlus game_opt/cpufreq_limits ABI for Marble (freqqos_monitor moved to oplus_bsp_freqqos.ko). */
#ifndef _MARBLE_GAME_QOS_H
#define _MARBLE_GAME_QOS_H

#include <linux/cpu.h>
#include <linux/cpufreq.h>
#include <linux/cred.h>
#include <linux/mutex.h>
#include <linux/pm_qos.h>
#include <linux/proc_fs.h>
#include <linux/seq_file.h>
#include <linux/slab.h>
#include <linux/topology.h>
#include <linux/uaccess.h>
#include <linux/workqueue.h>

enum mgq_file {
	MGQ_MIN, MGQ_MAX, MGQ_CHTB_MIN, MGQ_CHTB_MAX,
	MGQ_EDB_MIN, MGQ_EDB_MAX, MGQ_FST_MIN, MGQ_FST_MAX,
	MGQ_FLT_MIN, MGQ_FLT_MAX, MGQ_DISABLE,
};

static const char * const mgq_names[] = {
	[MGQ_MIN] = "cpu_min_freq", [MGQ_MAX] = "cpu_max_freq",
	[MGQ_CHTB_MIN] = "chtb_cpu_min_freq", [MGQ_CHTB_MAX] = "chtb_cpu_max_freq",
	[MGQ_EDB_MIN] = "edb_cpu_min_freq", [MGQ_EDB_MAX] = "edb_cpu_max_freq",
	[MGQ_FST_MIN] = "fst_cpu_min_freq", [MGQ_FST_MAX] = "fst_cpu_max_freq",
	[MGQ_FLT_MIN] = "flt_cpu_min_freq", [MGQ_FLT_MAX] = "flt_cpu_max_freq",
	[MGQ_DISABLE] = "disable_cpufreq_limit",
};

/* The frame producer is the only path which can arm a lease. Proc writes
 * configure kHz per shared policy, never an independent persistent boost.
 */
struct mgq_vote {
	struct cpufreq_policy *policy;
	struct freq_qos_request floor, ceiling;
};

static DEFINE_MUTEX(mgq_lock);
static struct mgq_vote mgq_votes[NR_CPUS];
static unsigned int mgq_khz[MGQ_DISABLE][NR_CPUS];
static bool mgq_ready, mgq_disabled, mgq_late, mgq_active;
static unsigned long mgq_expiry;
static void mgq_timeout(struct work_struct *work);
static DECLARE_DELAYED_WORK(mgq_timer, mgq_timeout);

static void mgq_unvote(struct mgq_vote *v)
{
	if (!v->policy)
		return;
	if (freq_qos_request_active(&v->floor))
		freq_qos_remove_request(&v->floor);
	if (freq_qos_request_active(&v->ceiling))
		freq_qos_remove_request(&v->ceiling);
	cpufreq_cpu_put(v->policy);
	v->policy = NULL;
}

static void mgq_release(void)
{
	int cpu;

	lockdep_assert_held(&mgq_lock);
	cancel_delayed_work(&mgq_timer);
	for_each_possible_cpu(cpu)
		mgq_unvote(&mgq_votes[cpu]);
	mgq_active = false;
	mgq_late = false;
}

static void marble_game_qos_stop(void)
{
	mutex_lock(&mgq_lock);
	mgq_release();
	mutex_unlock(&mgq_lock);
}

static void mgq_timeout(struct work_struct *work)
{
	mutex_lock(&mgq_lock);
	/* A new frame may have renewed the lease while we waited for the lock. */
	if (mgq_active && time_after_eq(jiffies, mgq_expiry))
		mgq_release();
	mutex_unlock(&mgq_lock);
}

static int mgq_request(struct cpufreq_policy *p, struct freq_qos_request *req,
		       enum freq_qos_req_type type, unsigned int value)
{
	bool active = freq_qos_request_active(req);

	if (!value)
		return active ? freq_qos_remove_request(req) : 0;
	if (!active)
		return freq_qos_add_request(&p->constraints, req, type, value);
	if (req->pnode.prio == value)
		return 0;
	return freq_qos_update_request(req, value);
}

/* Caller holds policy->rwsem. Do not assume ascending tables, donor OPPs,
 * or that the asynchronous cpufreq limit worker has run after a cooling vote.
 */
static void mgq_resolve(struct cpufreq_policy *p, unsigned int *floor,
			unsigned int *ceiling)
{
	struct cpufreq_frequency_table *opp;
	unsigned int lo = 0, hi = 0, cap, freq;
	int cpu;

	cap = min(p->max, p->cpuinfo.max_freq);
	/* freq_qos_read_value() isn't exported; same lockless read as pm_qos. */
	cap = min_t(unsigned int, cap, READ_ONCE(p->constraints.max_freq.target_value));
	for_each_cpu(cpu, p->cpus)
		if (arch_scale_thermal_pressure(cpu))
			*floor = 0;

	/* A MAX vote can only restrict the native limit. Resolve our own cap
	 * independently so a transient thermal cap never becomes our new cap.
	 */
	if (*ceiling >= p->cpuinfo.max_freq)
		*ceiling = 0;
	if (*ceiling) {
		*ceiling = max(*ceiling, p->cpuinfo.min_freq);
		cap = min(cap, *ceiling);
	}
	cpufreq_for_each_valid_entry(opp, p->freq_table) {
		freq = opp->frequency;
		if (freq < p->cpuinfo.min_freq || freq > p->cpuinfo.max_freq ||
		    (opp->flags & CPUFREQ_BOOST_FREQ))
			continue;
		if (freq <= *ceiling)
			hi = max(hi, freq);
		if (freq <= cap && freq <= *floor)
			lo = max(lo, freq);
	}
	*floor = lo > p->cpuinfo.min_freq ? lo : 0;
	*ceiling = hi;
}

static int mgq_apply(unsigned int last)
{
	cpumask_t todo, keep;
	struct cpufreq_policy *p;
	struct mgq_vote *v;
	unsigned int cpu, first, i, lo, hi;
	int ret;

	cpumask_copy(&todo, cpu_online_mask);
	cpumask_clear(&keep);
	for_each_cpu(cpu, &todo) {
		lo = max(mgq_khz[MGQ_MIN][cpu], mgq_khz[MGQ_CHTB_MIN][cpu]);
		hi = min(mgq_khz[MGQ_MAX][cpu],
			 mgq_khz[MGQ_CHTB_MAX][cpu] ?: FREQ_QOS_MAX_DEFAULT_VALUE);
		/* ED may relax only the game's own MAX, never someone else's. */
		for (i = MGQ_EDB_MIN; i <= last; i += 2) {
			lo = max(lo, mgq_khz[i][cpu]);
			hi = max(hi, mgq_khz[i + 1][cpu]);
		}
		if (!lo && hi == FREQ_QOS_MAX_DEFAULT_VALUE)
			continue;
		p = cpufreq_cpu_get(cpu);
		if (!p)
			return -ENODEV;
		down_read(&p->rwsem);
		if (!p->freq_table || !cpumask_test_cpu(cpu, p->cpus)) {
			up_read(&p->rwsem);
			cpufreq_cpu_put(p);
			return -ENODEV;
		}
		first = cpumask_first(p->related_cpus);
		cpumask_andnot(&todo, &todo, p->related_cpus);
		mgq_resolve(p, &lo, &hi);
		up_read(&p->rwsem);
		if (!lo && !hi) {
			cpufreq_cpu_put(p);
			continue;
		}
		v = &mgq_votes[first];
		if (v->policy != p) {
			mgq_unvote(v);
			v->policy = p; /* Keep the ref through remove, including rollback. */
		} else {
			cpufreq_cpu_put(p);
		}
		ret = mgq_request(p, &v->ceiling, FREQ_QOS_MAX, hi);
		if (ret < 0)
			return ret;
		ret = mgq_request(p, &v->floor, FREQ_QOS_MIN, lo);
		if (ret < 0)
			return ret;
		cpumask_set_cpu(first, &keep);
	}
	for_each_possible_cpu(cpu)
		if (!cpumask_test_cpu(cpu, &keep))
			mgq_unvote(&mgq_votes[cpu]);
	return !cpumask_empty(&keep);
}

static void __maybe_unused marble_game_qos_event(u64 window_ns, bool late)
{
	unsigned long now, duration;
	unsigned int last = MGQ_MIN;
	int ret;

	cpus_read_lock();
	mutex_lock(&mgq_lock);
	if (!mgq_ready || mgq_disabled || !window_ns)
		goto release;
	now = jiffies;
	if (mgq_active && time_after_eq(now, mgq_expiry))
		mgq_release();
	/* Short miss: EDB + FST. Back-to-back misses also select FLT. */
	if (late)
		last = mgq_late ? MGQ_FLT_MIN : MGQ_FST_MIN;
	ret = mgq_apply(last);
	if (ret <= 0) {
		if (ret < 0)
			pr_warn_ratelimited("game_opt: QoS rollback: %d\n", ret);
		goto release;
	}
	/* Each frame renews a bounded lease (<= 50 ms) without tearing down and
	 * re-adding active freq_qos requests every 100 ms; mgq_timeout, CONSUME,
	 * and game_stop revoke the vote if the producer stalls or exits.
	 */
	duration = max(1UL, nsecs_to_jiffies(2 * min_t(u64, window_ns, 25 * NSEC_PER_MSEC)));
	now = jiffies;
	mgq_expiry = now + duration;
	mgq_active = true;
	mgq_late = late;
	mod_delayed_work(system_highpri_wq, &mgq_timer, duration);
	goto out;
release:
	mgq_release();
out:
	mutex_unlock(&mgq_lock);
	cpus_read_unlock();
}


static bool mgq_privileged(void)
{
	return uid_eq(current_uid(), GLOBAL_ROOT_UID) ||
	       uid_eq(current_uid(), KUIDT_INIT(1000));
}

/* Validate the entire CPU:value vector before changing any shared policy. */
static int mgq_set_freq(enum mgq_file file, char *text)
{
	unsigned int staged[NR_CPUS], cpu, value;
	cpumask_t changed;
	char *pair, *id;

	cpumask_clear(&changed);
	while ((pair = strsep(&text, " \t\n"))) {
		struct cpufreq_policy *pol;
		unsigned int rel;

		if (!*pair)
			continue;
		id = strsep(&pair, ":");
		if (!pair || kstrtouint(id, 10, &cpu) || cpu >= nr_cpu_ids ||
		    !cpu_present(cpu))
			return -EINVAL;
		if ((file & 1) && !strcmp(pair, "-1"))
			value = FREQ_QOS_MAX_DEFAULT_VALUE;
		else if (kstrtouint(pair, 10, &value))
			return -EINVAL;
		if (file & 1)
			value = min_t(unsigned int, value, FREQ_QOS_MAX_DEFAULT_VALUE);
		else if (value > S32_MAX)
			return -ERANGE;
		if (file == MGQ_MAX && !value)
			value = FREQ_QOS_MAX_DEFAULT_VALUE;
		pol = cpufreq_cpu_get(cpu);
		if (!pol)
			return -ENODEV;
		if (cpumask_test_cpu(cpu, &changed) && staged[cpu] != value) {
			cpufreq_cpu_put(pol);
			return -EINVAL;
		}
		for_each_cpu(rel, pol->related_cpus) {
			if (rel < NR_CPUS) {
				cpumask_set_cpu(rel, &changed);
				staged[rel] = value;
			}
		}
		cpufreq_cpu_put(pol);
	}
	if (cpumask_empty(&changed))
		return -EINVAL;
	mgq_release();
	for_each_cpu(cpu, &changed)
		mgq_khz[file][cpu] = staged[cpu];
	return 0;
}

static ssize_t mgq_write(struct file *f, const char __user *buf, size_t count,
			 loff_t *pos)
{
	enum mgq_file file = (unsigned long)pde_data(file_inode(f));
	char data[512], *text;
	unsigned int value;
	int ret = 0;

	if (!mgq_privileged())
		return -EPERM;
	if (!count || count >= sizeof(data))
		return -EINVAL;
	if (copy_from_user(data, buf, count))
		return -EFAULT;
	if (memchr(data, '\0', count))
		return -EINVAL;
	data[count] = '\0';
	text = strim(data);
	mutex_lock(&mgq_lock);
	if (!mgq_ready) {
		ret = -ENODEV;
	} else if (file < MGQ_DISABLE) {
		ret = mgq_set_freq(file, text);
	} else if (kstrtouint(text, 10, &value) || value > 1) {
		ret = -EINVAL;
	} else if (file == MGQ_DISABLE) {
		mgq_disabled = value;
		if (mgq_disabled)
			mgq_release();
	} else {
		ret = -EINVAL;
	}
	mutex_unlock(&mgq_lock);
	return ret ? ret : count;
}

static int mgq_show(struct seq_file *m, void *unused)
{
	enum mgq_file file = (unsigned long)m->private;
	int cpu;

	if (!mgq_privileged())
		return -EPERM;
	mutex_lock(&mgq_lock);
	if (file == MGQ_DISABLE) {
		seq_printf(m, "%d\n", mgq_disabled);
	} else {
		for_each_present_cpu(cpu)
			seq_printf(m, "%d:%u ", cpu, mgq_khz[file][cpu]);
		seq_putc(m, '\n');
	}
	mutex_unlock(&mgq_lock);
	return 0;
}

static int mgq_open(struct inode *inode, struct file *f)
{
	return single_open(f, mgq_show, pde_data(inode));
}

static const struct proc_ops mgq_ops = {
	.proc_open = mgq_open,
	.proc_read = seq_read,
	.proc_lseek = seq_lseek,
	.proc_write = mgq_write,
	.proc_release = single_release,
};

static struct proc_dir_entry *mgq_entries[ARRAY_SIZE(mgq_names)];

static void marble_game_qos_exit(void)
{
	int i;

	mutex_lock(&mgq_lock);
	mgq_ready = false;
	mutex_unlock(&mgq_lock);
	/* Drain open proc operations before unhooking; parents belong to game_opt. */
	for (i = ARRAY_SIZE(mgq_entries) - 1; i >= 0; i--) {
		proc_remove(mgq_entries[i]);
		mgq_entries[i] = NULL;
	}
	marble_game_qos_stop();
	cancel_delayed_work_sync(&mgq_timer);
}

static int __maybe_unused marble_game_qos_init(struct proc_dir_entry *game,
					       struct proc_dir_entry *early)
{
	struct proc_dir_entry *parent;
	int cpu, i;

	if (!game || !early)
		return -EINVAL;
	memset(mgq_khz, 0, sizeof(mgq_khz));
	for_each_possible_cpu(cpu) {
		mgq_khz[MGQ_MAX][cpu] = FREQ_QOS_MAX_DEFAULT_VALUE;
		mgq_khz[MGQ_CHTB_MAX][cpu] = FREQ_QOS_MAX_DEFAULT_VALUE;
	}
	mgq_disabled = false;
	for (i = 0; i < ARRAY_SIZE(mgq_names); i++) {
		parent = (i >= MGQ_EDB_MIN && i < MGQ_DISABLE) ? early : game;
		mgq_entries[i] = proc_create_data(mgq_names[i], 0660,
						 parent, &mgq_ops, (void *)(unsigned long)i);
		if (!mgq_entries[i])
			goto proc_fail;
		proc_set_user(mgq_entries[i], GLOBAL_ROOT_UID, KGIDT_INIT(1000));
	}
	mutex_lock(&mgq_lock);
	mgq_ready = true;
	mutex_unlock(&mgq_lock);
	return 0;

proc_fail:
	marble_game_qos_exit();
	return -ENOMEM;
}

#endif /* _MARBLE_GAME_QOS_H */
