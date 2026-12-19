/* SPDX-License-Identifier: GPL-2.0-only */
/* OPlus game_opt/cpufreq_limits and freqqos_monitor ABI for Marble. */
#ifndef _MARBLE_GAME_QOS_H
#define _MARBLE_GAME_QOS_H

#include <linux/cpu.h>
#include <linux/cpufreq.h>
#include <linux/cred.h>
#include <linux/kallsyms.h>
#include <linux/mutex.h>
#include <linux/pm_qos.h>
#include <linux/proc_fs.h>
#include <linux/seq_file.h>
#include <linux/slab.h>
#include <linux/stacktrace.h>
#include <linux/topology.h>
#include <linux/uaccess.h>
#include <linux/workqueue.h>
#include <trace/hooks/power.h>

enum mgq_file {
	MGQ_MIN, MGQ_MAX, MGQ_CHTB_MIN, MGQ_CHTB_MAX,
	MGQ_EDB_MIN, MGQ_EDB_MAX, MGQ_FST_MIN, MGQ_FST_MAX,
	MGQ_FLT_MIN, MGQ_FLT_MAX, MGQ_DISABLE,
	MFQM_THRESHOLD, MFQM_ENABLE, MFQM_DEBUG, MFQM_DUMP_ENABLE, MFQM_DUMP,
};

