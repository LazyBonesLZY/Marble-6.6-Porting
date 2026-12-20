// SPDX-License-Identifier: GPL-2.0-only
/*
 * Marble Midas v2 per-UID / per-CPU / per-cluster energy & time-in-state engine.
 * Hooks exported tracepoint sched_stat_runtime and reads real Marble SM7475
 * 4+3+1 (0-3 / 4-6 / 7) cpufreq OPPs, dev_pm_opp voltages, and EM power states.
 */
#include <linux/cpu.h>
#include <linux/cpufreq.h>
#include <linux/cred.h>
#include <linux/energy_model.h>
#include <linux/hash.h>
#include <linux/math64.h>
#include <linux/percpu.h>
#include <linux/pm_opp.h>
#include <linux/proc_fs.h>
#include <linux/rcupdate.h>
#include <linux/seq_file.h>
#include <linux/slab.h>
#include <linux/spinlock.h>
#include <linux/tracepoint.h>
#include <linux/uaccess.h>
#include <linux/units.h>
#include <trace/events/sched.h>
#include "midas_internal.h"

#define MIDAS_UID_BUCKETS	16U
#define MIDAS_UID_WAYS		8U
#define MIDAS_UID_SLOTS		(MIDAS_UID_BUCKETS * MIDAS_UID_WAYS)

struct midas_uid_stat {
	uid_t uid;
	u64 run_ns[MIDAS_CLUSTER_NR];
	u64 energy_uw_ms;
	u64 total_ns;
	bool used;
};

struct midas_uid_bucket {
	raw_spinlock_t lock;
	struct midas_uid_stat ways[MIDAS_UID_WAYS];
};

struct midas_cpu_stat {
	raw_spinlock_t lock;
	u64 time_in_state_ns[MIDAS_STATE_MAX];
	u64 cluster_ns;
	u64 energy_uw_ms;
	u64 samples;
};

struct midas_freq_cache {
	struct em_perf_table *tbl;
	unsigned int freq_khz;
	unsigned int state;
	unsigned long power;
};

static struct midas_uid_bucket midas_uid_buckets[MIDAS_UID_BUCKETS];
static struct midas_cpu_stat midas_cpus[MIDAS_CPU_MAX];
static DEFINE_PER_CPU(struct midas_freq_cache, midas_fcache);
static DEFINE_PER_CPU(unsigned int, midas_cur_freq_khz);
static struct tracepoint *midas_tp_cpu_freq;
static bool midas_freq_hooked;
static bool midas_enabled = true;
static bool midas_hooked;
static struct proc_dir_entry *midas_cpu_entries[4];

enum midas_cpu_node {
	MIDAS_NODE_ENABLE = 0,
	MIDAS_NODE_STATS,
	MIDAS_NODE_UID_ENERGY,
	MIDAS_NODE_CLUSTER_ENERGY,
};

static unsigned int midas_cpu_to_cluster(int cpu)
{
	/* Marble SM7475 4+3+1: 0-3 Silver (0), 4-6 Gold (1), 7 Prime (2). */
	if (cpu <= 3)
		return 0;
	if (cpu <= 6)
		return 1;
	return 2;
}

static unsigned int midas_freq_to_state_and_power(int cpu, unsigned int freq_khz,
						  unsigned long *power_out)
{
	struct midas_freq_cache *fc;
	struct em_perf_domain *pd;
	struct em_perf_table *tbl;
	unsigned int state = 0;
	unsigned long power = 0;
	bool use_cache = (cpu == raw_smp_processor_id());
	int i;

	pd = em_cpu_get(cpu);
	if (!pd || !freq_khz) {
		*power_out = 0;
		return 0;
	}
	rcu_read_lock();
	tbl = rcu_dereference(pd->em_table);
	if (tbl) {
		if (use_cache) {
			fc = this_cpu_ptr(&midas_fcache);
			if (fc->freq_khz == freq_khz && fc->tbl == tbl) {
				state = fc->state;
				power = fc->power;
				rcu_read_unlock();
				*power_out = power;
				return state;
			}
		}
		for (i = 0; i < pd->nr_perf_states && i < MIDAS_STATE_MAX; i++) {
			state = (unsigned int)i;
			power = tbl->state[i].power;
			if (tbl->state[i].frequency >= freq_khz)
				break;
		}
		if (use_cache) {
			fc = this_cpu_ptr(&midas_fcache);
			fc->tbl = tbl;
			fc->freq_khz = freq_khz;
			fc->state = state;
			fc->power = power;
		}
	}
	rcu_read_unlock();
	*power_out = power;
	return state;
}

