// SPDX-License-Identifier: GPL-2.0-only
/*
 * Marble task_cpustats (/proc/task_cpustats and /proc/task_info/task_cpustats nodes).
 * Aggregates per-PID/TGID/UID runtime and Marble 4+3+1 cluster energy estimates
 * using real cpufreq_quick_get() and Linux 6.6 Energy Model tables.
 */
#include <linux/cpufreq.h>
#include <linux/cred.h>
#include <linux/energy_model.h>
#include <linux/mutex.h>
#include <linux/percpu.h>
#include <linux/proc_fs.h>
#include <linux/rcupdate.h>
#include <linux/seq_file.h>
#include <linux/slab.h>
#include <linux/spinlock.h>
#include <linux/tracepoint.h>
#include <linux/uaccess.h>
#include "schedinfo_internal.h"

#define TCS_MAX_TASKS	128U
#define TCS_NR_CLUSTERS	3U

struct tcs_entry {
	pid_t pid;
	pid_t tgid;
	uid_t uid;
	char comm[TASK_COMM_LEN];
	u64 run_ns[TCS_NR_CLUSTERS];
	u64 energy_uw_ms;
	u64 total_ns;
	bool used;
};

struct tcs_freq_cache {
	struct em_perf_table *tbl;
	unsigned int freq_khz;
	unsigned long power;
};

static DEFINE_RAW_SPINLOCK(tcs_lock);
static DEFINE_MUTEX(tcs_ctrl_lock);
static DEFINE_PER_CPU(struct tcs_freq_cache, tcs_fcache);
static DEFINE_PER_CPU(unsigned int, tcs_cur_freq_khz);
static struct tracepoint *tcs_tp_cpu_freq;
static bool tcs_freq_hooked;
static struct tcs_entry tcs_table[TCS_MAX_TASKS];
static u64 tcs_cluster_ns[TCS_NR_CLUSTERS];
static u64 tcs_cluster_energy[TCS_NR_CLUSTERS];
static bool tcs_enabled;
static struct proc_dir_entry *tcs_root_entry;
static struct proc_dir_entry *tcs_dir;
static struct proc_dir_entry *tcs_entries[3];

enum tcs_node {
	TCS_ENABLE = 0,
	TCS_SGEINFO,
	TCS_SGEFREQINFO,
	TCS_DUMP,
};

static unsigned int tcs_cpu_cluster(int cpu)
{
	/* Marble SM7475 4+3+1: 0-3 Silver (0), 4-6 Gold (1), 7 Prime (2). */
	if (cpu <= 3)
		return 0;
	if (cpu <= 6)
		return 1;
	return 2;
}

static unsigned long tcs_cpu_power_uw(int cpu, unsigned int freq_khz)
{
	struct tcs_freq_cache *fc;
	struct em_perf_domain *pd;
	struct em_perf_table *tbl;
	unsigned long power = 0;
	bool use_cache = (cpu == raw_smp_processor_id());
	int i;

	if (!freq_khz)
		return 0;
	pd = em_cpu_get(cpu);
	if (!pd)
		return 0;
	rcu_read_lock();
	tbl = rcu_dereference(pd->em_table);
	if (tbl) {
		if (use_cache) {
			fc = this_cpu_ptr(&tcs_fcache);
			if (fc->freq_khz == freq_khz && fc->tbl == tbl) {
				power = fc->power;
				rcu_read_unlock();
				return power;
			}
		}
		for (i = 0; i < pd->nr_perf_states; i++) {
			power = tbl->state[i].power;
			if (tbl->state[i].frequency >= freq_khz)
				break;
		}
		if (use_cache) {
			fc = this_cpu_ptr(&tcs_fcache);
			fc->tbl = tbl;
			fc->freq_khz = freq_khz;
			fc->power = power;
		}
	}
	rcu_read_unlock();
	return power;
}

static void tcs_on_cpu_freq(void *unused, unsigned int frequency,
			    unsigned int cpu_id)
{
	if (cpu_id < nr_cpu_ids)
		WRITE_ONCE(per_cpu(tcs_cur_freq_khz, cpu_id), frequency);
}

static void tcs_find_freq_tp(struct tracepoint *tp, void *priv)
{
	if (tp->name && strcmp(tp->name, "cpu_frequency") == 0)
		*(struct tracepoint **)priv = tp;
}