static const char * const mgq_names[] = {
	[MGQ_MIN] = "cpu_min_freq", [MGQ_MAX] = "cpu_max_freq",
	[MGQ_CHTB_MIN] = "chtb_cpu_min_freq", [MGQ_CHTB_MAX] = "chtb_cpu_max_freq",
	[MGQ_EDB_MIN] = "edb_cpu_min_freq", [MGQ_EDB_MAX] = "edb_cpu_max_freq",
	[MGQ_FST_MIN] = "fst_cpu_min_freq", [MGQ_FST_MAX] = "fst_cpu_max_freq",
	[MGQ_FLT_MIN] = "flt_cpu_min_freq", [MGQ_FLT_MAX] = "flt_cpu_max_freq",
	[MGQ_DISABLE] = "disable_cpufreq_limit",
	[MFQM_THRESHOLD] = "freq_threshold", [MFQM_ENABLE] = "fqm_enable",
	[MFQM_DEBUG] = "fqm_debug", [MFQM_DUMP_ENABLE] = "fqm_dump_enable",
	[MFQM_DUMP] = "fqm_dump",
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

/* The power hooks also cover dev_pm_qos. Match only constraint identities
 * published by CPUFreq; never cast an arbitrary constraints object to policy.
 * Neither the monitor nor its watchdog owns or dereferences a saved request.
 */
struct mfqm_domain {
	const struct freq_constraints *key;
	cpumask_t related;
	unsigned int threshold;
};

struct mfqm_request {
	const struct freq_qos_request *key;
	u64 since;
	u32 id, cpu, value, peak;
	pid_t pid;
	bool minimum, warned;
};

enum mfqm_op { MFQM_ADD, MFQM_UPDATE, MFQM_REMOVE };
static const char * const mfqm_ops[] = { "add", "update", "remove" };

struct mfqm_sample {
	u64 timestamp;
	struct timespec64 utc;
	unsigned long stack[4];
	char comm[TASK_COMM_LEN];
	u32 id, cluster, clusters, lo, hi, largest_min, smallest_max;
	pid_t pid;
	enum mfqm_op op;
};

static DEFINE_RAW_SPINLOCK(mfqm_lock);
static struct mfqm_domain mfqm_domains[NR_CPUS];
static struct mfqm_request mfqm_live[256];
static struct mfqm_sample mfqm_ring[128];
static unsigned int mfqm_head, mfqm_count, mfqm_serial;
static bool mfqm_enabled, mfqm_debug, mfqm_dump_enabled;

static int mfqm_policy(struct notifier_block *nb, unsigned long event, void *data)
{
	struct cpufreq_policy *p = data;
	unsigned int cpu = cpumask_first(p->related_cpus);
	struct mfqm_domain *domain;
	unsigned long flags;
	int i;

	if (cpu >= nr_cpu_ids)
		return NOTIFY_DONE;
	domain = &mfqm_domains[cpu];
	raw_spin_lock_irqsave(&mfqm_lock, flags);
	if (event == CPUFREQ_CREATE_POLICY) {
		domain->key = &p->constraints;
		cpumask_copy(&domain->related, p->related_cpus);
		domain->threshold = p->cpuinfo.max_freq;
	} else if (event == CPUFREQ_REMOVE_POLICY && domain->key == &p->constraints) {
		domain->key = NULL;
		for (i = 0; i < ARRAY_SIZE(mfqm_live); i++)
			if (mfqm_live[i].cpu == cpu)
				mfqm_live[i].key = NULL;
	}
	raw_spin_unlock_irqrestore(&mfqm_lock, flags);
	return NOTIFY_OK;
}

static struct notifier_block mfqm_nb = { .notifier_call = mfqm_policy };

static void mfqm_seed(void)
{
	struct cpufreq_policy *p;
	int cpu;

	cpus_read_lock();
	for_each_online_cpu(cpu) {
		p = cpufreq_cpu_get(cpu);
		if (!p)
			continue;
		down_read(&p->rwsem);
		if (cpu == cpumask_first(p->cpus))
			mfqm_policy(&mfqm_nb, CPUFREQ_CREATE_POLICY, p);
		up_read(&p->rwsem);
		cpufreq_cpu_put(p);
	}
	cpus_read_unlock();
}

static void mfqm_record(struct freq_qos_request *req, int value, enum mfqm_op op)
{
	struct mfqm_request *r = NULL;
	struct mfqm_sample *s;
	unsigned int cpu, i, cluster = 0, clusters = 0;
	unsigned long flags;
	bool minimum, debug;

	if (!READ_ONCE(mfqm_enabled))
		return;
	minimum = req->type == FREQ_QOS_MIN;
	if (value == PM_QOS_DEFAULT_VALUE)
		value = minimum ? FREQ_QOS_MIN_DEFAULT_VALUE : FREQ_QOS_MAX_DEFAULT_VALUE;
	raw_spin_lock_irqsave(&mfqm_lock, flags);
	if (!mfqm_enabled)
		goto out;
	cpu = nr_cpu_ids;
	for_each_possible_cpu(i) {
		if (!mfqm_domains[i].key)
			continue;
		if (mfqm_domains[i].key == req->qos) {
			cpu = i;
			cluster = clusters;
		}
		clusters++;
	}
	if (cpu == nr_cpu_ids)
		goto out;
	for (i = 0; i < ARRAY_SIZE(mfqm_live); i++) {
		if (mfqm_live[i].key == req) {
			r = &mfqm_live[i];
			break;
		}
		if (!r && !mfqm_live[i].key)
			r = &mfqm_live[i];
	}
	if (!r)
		goto out;
	/* UPDATE can be the first sighting of a request predating enable. */
	if (!r->key || op == MFQM_ADD) {
		*r = (struct mfqm_request) {
			.key = req, .cpu = cpu, .id = ++mfqm_serial,
			.minimum = minimum, .peak = value,
		};
	} else if (op == MFQM_UPDATE && r->value == value) {
		goto out;
	}
	r->pid = current->pid;
	r->since = ktime_get_boottime_ns();
	r->warned = false;
	r->value = value;
	r->peak = minimum ? max(r->peak, r->value) : min(r->peak, r->value);
	if (op == MFQM_REMOVE)
		r->key = NULL;
	debug = mfqm_debug;
	if (mfqm_dump_enabled) {
		s = &mfqm_ring[mfqm_head];
		mfqm_head = (mfqm_head + 1) % ARRAY_SIZE(mfqm_ring);
		if (mfqm_count < ARRAY_SIZE(mfqm_ring))
			mfqm_count++;
		*s = (struct mfqm_sample) {
			.timestamp = div_u64(r->since, NSEC_PER_MSEC),
			.id = r->id, .pid = r->pid, .op = op,
			.cluster = cluster, .clusters = clusters,
			.lo = minimum ? value : 0, .hi = minimum ? 0 : value,
			.largest_min = minimum ? r->peak : 0,
			.smallest_max = minimum ? 0 : r->peak,
		};
		ktime_get_real_ts64(&s->utc);
		memcpy(s->comm, current->comm, TASK_COMM_LEN);
		s->comm[TASK_COMM_LEN - 1] = '\0';
#ifdef CONFIG_STACKTRACE
		stack_trace_save(s->stack, ARRAY_SIZE(s->stack), 3);
#endif
	}
	raw_spin_unlock_irqrestore(&mfqm_lock, flags);
	if (debug)
		pr_info_ratelimited("fqm: %s cpu%u %s=%d pid=%d\n", mfqm_ops[op],
				    cpu, minimum ? "min" : "max", value, current->pid);
	return;
out:
	raw_spin_unlock_irqrestore(&mfqm_lock, flags);
}

static void mfqm_add(void *unused, struct freq_constraints *qos,
		     struct freq_qos_request *req, enum freq_qos_req_type type,
		     int value, int ret)
{
	if (ret >= 0)
		mfqm_record(req, value, MFQM_ADD);
}

static void mfqm_update(void *unused, struct freq_qos_request *req, int value)
{
	mfqm_record(req, value, MFQM_UPDATE);
}

static void mfqm_remove(void *unused, struct freq_qos_request *req)
{
	mfqm_record(req, req->pnode.prio, MFQM_REMOVE);
}

/* Report stale third-party floors, never reset them. Game-owned requests
 * have a separate, much shorter deadline regardless of monitor settings.
 */
static void mfqm_check(struct work_struct *work);
static DECLARE_DELAYED_WORK(mfqm_watchdog, mfqm_check);

static void mfqm_check(struct work_struct *work)
{
	struct mfqm_request *r;
	unsigned long flags;
	u64 now;
	int i;

	raw_spin_lock_irqsave(&mfqm_lock, flags);
	now = ktime_get_boottime_ns();
	for (i = 0; mfqm_enabled && i < ARRAY_SIZE(mfqm_live); i++) {
		r = &mfqm_live[i];
		if (!r->key || !r->minimum || r->warned || now < r->since ||
		    now - r->since < 180ULL * NSEC_PER_SEC ||
		    r->value <= mfqm_domains[r->cpu].threshold)
			continue;
		r->warned = true;
		pr_warn_ratelimited("fqm: stale cpu%u min=%u pid=%d\n",
				    r->cpu, r->value, r->pid);
	}
	if (mfqm_enabled)
		schedule_delayed_work(&mfqm_watchdog, 30 * HZ);
	raw_spin_unlock_irqrestore(&mfqm_lock, flags);
}

static int mfqm_dump(struct seq_file *m)
{
	struct mfqm_sample *copy, *s;
	unsigned int i, j, count, start;
	char symbol[KSYM_SYMBOL_LEN];
	unsigned long flags;

	if (!READ_ONCE(mfqm_dump_enabled))
		return 0;
	copy = kvmalloc(sizeof(mfqm_ring), GFP_KERNEL);
	if (!copy)
		return -ENOMEM;
	raw_spin_lock_irqsave(&mfqm_lock, flags);
	count = mfqm_count;
	start = mfqm_head + ARRAY_SIZE(mfqm_ring) - count;
	memcpy(copy, mfqm_ring, sizeof(mfqm_ring));
	raw_spin_unlock_irqrestore(&mfqm_lock, flags);
	seq_printf(m, "cnt, %u\n", count);
	seq_puts(m, "req, index, timestamp, cluster, pid, larget_min, smallest_max, min, max, max_cluster, comm, utc, stack\n");
	for (i = 0; i < count; i++) {
		s = &copy[(start + i) % ARRAY_SIZE(mfqm_ring)];
		for (j = 0; j < TASK_COMM_LEN; j++)
			if (s->comm[j] == ',' || s->comm[j] == '\n' || s->comm[j] == '\r')
				s->comm[j] = '_';
		seq_printf(m, "%u, %u, %llu, %u, %d, %u, %u, %u, %u, %u, %s, %ptTs.%03ld, %s",
			   s->id, i, s->timestamp, s->cluster, s->pid, s->largest_min,
			   s->smallest_max, s->lo, s->hi, s->clusters, s->comm,
			   &s->utc.tv_sec, s->utc.tv_nsec / NSEC_PER_MSEC, mfqm_ops[s->op]);
		for (j = 0; j < ARRAY_SIZE(s->stack) && s->stack[j]; j++) {
			sprint_symbol_no_offset(symbol, s->stack[j]);
			if (strncmp(symbol, "0x", 2))
				seq_printf(m, "<-%s", symbol);
		}
		seq_putc(m, '\n');
	}
	kvfree(copy);
	return 0;
}

/* Validate the entire CPU:value vector before changing any shared policy. */
static int mgq_set_freq(enum mgq_file file, char *text)
{
	unsigned int staged[NR_CPUS], cpu, first, value;
	cpumask_t changed;
	struct mfqm_domain *d;
	char *pair, *id;
	unsigned long flags;

	cpumask_clear(&changed);
	while ((pair = strsep(&text, " \t\n"))) {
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
		raw_spin_lock_irqsave(&mfqm_lock, flags);
		for_each_possible_cpu(first) {
			d = &mfqm_domains[first];
			if (d->key && cpumask_test_cpu(cpu, &d->related))
				break;
		}
		if (first >= nr_cpu_ids) {
			raw_spin_unlock_irqrestore(&mfqm_lock, flags);
			return -ENODEV;
		}
		if (cpumask_test_cpu(cpu, &changed) && staged[cpu] != value) {
			raw_spin_unlock_irqrestore(&mfqm_lock, flags);
			return -EINVAL;
		}
		for_each_cpu(cpu, &d->related) {
			cpumask_set_cpu(cpu, &changed);
			staged[cpu] = value;
		}
		raw_spin_unlock_irqrestore(&mfqm_lock, flags);
	}
	if (cpumask_empty(&changed))
		return -EINVAL;
	mgq_release();
	for_each_cpu(cpu, &changed)
		mgq_khz[file][cpu] = staged[cpu];
	return 0;
}

static int mfqm_set_threshold(char *text)
{
	unsigned int values[NR_CPUS], n = 0, nr = 0, cpu;
	unsigned long flags;
	char *arg;

	while ((arg = strsep(&text, " \t\n"))) {
		if (!*arg)
			continue;
		if (n == NR_CPUS || kstrtouint(arg, 10, &values[n]) ||
		    !values[n] || values[n] > S32_MAX)
			return -EINVAL;
		n++;
	}
	raw_spin_lock_irqsave(&mfqm_lock, flags);
	for_each_possible_cpu(cpu)
		if (mfqm_domains[cpu].key)
			nr++;
	if (n && n <= nr) {
		unsigned int i = 0;

		for_each_possible_cpu(cpu)
			if (mfqm_domains[cpu].key && i < n)
				mfqm_domains[cpu].threshold = values[i++];
	}
	raw_spin_unlock_irqrestore(&mfqm_lock, flags);
	return n && n <= nr ? 0 : -EINVAL;
}

static void mfqm_switch(enum mgq_file file, bool on)
{
	unsigned long flags;

	raw_spin_lock_irqsave(&mfqm_lock, flags);
	if (file == MFQM_ENABLE) {
		WRITE_ONCE(mfqm_enabled, on);
		if (!on)
			memset(mfqm_live, 0, sizeof(mfqm_live));
	} else if (file == MFQM_DEBUG) {
		mfqm_debug = on;
	} else {
		WRITE_ONCE(mfqm_dump_enabled, on);
		if (!on)
			mfqm_count = mfqm_head = 0;
	}
	raw_spin_unlock_irqrestore(&mfqm_lock, flags);
	if (file == MFQM_ENABLE) {
		if (on)
			schedule_delayed_work(&mfqm_watchdog, 30 * HZ);
		else
			cancel_delayed_work_sync(&mfqm_watchdog);
	}
}

static bool mgq_privileged(void)
{
	return uid_eq(current_uid(), GLOBAL_ROOT_UID) ||
	       uid_eq(current_uid(), KUIDT_INIT(1000));
}

static ssize_t mgq_write(struct file *f, const char __user *buf, size_t count,
			 loff_t *pos)
{
	enum mgq_file file = (unsigned long)pde_data(file_inode(f));
	char data[512], *text;
	unsigned int value;
	int ret = 0;

	if (!mgq_privileged() || file == MFQM_DUMP)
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
	} else if (file == MFQM_THRESHOLD) {
		ret = mfqm_set_threshold(text);
	} else if (kstrtouint(text, 10, &value) || value > 1) {
		ret = -EINVAL;
	} else if (file == MGQ_DISABLE) {
		mgq_disabled = value;
		if (mgq_disabled)
			mgq_release();
	} else {
		mfqm_switch(file, value);
	}
	mutex_unlock(&mgq_lock);
	return ret ? ret : count;
}