static void midas_on_cpu_freq(void *unused, unsigned int frequency,
			      unsigned int cpu_id)
{
	if (cpu_id < nr_cpu_ids)
		WRITE_ONCE(per_cpu(midas_cur_freq_khz, cpu_id), frequency);
}

static void midas_find_freq_tp(struct tracepoint *tp, void *priv)
{
	if (tp->name && strcmp(tp->name, "cpu_frequency") == 0)
		*(struct tracepoint **)priv = tp;
}

void midas_cpu_on_runtime(struct task_struct *tsk, u64 runtime)
{
	int cpu, i;
	unsigned int clus, freq_khz, st;
	unsigned long power = 0, flags;
	u64 e_delta;
	uid_t uid;
	struct midas_cpu_stat *cs;
	struct midas_uid_bucket *bkt;
	struct midas_uid_stat *slot = NULL, *min_slot = NULL;

	if (!READ_ONCE(midas_enabled) || !tsk || !runtime)
		return;
	cpu = task_cpu(tsk);
	if (cpu < 0 || cpu >= MIDAS_CPU_MAX)
		return;
	clus = midas_cpu_to_cluster(cpu);
	freq_khz = READ_ONCE(per_cpu(midas_cur_freq_khz, cpu));
	st = midas_freq_to_state_and_power(cpu, freq_khz, &power);
	e_delta = div_u64(power * runtime, NSEC_PER_MSEC);
	rcu_read_lock();
	uid = __kuid_val(task_uid(tsk));
	rcu_read_unlock();

	cs = &midas_cpus[cpu];
	if (raw_spin_trylock_irqsave(&cs->lock, flags)) {
		cs->samples++;
		cs->time_in_state_ns[st] += runtime;
		cs->cluster_ns += runtime;
		cs->energy_uw_ms += e_delta;
		raw_spin_unlock_irqrestore(&cs->lock, flags);
	}

	bkt = &midas_uid_buckets[hash_32(uid, 4)];
	if (!raw_spin_trylock_irqsave(&bkt->lock, flags))
		return;
	for (i = 0; i < MIDAS_UID_WAYS; i++) {
		struct midas_uid_stat *u = &bkt->ways[i];

		if (u->used && u->uid == uid) {
			slot = u;
			break;
		}
		if (!slot && !u->used)
			slot = u;
		if (!min_slot || u->total_ns < min_slot->total_ns)
			min_slot = u;
	}
	if (!slot)
		slot = min_slot;
	if (!slot->used || slot->uid != uid) {
		memset(slot, 0, sizeof(*slot));
		slot->used = true;
		slot->uid = uid;
	}
	slot->run_ns[clus] += runtime;
	slot->total_ns += runtime;
	slot->energy_uw_ms += e_delta;
	raw_spin_unlock_irqrestore(&bkt->lock, flags);
}

static void midas_on_stat_runtime(void *unused, struct task_struct *tsk,
				  u64 runtime, u64 vruntime)
{
	midas_cpu_on_runtime(tsk, runtime);
}

