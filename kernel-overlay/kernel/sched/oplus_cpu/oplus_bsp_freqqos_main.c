// SPDX-License-Identifier: GPL-2.0-only
/*
 * Marble freqqos_monitor (/proc/oplus_freqreq_monitor nodes).
 * Moved cleanly from marble_game_qos.h so oplus_bsp_freqqos.ko owns FreqQoS
 * observation, arbitration, and OMRG coordination without duplicate procfs.
 */
#include <linux/cpu.h>
#include <linux/cpufreq.h>
#include <linux/irq_work.h>
#include <linux/preempt.h>
#include <linux/cred.h>
#include <linux/kallsyms.h>
#include <linux/ktime.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/pm_qos.h>
#include <linux/proc_fs.h>
#include <linux/seq_file.h>
#include <linux/slab.h>
#include <linux/stacktrace.h>
#include <linux/uaccess.h>
#include <linux/workqueue.h>
#include <trace/hooks/power.h>
#include "freqqos_internal.h"

enum mfqm_file {
	MFQM_THRESHOLD = 0,
	MFQM_ENABLE,
	MFQM_DEBUG,
	MFQM_DUMP_ENABLE,
	MFQM_DUMP,
};

static const char * const mfqm_names[] = {
	[MFQM_THRESHOLD] = "freq_threshold",
	[MFQM_ENABLE] = "fqm_enable",
	[MFQM_DEBUG] = "fqm_debug",
	[MFQM_DUMP_ENABLE] = "fqm_dump_enable",
	[MFQM_DUMP] = "fqm_dump",
};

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
static const char * const mfqm_op_names[] = { "add", "update", "remove" };

struct mfqm_sample {
	u64 timestamp;
	struct timespec64 utc;
	unsigned long stack[4];
	char comm[TASK_COMM_LEN];
	u32 id, cluster, clusters, lo, hi, largest_min, smallest_max;
	pid_t pid;
	enum mfqm_op op;
};

static DEFINE_MUTEX(mfqm_ctrl_lock);
static DEFINE_RAW_SPINLOCK(mfqm_lock);
static struct mfqm_domain mfqm_domains[NR_CPUS];
static struct mfqm_request mfqm_live[256];
static struct mfqm_sample mfqm_ring[128];
static unsigned int mfqm_head, mfqm_count, mfqm_serial;
static bool mfqm_enabled, mfqm_debug, mfqm_dump_enabled, mfqm_registered;
static struct proc_dir_entry *mfqm_dir;
static struct proc_dir_entry *mfqm_entries[ARRAY_SIZE(mfqm_names)];

bool fqm_privileged(void)
{
	return uid_eq(current_uid(), GLOBAL_ROOT_UID) ||
	       uid_eq(current_uid(), KUIDT_INIT(1000));
}