void si_task_cpustats_on_runtime(struct task_struct *tsk, u64 runtime)
{
	int cpu;
	unsigned int clus, freq_khz;
	unsigned long power, flags;
	u64 e_delta;
	struct tcs_entry *slot = NULL, *min_slot = NULL;
	pid_t pid;
	uid_t uid;
	int i;

	if (!READ_ONCE(tcs_enabled) || !tsk || !runtime)
		return;
	cpu = task_cpu(tsk);
	if (cpu < 0 || cpu >= nr_cpu_ids)
		return;
	clus = tcs_cpu_cluster(cpu);
	freq_khz = READ_ONCE(per_cpu(tcs_cur_freq_khz, cpu));
	power = tcs_cpu_power_uw(cpu, freq_khz);
	e_delta = div_u64(power * runtime, NSEC_PER_MSEC);
	pid = tsk->pid;
	rcu_read_lock();
	uid = __kuid_val(task_uid(tsk));
	rcu_read_unlock();

	if (!raw_spin_trylock_irqsave(&tcs_lock, flags))
		return;
	tcs_cluster_ns[clus] += runtime;
	tcs_cluster_energy[clus] += e_delta;
	for (i = 0; i < TCS_MAX_TASKS; i++) {
		struct tcs_entry *e = &tcs_table[i];

		if (e->used && e->pid == pid) {
			slot = e;
			break;
		}
		if (!slot && !e->used)
			slot = e;
		if (!min_slot || e->total_ns < min_slot->total_ns)
			min_slot = e;
	}
	if (!slot)
		slot = min_slot;
	if (!slot->used || slot->pid != pid) {
		memset(slot, 0, sizeof(*slot));
		slot->used = true;
		slot->pid = pid;
		slot->tgid = tsk->tgid;
		slot->uid = uid;
		memcpy(slot->comm, tsk->comm, TASK_COMM_LEN);
		slot->comm[TASK_COMM_LEN - 1] = '\0';
	}
	slot->run_ns[clus] += runtime;
	slot->total_ns += runtime;
	slot->energy_uw_ms += e_delta;
	raw_spin_unlock_irqrestore(&tcs_lock, flags);
}

static int tcs_show(struct seq_file *m, void *unused)
{
	enum tcs_node node = (unsigned long)m->private;
	unsigned long flags;
	struct tcs_entry *snap;
	u64 c_ns[TCS_NR_CLUSTERS], c_e[TCS_NR_CLUSTERS];
	int i;

	if (!si_privileged())
		return -EPERM;
	if (node == TCS_ENABLE) {
		seq_printf(m, "%u\n", READ_ONCE(tcs_enabled));
		return 0;
	}
	snap = kvmalloc(sizeof(tcs_table), GFP_KERNEL);
	if (!snap)
		return -ENOMEM;
	raw_spin_lock_irqsave(&tcs_lock, flags);
	memcpy(snap, tcs_table, sizeof(tcs_table));
	memcpy(c_ns, tcs_cluster_ns, sizeof(c_ns));
	memcpy(c_e, tcs_cluster_energy, sizeof(c_e));
	raw_spin_unlock_irqrestore(&tcs_lock, flags);

	if (node == TCS_SGEINFO) {
		for (i = 0; i < TCS_NR_CLUSTERS; i++)
			seq_printf(m, "cluster=%d run_ms=%llu energy_uw_ms=%llu\n",
				   i, div_u64(c_ns[i], NSEC_PER_MSEC), c_e[i]);
	} else if (node == TCS_SGEFREQINFO) {
		cpumask_t seen;
		int cpu;

		cpumask_clear(&seen);
		for_each_online_cpu(cpu) {
			struct cpufreq_policy *pol;

			if (cpumask_test_cpu(cpu, &seen))
				continue;
			pol = cpufreq_cpu_get(cpu);
			if (!pol)
				continue;
			cpumask_or(&seen, &seen, pol->related_cpus);
			seq_printf(m, "cpus=%*pbl cur_khz=%u max_khz=%u\n",
				   cpumask_pr_args(pol->related_cpus), pol->cur, pol->max);
			cpufreq_cpu_put(pol);
		}
	} else {
		for (i = 0; i < TCS_MAX_TASKS; i++) {
			const struct tcs_entry *e = &snap[i];

			if (!e->used)
				continue;
			seq_printf(m, "%d\t%d\t%u\t%s\t%llu\t%llu\t%llu\t%llu\n",
				   e->pid, e->tgid, e->uid, e->comm,
				   div_u64(e->run_ns[0], NSEC_PER_MSEC),
				   div_u64(e->run_ns[1], NSEC_PER_MSEC),
				   div_u64(e->run_ns[2], NSEC_PER_MSEC),
				   e->energy_uw_ms);
		}
	}
	kvfree(snap);
	return 0;
}

static int tcs_open(struct inode *inode, struct file *file)
{
	return single_open(file, tcs_show, pde_data(inode));
}