int midas_ioctl_get_time_in_state(void *kdata, struct midas_priv_info *info)
{
	struct midas_cpu_mmap_pool *pool;
	struct midas_cpu_mmap_data *buf;
	unsigned long flags;
	unsigned int idx, i, j, cnt = 0;

	if (!info)
		return -EINVAL;
	mutex_lock(&info->lock);
	if (info->type != MMAP_CPU || !info->mmap_addr ||
	    info->mmap_size < sizeof(*pool)) {
		mutex_unlock(&info->lock);
		return -EINVAL;
	}
	pool = info->mmap_addr;
	idx = info->buf_idx & (MIDAS_BUF_NUM - 1);
	info->buf_idx = idx ^ 1U;
	buf = &pool->buf[idx];
	memset(buf, 0, sizeof(*buf));

	for (i = 0; i < MIDAS_CPU_MAX; i++) {
		struct midas_cpu_stat *cs = &midas_cpus[i];

		raw_spin_lock_irqsave(&cs->lock, flags);
		for (j = 0; j < MIDAS_STATE_MAX; j++)
			buf->cpu_entrys[i].time_in_state[j] =
				div_u64(cs->time_in_state_ns[j], NSEC_PER_MSEC);
		raw_spin_unlock_irqrestore(&cs->lock, flags);
	}
	for (i = 0; i < MIDAS_UID_BUCKETS && cnt < MIDAS_ENTRY_MAX; i++) {
		struct midas_uid_bucket *bkt = &midas_uid_buckets[i];

		raw_spin_lock_irqsave(&bkt->lock, flags);
		for (j = 0; j < MIDAS_UID_WAYS && cnt < MIDAS_ENTRY_MAX; j++) {
			const struct midas_uid_stat *u = &bkt->ways[j];

			if (!u->used)
				continue;
			buf->entrys[cnt].type = 2; /* TYPE_APP */
			buf->entrys[cnt].id[MIDAS_ID_UID] = u->uid;
			buf->entrys[cnt].time_in_state[0] = div_u64(u->run_ns[0], NSEC_PER_MSEC);
			buf->entrys[cnt].time_in_state[1] = div_u64(u->run_ns[1], NSEC_PER_MSEC);
			buf->entrys[cnt].time_in_state[2] = div_u64(u->run_ns[2], NSEC_PER_MSEC);
			buf->entrys[cnt].time_in_state[3] = u->energy_uw_ms;
			cnt++;
		}
		raw_spin_unlock_irqrestore(&bkt->lock, flags);
	}
	buf->cnt = cnt;

	*(unsigned int *)kdata = idx;
	mutex_unlock(&info->lock);
	return 0;
}

int midas_ioctl_get_och(void *kdata, struct midas_priv_info *info)
{
	struct midas_cpu_och_data *buf;
	unsigned int cnt = 0;
	cpumask_t seen;
	int cpu;

	if (!info)
		return -EINVAL;
	mutex_lock(&info->lock);
	if (info->type != MMAP_OCH || !info->mmap_addr ||
	    info->mmap_size < sizeof(*buf)) {
		mutex_unlock(&info->lock);
		return -EINVAL;
	}
	buf = info->mmap_addr;
	memset(buf, 0, sizeof(*buf));

	cpumask_clear(&seen);
	for_each_online_cpu(cpu) {
		struct cpufreq_policy *pol;
		struct device *cpu_dev;
		const struct cpufreq_frequency_table *pos;
		unsigned int idx = 0, first;
		unsigned long flags;

		if (cpumask_test_cpu(cpu, &seen))
			continue;
		pol = cpufreq_cpu_get(cpu);
		if (!pol)
			continue;
		cpumask_or(&seen, &seen, pol->related_cpus);
		first = cpumask_first(pol->related_cpus);
		cpu_dev = get_cpu_device(first);
		if (pol->freq_table) {
			cpufreq_for_each_valid_entry(pos, pol->freq_table) {
				unsigned long mv = 0;
				u64 ms = 0;

				if (cnt >= MIDAS_STATE_MAX)
					break;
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
				if (first < MIDAS_CPU_MAX && idx < MIDAS_STATE_MAX) {
					struct midas_cpu_stat *cs = &midas_cpus[first];

					raw_spin_lock_irqsave(&cs->lock, flags);
					ms = div_u64(cs->time_in_state_ns[idx], NSEC_PER_MSEC);
					raw_spin_unlock_irqrestore(&cs->lock, flags);
				}
				buf->info[cnt].freq_khz = pos->frequency;
				buf->info[cnt].voltage_mv = (unsigned int)mv;
				buf->info[cnt].time_ms = ms;
				cnt++;
				idx++;
			}
		}
		cpufreq_cpu_put(pol);
	}
	buf->cnt = cnt;
	mutex_unlock(&info->lock);
	return 0;
}