static int mfqm_policy(struct notifier_block *nb, unsigned long event, void *data)
{
	struct cpufreq_policy *p = data;
	unsigned int cpu;
	struct mfqm_domain *domain;
	unsigned long flags;
	int i;

	if (!p || cpumask_empty(p->related_cpus))
		return NOTIFY_DONE;
	cpu = cpumask_first(p->related_cpus);
	if (cpu >= nr_cpu_ids)
		return NOTIFY_DONE;
	/* Removing a vote invokes the monitor hooks: never hold mfqm_lock here. */
	if (event == CPUFREQ_REMOVE_POLICY)
		freqqos_arbiter_remove_policy(p);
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

	if (!READ_ONCE(mfqm_enabled) || !req)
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
	if (!r->key || op == MFQM_ADD) {
		*r = (struct mfqm_request) {
			.key = req, .cpu = cpu, .id = ++mfqm_serial,
			.minimum = minimum, .peak = (u32)value,
		};
	} else if (op == MFQM_UPDATE && r->value == (u32)value) {
		goto out;
	}
	r->pid = current->pid;
	r->since = ktime_get_boottime_ns();
	r->warned = false;
	r->value = (u32)value;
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
			.lo = minimum ? (u32)value : 0, .hi = minimum ? 0 : (u32)value,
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
	if (debug && !in_atomic() && !irqs_disabled())
		pr_info_ratelimited("fqm: %s cpu%u %s=%d pid=%d\n", mfqm_op_names[op],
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
	if (req)
		mfqm_record(req, req->pnode.prio, MFQM_REMOVE);
}

static void mfqm_check(struct work_struct *work);
static DECLARE_DEFERRABLE_WORK(mfqm_watchdog, mfqm_check);

struct mfqm_stale_warn {
	unsigned int cpu;
	u32 value;
	pid_t pid;
};

static void mfqm_check(struct work_struct *work)
{
	struct mfqm_stale_warn stale[16];
	struct mfqm_request *r;
	unsigned long flags;
	unsigned int n, j;
	bool rearm = false;
	u64 now;
	int i = 0;

	do {
		n = 0;
		raw_spin_lock_irqsave(&mfqm_lock, flags);
		now = ktime_get_boottime_ns();
		for (; mfqm_enabled && i < ARRAY_SIZE(mfqm_live) && n < ARRAY_SIZE(stale); i++) {
			r = &mfqm_live[i];
			if (!r->key || !r->minimum || r->warned || now < r->since ||
			    now - r->since < 180ULL * NSEC_PER_SEC ||
			    r->value <= mfqm_domains[r->cpu].threshold)
				continue;
			r->warned = true;
			stale[n++] = (struct mfqm_stale_warn){
				.cpu = r->cpu,
				.value = r->value,
				.pid = r->pid,
			};
		}
		rearm = mfqm_enabled;
		raw_spin_unlock_irqrestore(&mfqm_lock, flags);

		for (j = 0; j < n; j++)
			pr_warn_ratelimited("fqm: stale cpu%u min=%u pid=%d\n",
					    stale[j].cpu, stale[j].value, stale[j].pid);
	} while (n == ARRAY_SIZE(stale));

	if (rearm)
		queue_delayed_work(system_power_efficient_wq, &mfqm_watchdog, 30 * HZ);
}

static int mfqm_dump(struct seq_file *m)
{
	struct mfqm_sample *copy, *s;
	unsigned int i, j, count, start;
	char *symbol;
	unsigned long flags;

	if (!READ_ONCE(mfqm_dump_enabled))
		return 0;
	copy = kvmalloc(sizeof(mfqm_ring), GFP_KERNEL);
	if (!copy)
		return -ENOMEM;
	symbol = kmalloc(KSYM_SYMBOL_LEN, GFP_KERNEL);
	if (!symbol) {
		kvfree(copy);
		return -ENOMEM;
	}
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
			   &s->utc.tv_sec, s->utc.tv_nsec / NSEC_PER_MSEC, mfqm_op_names[s->op]);
		for (j = 0; j < ARRAY_SIZE(s->stack) && s->stack[j]; j++) {
			sprint_symbol_no_offset(symbol, s->stack[j]);
			if (strncmp(symbol, "0x", 2))
				seq_printf(m, "<-%s", symbol);
		}
		seq_putc(m, '\n');
	}
	kfree(symbol);
	kvfree(copy);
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

static void mfqm_switch(enum mfqm_file file, bool on)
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
			queue_delayed_work(system_power_efficient_wq, &mfqm_watchdog, 30 * HZ);
		else
			cancel_delayed_work_sync(&mfqm_watchdog);
	}
}

static int mfqm_show(struct seq_file *m, void *unused)
{
	enum mfqm_file file = (unsigned long)m->private;
	unsigned long flags;
	int cpu;

	if (!fqm_privileged())
		return -EPERM;
	if (file == MFQM_DUMP)
		return mfqm_dump(m);
	mutex_lock(&mfqm_ctrl_lock);
	switch (file) {
	case MFQM_ENABLE:
	case MFQM_DEBUG:
		seq_printf(m, "enabled=%d\n",
			   file == MFQM_ENABLE ? mfqm_enabled : mfqm_debug);
		break;
	case MFQM_DUMP_ENABLE:
		seq_printf(m, "%d\n", mfqm_dump_enabled);
		break;
	case MFQM_THRESHOLD: {
		u32 thresh[NR_CPUS];
		unsigned int nr_t = 0, idx;

		raw_spin_lock_irqsave(&mfqm_lock, flags);
		for_each_possible_cpu(cpu)
			if (mfqm_domains[cpu].key && nr_t < ARRAY_SIZE(thresh))
				thresh[nr_t++] = mfqm_domains[cpu].threshold;
		raw_spin_unlock_irqrestore(&mfqm_lock, flags);
		for (idx = 0; idx < nr_t; idx++)
			seq_printf(m, "%u ", thresh[idx]);
		seq_putc(m, '\n');
		break;
	}
	default:
		break;
	}
	mutex_unlock(&mfqm_ctrl_lock);
	return 0;
}