static ssize_t tcs_write(struct file *f, const char __user *buf, size_t n, loff_t *pos)
{
	enum tcs_node node = (unsigned long)pde_data(file_inode(f));
	char text[16];
	unsigned int val;
	unsigned long flags;

	if (!si_privileged() || node != TCS_ENABLE)
		return -EPERM;
	if (!n || n >= sizeof(text))
		return -EINVAL;
	if (copy_from_user(text, buf, n))
		return -EFAULT;
	if (memchr(text, 0, n))
		return -EINVAL;
	text[n] = '\0';
	if (kstrtouint(strim(text), 10, &val) || val > 1)
		return -EINVAL;
	mutex_lock(&tcs_ctrl_lock);
	if (val) {
		if (!tcs_freq_hooked && tcs_tp_cpu_freq) {
			int cpu;

			for_each_possible_cpu(cpu)
				WRITE_ONCE(per_cpu(tcs_cur_freq_khz, cpu), 0);
			if (!tracepoint_probe_register(tcs_tp_cpu_freq,
						       tcs_on_cpu_freq, NULL)) {
				tcs_freq_hooked = true;
				for_each_possible_cpu(cpu) {
					unsigned int freq = cpufreq_quick_get(cpu);

					if (freq)
						cmpxchg(&per_cpu(tcs_cur_freq_khz, cpu), 0, freq);
				}
			}
		}
		raw_spin_lock_irqsave(&tcs_lock, flags);
		WRITE_ONCE(tcs_enabled, true);
		raw_spin_unlock_irqrestore(&tcs_lock, flags);
	} else {
		raw_spin_lock_irqsave(&tcs_lock, flags);
		WRITE_ONCE(tcs_enabled, false);
		memset(tcs_table, 0, sizeof(tcs_table));
		memset(tcs_cluster_ns, 0, sizeof(tcs_cluster_ns));
		memset(tcs_cluster_energy, 0, sizeof(tcs_cluster_energy));
		raw_spin_unlock_irqrestore(&tcs_lock, flags);
		if (tcs_freq_hooked && tcs_tp_cpu_freq) {
			tracepoint_probe_unregister(tcs_tp_cpu_freq,
						    tcs_on_cpu_freq, NULL);
			tracepoint_synchronize_unregister();
			tcs_freq_hooked = false;
		}
	}
	mutex_unlock(&tcs_ctrl_lock);
	return n;
}

static const struct proc_ops tcs_ops = {
	.proc_open = tcs_open,
	.proc_read = seq_read,
	.proc_write = tcs_write,
	.proc_lseek = seq_lseek,
	.proc_release = single_release,
};

int si_task_cpustats_init(void)
{
	static const char * const names[3] = {
		[TCS_ENABLE] = "task_cpustats_enable",
		[TCS_SGEINFO] = "sgeinfo",
		[TCS_SGEFREQINFO] = "sgefreqinfo",
	};
	unsigned long i;

	for_each_kernel_tracepoint(tcs_find_freq_tp, &tcs_tp_cpu_freq);

	/* Keep the supplemental sampler separate from sched-walt's native /proc/task_cpustats. */
	tcs_dir = proc_mkdir("oplus_task_cpustats", NULL);
	if (!tcs_dir)
		return -ENOMEM;
	tcs_root_entry = proc_create_data("task_cpustats", 0440, tcs_dir,
					  &tcs_ops, (void *)TCS_DUMP);
	if (!tcs_root_entry) {
		si_task_cpustats_exit();
		return -ENOMEM;
	}
	proc_set_user(tcs_root_entry, GLOBAL_ROOT_UID, KGIDT_INIT(1000));
	for (i = 0; i < ARRAY_SIZE(names); i++) {
		tcs_entries[i] = proc_create_data(names[i],
						  i == TCS_ENABLE ? 0660 : 0440,
						  tcs_dir, &tcs_ops, (void *)i);
		if (!tcs_entries[i]) {
			si_task_cpustats_exit();
			return -ENOMEM;
		}
		proc_set_user(tcs_entries[i], GLOBAL_ROOT_UID, KGIDT_INIT(1000));
	}
	return 0;
}

void si_task_cpustats_exit(void)
{
	int i;

	WRITE_ONCE(tcs_enabled, false);
	for (i = ARRAY_SIZE(tcs_entries) - 1; i >= 0; i--) {
		proc_remove(tcs_entries[i]);
		tcs_entries[i] = NULL;
	}
	proc_remove(tcs_root_entry);
	tcs_root_entry = NULL;
	proc_remove(tcs_dir);
	tcs_dir = NULL;
	mutex_lock(&tcs_ctrl_lock);
	if (tcs_freq_hooked && tcs_tp_cpu_freq) {
		tracepoint_probe_unregister(tcs_tp_cpu_freq, tcs_on_cpu_freq, NULL);
		tracepoint_synchronize_unregister();
		tcs_freq_hooked = false;
	}
	mutex_unlock(&tcs_ctrl_lock);
}