static int midas_cpu_show(struct seq_file *m, void *unused)
{
	enum midas_cpu_node node = (unsigned long)m->private;
	unsigned long flags;
	u64 c_ns[MIDAS_CLUSTER_NR] = {}, c_e[MIDAS_CLUSTER_NR] = {}, samples = 0;
	struct midas_uid_stat *snap;
	int i, j;

	if (!midas_privileged())
		return -EPERM;
	if (node == MIDAS_NODE_ENABLE) {
		seq_printf(m, "%u\n", READ_ONCE(midas_enabled));
		return 0;
	}
	if (node == MIDAS_NODE_UID_ENERGY) {
		snap = kvmalloc_array(MIDAS_UID_SLOTS, sizeof(*snap), GFP_KERNEL);
		if (!snap)
			return -ENOMEM;
		for (i = 0; i < MIDAS_UID_BUCKETS; i++) {
			struct midas_uid_bucket *bkt = &midas_uid_buckets[i];

			raw_spin_lock_irqsave(&bkt->lock, flags);
			memcpy(&snap[i * MIDAS_UID_WAYS], bkt->ways, sizeof(bkt->ways));
			raw_spin_unlock_irqrestore(&bkt->lock, flags);
		}
		for (i = 0; i < MIDAS_UID_SLOTS; i++) {
			const struct midas_uid_stat *u = &snap[i];

			if (!u->used)
				continue;
			seq_printf(m, "uid=%u silver_ms=%llu gold_ms=%llu prime_ms=%llu energy_uw_ms=%llu\n",
				   u->uid,
				   div_u64(u->run_ns[0], NSEC_PER_MSEC),
				   div_u64(u->run_ns[1], NSEC_PER_MSEC),
				   div_u64(u->run_ns[2], NSEC_PER_MSEC),
				   u->energy_uw_ms);
		}
		kvfree(snap);
		return 0;
	}
	for (j = 0; j < MIDAS_CPU_MAX; j++) {
		struct midas_cpu_stat *cs = &midas_cpus[j];
		unsigned int clus = midas_cpu_to_cluster(j);

		raw_spin_lock_irqsave(&cs->lock, flags);
		c_ns[clus] += cs->cluster_ns;
		c_e[clus] += cs->energy_uw_ms;
		samples += cs->samples;
		raw_spin_unlock_irqrestore(&cs->lock, flags);
	}

	if (node == MIDAS_NODE_STATS) {
		seq_printf(m, "enabled=%u samples=%llu silver_ms=%llu gold_ms=%llu prime_ms=%llu\n",
			   READ_ONCE(midas_enabled), samples,
			   div_u64(c_ns[0], NSEC_PER_MSEC),
			   div_u64(c_ns[1], NSEC_PER_MSEC),
			   div_u64(c_ns[2], NSEC_PER_MSEC));
	} else {
		for (i = 0; i < MIDAS_CLUSTER_NR; i++)
			seq_printf(m, "cluster=%d run_ms=%llu energy_uw_ms=%llu\n",
				   i, div_u64(c_ns[i], NSEC_PER_MSEC), c_e[i]);
	}
	return 0;
}

static int midas_cpu_open(struct inode *inode, struct file *file)
{
	return single_open(file, midas_cpu_show, pde_data(inode));
}