static int mfqm_open(struct inode *inode, struct file *file)
{
	return single_open(file, mfqm_show, pde_data(inode));
}

static ssize_t mfqm_write(struct file *f, const char __user *buf, size_t count, loff_t *pos)
{
	enum mfqm_file file = (unsigned long)pde_data(file_inode(f));
	char data[128], *text;
	unsigned int value;
	int ret = 0;

	if (!fqm_privileged() || file == MFQM_DUMP)
		return -EPERM;
	if (!count || count >= sizeof(data))
		return -EINVAL;
	if (copy_from_user(data, buf, count))
		return -EFAULT;
	if (memchr(data, '\0', count))
		return -EINVAL;
	data[count] = '\0';
	text = strim(data);
	mutex_lock(&mfqm_ctrl_lock);
	if (file == MFQM_THRESHOLD) {
		ret = mfqm_set_threshold(text);
	} else if (kstrtouint(text, 10, &value) || value > 1) {
		ret = -EINVAL;
	} else {
		mfqm_switch(file, value);
	}
	mutex_unlock(&mfqm_ctrl_lock);
	return ret ? ret : count;
}

static const struct proc_ops mfqm_ops = {
	.proc_open = mfqm_open,
	.proc_read = seq_read,
	.proc_lseek = seq_lseek,
	.proc_write = mfqm_write,
	.proc_release = single_release,
};

static void freqqos_cleanup(void)
{
	int i;

	freqqos_omrg_exit();
	freqqos_arbiter_exit();
	for (i = ARRAY_SIZE(mfqm_entries) - 1; i >= 0; i--) {
		proc_remove(mfqm_entries[i]);
		mfqm_entries[i] = NULL;
	}
	proc_remove(mfqm_dir);
	mfqm_dir = NULL;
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

static int __init freqqos_init(void)
{
	int i, ret;

	memset(mfqm_domains, 0, sizeof(mfqm_domains));
	ret = cpufreq_register_notifier(&mfqm_nb, CPUFREQ_POLICY_NOTIFIER);
	if (ret)
		return ret;
	mfqm_seed();
	ret = register_trace_android_vh_freq_qos_add_request(mfqm_add, NULL);
	if (ret)
		goto err_nb;
	ret = register_trace_android_vh_freq_qos_update_request(mfqm_update, NULL);
	if (ret)
		goto err_add;
	ret = register_trace_android_vh_freq_qos_remove_request(mfqm_remove, NULL);
	if (ret)
		goto err_upd;
	mfqm_registered = true;

	mfqm_dir = proc_mkdir("oplus_freqreq_monitor", NULL);
	if (!mfqm_dir) {
		ret = -ENOMEM;
		goto err_cleanup;
	}
	for (i = 0; i < ARRAY_SIZE(mfqm_names); i++) {
		mfqm_entries[i] = proc_create_data(mfqm_names[i],
						   i == MFQM_DUMP ? 0440 : 0660,
						   mfqm_dir, &mfqm_ops,
						   (void *)(unsigned long)i);
		if (!mfqm_entries[i]) {
			ret = -ENOMEM;
			goto err_cleanup;
		}
		proc_set_user(mfqm_entries[i], GLOBAL_ROOT_UID, KGIDT_INIT(1000));
	}
	ret = freqqos_arbiter_init();
	if (ret)
		goto err_cleanup;
	ret = freqqos_omrg_init();
	if (ret)
		goto err_cleanup;
	return 0;

err_cleanup:
	freqqos_cleanup();
	return ret;
err_upd:
	unregister_trace_android_vh_freq_qos_update_request(mfqm_update, NULL);
err_add:
	unregister_trace_android_vh_freq_qos_add_request(mfqm_add, NULL);
	tracepoint_synchronize_unregister();
err_nb:
	cpufreq_unregister_notifier(&mfqm_nb, CPUFREQ_POLICY_NOTIFIER);
	return ret;
}

module_init(freqqos_init);
module_exit(freqqos_cleanup);
MODULE_SOFTDEP("pre: sched-walt");
MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("Marble ColorOS FreqQoS monitor, safe arbiter, and OMRG coordination");