static int mgq_show(struct seq_file *m, void *unused)
{
	enum mgq_file file = (unsigned long)m->private;
	unsigned long flags;
	int cpu;

	if (!mgq_privileged())
		return -EPERM;
	if (file == MFQM_DUMP)
		return mfqm_dump(m);
	mutex_lock(&mgq_lock);
	switch (file) {
	case MGQ_DISABLE:
		seq_printf(m, "%d\n", mgq_disabled);
		break;
	case MFQM_ENABLE:
	case MFQM_DEBUG:
		seq_printf(m, "enabled=%d\n", file == MFQM_ENABLE ? mfqm_enabled : mfqm_debug);
		break;
	case MFQM_DUMP_ENABLE:
		seq_printf(m, "%d\n", mfqm_dump_enabled);
		break;
	case MFQM_THRESHOLD:
		raw_spin_lock_irqsave(&mfqm_lock, flags);
		for_each_possible_cpu(cpu)
			if (mfqm_domains[cpu].key)
				seq_printf(m, "%u ", mfqm_domains[cpu].threshold);
		raw_spin_unlock_irqrestore(&mfqm_lock, flags);
		seq_putc(m, '\n');
		break;
	default:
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

static struct proc_dir_entry *mfqm_dir, *mgq_entries[ARRAY_SIZE(mgq_names)];
static bool mfqm_registered;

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
	proc_remove(mfqm_dir);
	mfqm_dir = NULL;
	marble_game_qos_stop();
	cancel_delayed_work_sync(&mgq_timer);
	mfqm_switch(MFQM_ENABLE, false);
	mfqm_switch(MFQM_DUMP_ENABLE, false);
	if (mfqm_registered) {
		unregister_trace_android_vh_freq_qos_remove_request(mfqm_remove, NULL);
		unregister_trace_android_vh_freq_qos_update_request(mfqm_update, NULL);
		unregister_trace_android_vh_freq_qos_add_request(mfqm_add, NULL);
		tracepoint_synchronize_unregister();
		cpufreq_unregister_notifier(&mfqm_nb, CPUFREQ_POLICY_NOTIFIER);
		mfqm_registered = false;
	}
}

static int __maybe_unused marble_game_qos_init(struct proc_dir_entry *game,
					       struct proc_dir_entry *early)
{
	struct proc_dir_entry *parent;
	int cpu, i, ret;

	if (!game || !early)
		return -EINVAL;
	memset(mgq_khz, 0, sizeof(mgq_khz));
	for_each_possible_cpu(cpu) {
		mgq_khz[MGQ_MAX][cpu] = FREQ_QOS_MAX_DEFAULT_VALUE;
		mgq_khz[MGQ_CHTB_MAX][cpu] = FREQ_QOS_MAX_DEFAULT_VALUE;
	}
	mgq_disabled = false;
	mfqm_debug = false;
	memset(mfqm_domains, 0, sizeof(mfqm_domains));
	ret = cpufreq_register_notifier(&mfqm_nb, CPUFREQ_POLICY_NOTIFIER);
	if (ret)
		return ret;
	mfqm_seed();
	ret = register_trace_android_vh_freq_qos_add_request(mfqm_add, NULL);
	if (ret)
		goto notifier;
	ret = register_trace_android_vh_freq_qos_update_request(mfqm_update, NULL);
	if (ret)
		goto remove_add;
	ret = register_trace_android_vh_freq_qos_remove_request(mfqm_remove, NULL);
	if (ret)
		goto remove_update;
	mfqm_registered = true;
	mfqm_dir = proc_mkdir("oplus_freqreq_monitor", NULL);
	if (!mfqm_dir)
		goto proc_fail;
	for (i = 0; i < ARRAY_SIZE(mgq_names); i++) {
		parent = game;
		if (i >= MFQM_THRESHOLD)
			parent = mfqm_dir;
		else if (i >= MGQ_EDB_MIN && i < MGQ_DISABLE)
			parent = early;
		mgq_entries[i] = proc_create_data(mgq_names[i], i == MFQM_DUMP ? 0440 : 0660,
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
remove_update:
	unregister_trace_android_vh_freq_qos_update_request(mfqm_update, NULL);
remove_add:
	unregister_trace_android_vh_freq_qos_add_request(mfqm_add, NULL);
	tracepoint_synchronize_unregister();
notifier:
	cpufreq_unregister_notifier(&mfqm_nb, CPUFREQ_POLICY_NOTIFIER);
	return ret;
}

#endif /* _MARBLE_GAME_QOS_H */