static ssize_t midas_cpu_write(struct file *f, const char __user *buf, size_t n, loff_t *pos)
{
	enum midas_cpu_node node = (unsigned long)pde_data(file_inode(f));
	char text[16];
	unsigned int val;
	unsigned long flags;

	if (!midas_privileged() || node != MIDAS_NODE_ENABLE)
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
	WRITE_ONCE(midas_enabled, val != 0);
	if (!val) {
		unsigned int i;

		for (i = 0; i < MIDAS_UID_BUCKETS; i++) {
			struct midas_uid_bucket *bkt = &midas_uid_buckets[i];

			raw_spin_lock_irqsave(&bkt->lock, flags);
			memset(bkt->ways, 0, sizeof(bkt->ways));
			raw_spin_unlock_irqrestore(&bkt->lock, flags);
		}
		for (i = 0; i < MIDAS_CPU_MAX; i++) {
			struct midas_cpu_stat *cs = &midas_cpus[i];

			raw_spin_lock_irqsave(&cs->lock, flags);
			memset(cs->time_in_state_ns, 0, sizeof(cs->time_in_state_ns));
			cs->cluster_ns = 0;
			cs->energy_uw_ms = 0;
			cs->samples = 0;
			raw_spin_unlock_irqrestore(&cs->lock, flags);
		}
	}
	return n;
}

static const struct proc_ops midas_cpu_ops = {
	.proc_open = midas_cpu_open,
	.proc_read = seq_read,
	.proc_write = midas_cpu_write,
	.proc_lseek = seq_lseek,
	.proc_release = single_release,
};

int midas_cpu_init(struct proc_dir_entry *dir)
{
	static const char * const names[4] = {
		[MIDAS_NODE_ENABLE] = "enable",
		[MIDAS_NODE_STATS] = "stats",
		[MIDAS_NODE_UID_ENERGY] = "uid_energy",
		[MIDAS_NODE_CLUSTER_ENERGY] = "cluster_energy",
	};
	unsigned long i;
	int ret;

	int cpu;

	for (i = 0; i < MIDAS_CPU_MAX; i++)
		raw_spin_lock_init(&midas_cpus[i].lock);
	for (i = 0; i < MIDAS_UID_BUCKETS; i++)
		raw_spin_lock_init(&midas_uid_buckets[i].lock);

	for (i = 0; i < ARRAY_SIZE(names); i++) {
		midas_cpu_entries[i] = proc_create_data(names[i],
							i == MIDAS_NODE_ENABLE ? 0660 : 0440,
							dir, &midas_cpu_ops, (void *)i);
		if (!midas_cpu_entries[i]) {
			midas_cpu_exit();
			return -ENOMEM;
		}
		proc_set_user(midas_cpu_entries[i], GLOBAL_ROOT_UID, KGIDT_INIT(1000));
	}
	for_each_kernel_tracepoint(midas_find_freq_tp, &midas_tp_cpu_freq);
	if (midas_tp_cpu_freq &&
	    !tracepoint_probe_register(midas_tp_cpu_freq, midas_on_cpu_freq, NULL))
		midas_freq_hooked = true;
	for_each_possible_cpu(cpu) {
		unsigned int freq = cpufreq_quick_get(cpu);

		if (freq)
			cmpxchg(&per_cpu(midas_cur_freq_khz, cpu), 0, freq);
	}
	ret = register_trace_sched_stat_runtime(midas_on_stat_runtime, NULL);
	if (ret) {
		midas_cpu_exit();
		return ret;
	}
	midas_hooked = true;
	return 0;
}

void midas_cpu_exit(void)
{
	int i;

	WRITE_ONCE(midas_enabled, false);
	if (midas_hooked) {
		unregister_trace_sched_stat_runtime(midas_on_stat_runtime, NULL);
		midas_hooked = false;
	}
	if (midas_freq_hooked && midas_tp_cpu_freq) {
		tracepoint_probe_unregister(midas_tp_cpu_freq, midas_on_cpu_freq, NULL);
		midas_freq_hooked = false;
	}
	tracepoint_synchronize_unregister();
	for (i = ARRAY_SIZE(midas_cpu_entries) - 1; i >= 0; i--) {
		proc_remove(midas_cpu_entries[i]);
		midas_cpu_entries[i] = NULL;
	}
}
