// SPDX-License-Identifier: GPL-2.0-only
/*
 * Marble P1 cpufreq_bouncing for SM7475 4+3+1 topology (Silver 0-3, Gold 4-6, Prime 7).
 * Hooks cpufreq_walt.c via unload-safe walt_register_cb_ops().
 * Applies hysteresis ceiling strictly BEFORE cpufreq_driver_resolve_freq(),
 * preserving Xiaomi thermal, LMH DCVSH, and MI DCVS protections unconditionally.
 */
#include <linux/cpufreq.h>
#include <linux/irq_work.h>
#include <linux/marble_sa.h>
#include <linux/module.h>
#include <linux/spinlock.h>
#include <linux/workqueue.h>

#define CB_MAX_CLUSTERS		3
#define CB_MAX_FREQS		48
#define CB_DEFAULT_DOWN_NS	(50ULL * NSEC_PER_MSEC)
#define CB_DEFAULT_UP_NS	(50ULL * NSEC_PER_MSEC)
#define CB_DEFAULT_THRES_NS	(30ULL * NSEC_PER_MSEC)
#define CB_BYPASS_SCENES \
	(MSA_LAUNCH | MSA_SLIDE | MSA_ANIM_START | MSA_ANIM | MSA_INPUT | MSA_LAUNCHER_SI | \
	 MSA_SCENE_EXT)

struct cb_cluster {
	raw_spinlock_t lock;
	bool enable;
	bool bound;
	unsigned int first_cpu;
	unsigned int nr_freqs;
	unsigned int freqs[CB_MAX_FREQS];
	u64 resident_ns[CB_MAX_FREQS];
	u64 acc_ns;
	u64 last_ts;
	u64 limit_since;
	u64 down_limit_ns;
	u64 up_limit_ns;
	u64 limit_thres_ns;
	unsigned int down_speed;
	unsigned int up_speed;
	unsigned int cur_idx;
	unsigned int limit_idx;
	unsigned int min_limit_idx;
	unsigned int req_min_limit_idx;
	unsigned int req_limit_freq;
};

static struct cb_cluster cb_clusters[CB_MAX_CLUSTERS];
static bool cb_global_enable = true;
static bool cb_debug;
static atomic_t cb_free_ceiling = ATOMIC_INIT(0);
static atomic_t cb_game_bypass = ATOMIC_INIT(0);

static int cb_cluster_id(unsigned int cpu)
{
	/* Marble SM7475: Silver 0-3 -> 0, Gold 4-6 -> 1, Prime 7 -> 2 */
	if (cpu <= 3)
		return 0;
	if (cpu <= 6)
		return 1;
	if (cpu == 7)
		return 2;
	return -1;
}

static unsigned int cb_find_idx(const struct cb_cluster *c, unsigned int freq)
{
	unsigned int i;

	if (!c->nr_freqs)
		return 0;
	for (i = 0; i < c->nr_freqs; i++)
		if (c->freqs[i] >= freq)
			return i;
	return c->nr_freqs - 1;
}

static void marble_cb_stuff_init(struct cpufreq_policy *policy)
{
	struct cpufreq_frequency_table *pos;
	struct cb_cluster *c;
	unsigned long flags;
	int cid;

	if (!policy || !policy->freq_table)
		return;
	cid = cb_cluster_id(policy->cpu);
	if (cid < 0)
		return;
	c = &cb_clusters[cid];

	raw_spin_lock_irqsave(&c->lock, flags);
	c->first_cpu = policy->cpu;
	c->nr_freqs = 0;
	cpufreq_for_each_valid_entry(pos, policy->freq_table) {
		if (c->nr_freqs >= CB_MAX_FREQS)
			break;
		if (pos->flags & CPUFREQ_BOOST_FREQ)
			continue;
		c->freqs[c->nr_freqs++] = pos->frequency;
	}
	c->cur_idx = cb_find_idx(c, READ_ONCE(policy->cur));
	if (c->req_limit_freq >= 1000U)
		c->req_min_limit_idx = cb_find_idx(c, c->req_limit_freq);
	c->min_limit_idx = c->nr_freqs ?
			   min_t(unsigned int, c->req_min_limit_idx, c->nr_freqs - 1) : 0U;
	c->limit_idx = c->nr_freqs ? max(c->min_limit_idx, c->nr_freqs - 1) : 0U;
	/* Sync first update timestamp in walt_sched_clock() domain. */
	c->acc_ns = 0;
	c->last_ts = 0;
	c->limit_since = 0;
	c->bound = c->nr_freqs > 1;
	memset(c->resident_ns, 0, sizeof(c->resident_ns));
	raw_spin_unlock_irqrestore(&c->lock, flags);
}

static inline bool cb_should_bypass(const struct cb_cluster *c,
				    unsigned int min_khz)
{
	if (atomic_read(&cb_free_ceiling) > 0 ||
	    atomic_read(&cb_game_bypass) > 0 ||
	    (READ_ONCE(marble_sa.scene) & CB_BYPASS_SCENES))
		return true;
	if (c->min_limit_idx > 0 && c->min_limit_idx < c->nr_freqs &&
	    min_khz >= c->freqs[c->min_limit_idx])
		return true;
	return false;
}

#define CB_DBG_RING_SIZE	16U

struct cb_dbg_msg {
	int cid;
	unsigned int idx;
	unsigned int freq;
};

static DEFINE_RAW_SPINLOCK(cb_dbg_lock);
static struct cb_dbg_msg cb_dbg_ring[CB_DBG_RING_SIZE];
static unsigned int cb_dbg_head;
static unsigned int cb_dbg_tail;

static void cb_dbg_work_fn(struct work_struct *work)
{
	struct cb_dbg_msg msg;
	unsigned long flags;

	for (;;) {
		raw_spin_lock_irqsave(&cb_dbg_lock, flags);
		if (cb_dbg_tail == cb_dbg_head) {
			raw_spin_unlock_irqrestore(&cb_dbg_lock, flags);
			break;
		}
		msg = cb_dbg_ring[cb_dbg_tail % CB_DBG_RING_SIZE];
		cb_dbg_tail++;
		raw_spin_unlock_irqrestore(&cb_dbg_lock, flags);

		pr_info_ratelimited("cpufreq_bouncing: c%d cap idx=%u (%u kHz)\n",
				    msg.cid, msg.idx, msg.freq);
	}
}

static DECLARE_WORK(cb_dbg_work, cb_dbg_work_fn);

static void cb_dbg_irq_fn(struct irq_work *work)
{
	schedule_work(&cb_dbg_work);
}

static DEFINE_IRQ_WORK(cb_dbg_irq_work, cb_dbg_irq_fn);

static void cb_defer_debug_log(int cid, unsigned int idx, unsigned int freq)
{
	unsigned long flags;
	bool kick = false;

	raw_spin_lock_irqsave(&cb_dbg_lock, flags);
	if (cb_dbg_head - cb_dbg_tail < CB_DBG_RING_SIZE) {
		cb_dbg_ring[cb_dbg_head % CB_DBG_RING_SIZE] = (struct cb_dbg_msg){
			.cid = cid,
			.idx = idx,
			.freq = freq,
		};
		cb_dbg_head++;
		kick = true;
	}
	raw_spin_unlock_irqrestore(&cb_dbg_lock, flags);

	if (kick)
		irq_work_queue(&cb_dbg_irq_work);
}

static void marble_cb_update(struct cpufreq_policy *policy, u64 now)
{
	struct cb_cluster *c;
	unsigned long flags;
	u64 delta;
	int cid;
	unsigned int idx, top_idx, log_idx = 0, log_freq = 0;
	bool log_cap = false;

	if (!READ_ONCE(cb_global_enable) || !policy)
		return;
	cid = cb_cluster_id(policy->cpu);
	if (cid <= 0) /* Never bounce-cap Silver cluster 0 */
		return;
	c = &cb_clusters[cid];
	if (!READ_ONCE(c->enable))
		return;

	raw_spin_lock_irqsave(&c->lock, flags);
	if (!c->bound || c->nr_freqs < 2)
		goto out;
	if (!c->last_ts || now <= c->last_ts) {
		c->last_ts = now;
		goto out;
	}
	delta = min_t(u64, now - c->last_ts, 200ULL * NSEC_PER_MSEC);
	c->last_ts = now;
	idx = cb_find_idx(c, READ_ONCE(policy->cur));
	c->cur_idx = idx;
	c->resident_ns[idx] += delta;
	top_idx = c->nr_freqs - 1;

	if (cb_should_bypass(c, READ_ONCE(policy->min))) {
		c->acc_ns = 0;
		c->limit_idx = top_idx;
		c->limit_since = now;
		goto out;
	}
	if (!c->limit_since)
		c->limit_since = now;

	/*
	 * Accumulate strictly above min_limit_idx so clamping at min_limit_idx
	 * cannot self-lock; bound acc_ns so burst decay finishes within ~100ms.
	 */
	if (idx > c->min_limit_idx) {
		u64 max_acc = max_t(u64, c->limit_thres_ns * 2ULL,
				    200ULL * NSEC_PER_MSEC);

		c->acc_ns = min_t(u64, c->acc_ns + delta, max_acc);
	} else {
		c->acc_ns = div_u64(c->acc_ns * 80ULL, 100ULL);
	}

	if (c->acc_ns >= c->limit_thres_ns) {
		if (now >= c->limit_since + c->down_limit_ns) {
			unsigned int step = c->down_speed ?: 1;
			unsigned int next_idx =
				c->limit_idx > c->min_limit_idx + step ?
				c->limit_idx - step : c->min_limit_idx;

			c->limit_since = now;
			if (next_idx != c->limit_idx) {
				c->limit_idx = next_idx;
				if (READ_ONCE(cb_debug)) {
					log_cap = true;
					log_idx = c->limit_idx;
					log_freq = c->freqs[c->limit_idx];
				}
			}
		}
	} else if (c->limit_idx < top_idx) {
		if (now >= c->limit_since + c->up_limit_ns) {
			unsigned int step = c->up_speed ?: 1;

			c->limit_idx = min(c->limit_idx + step, top_idx);
			c->limit_since = now;
		}
	}
out:
	raw_spin_unlock_irqrestore(&c->lock, flags);
	if (unlikely(log_cap))
		cb_defer_debug_log(cid, log_idx, log_freq);
}

static unsigned int marble_cb_cap(struct cpufreq_policy *policy, unsigned int freq)
{
	struct cb_cluster *c;
	unsigned long flags;
	unsigned int cap = freq;
	int cid;

	if (!READ_ONCE(cb_global_enable) || atomic_read(&cb_free_ceiling) > 0 ||
	    atomic_read(&cb_game_bypass) > 0 ||
	    (READ_ONCE(marble_sa.scene) & CB_BYPASS_SCENES) || !policy)
		return freq;
	cid = cb_cluster_id(policy->cpu);
	if (cid <= 0)
		return freq;
	c = &cb_clusters[cid];
	if (!READ_ONCE(c->enable))
		return freq;

	{
		unsigned int min_khz = READ_ONCE(policy->min);

		raw_spin_lock_irqsave(&c->lock, flags);
		if (c->bound && c->limit_idx < c->nr_freqs &&
		    !cb_should_bypass(c, min_khz) && freq > c->freqs[c->limit_idx])
			cap = max(c->freqs[c->limit_idx], min_khz);
		raw_spin_unlock_irqrestore(&c->lock, flags);
	}
	return cap;
}

static void marble_cb_ceiling_free(bool free)
{
	/*
	 * Idempotent state flag: do_input_boost() cancels pending
	 * input_boost_rem before re-arming, so refcounting would latch > 0.
	 */
	atomic_set(&cb_free_ceiling, free ? 1 : 0);
}

static void marble_cb_game_bypass(bool active)
{
	unsigned long flags;
	int cid;

	atomic_set(&cb_game_bypass, active ? 1 : 0);
	if (!active)
		return;
	/*
	 * Lift any active hysteresis cap immediately so sustained games never
	 * sawtooth at Gold 1766/1881 MHz or Prime 2131/2246 MHz even when URCC
	 * re-enables /sys/module/cpufreq_bouncing/parameters/enable after a
	 * transient boost handle expires.
	 */
	for (cid = 1; cid < CB_MAX_CLUSTERS; cid++) {
		struct cb_cluster *c = &cb_clusters[cid];

		raw_spin_lock_irqsave(&c->lock, flags);
		c->acc_ns = 0;
		c->limit_since = 0;
		if (c->bound && c->nr_freqs)
			c->limit_idx = c->nr_freqs - 1;
		raw_spin_unlock_irqrestore(&c->lock, flags);
	}
}

static const struct marble_cb_ops marble_cb_walt_ops = {
	.cb_stuff_init = marble_cb_stuff_init,
	.cb_update = marble_cb_update,
	.cb_cap = marble_cb_cap,
	.cb_ceiling_free = marble_cb_ceiling_free,
	.cb_game_bypass = marble_cb_game_bypass,
};

static int param_enable_set(const char *val, const struct kernel_param *kp)
{
	unsigned long flags;
	bool on;
	int cid, ret = kstrtobool(val, &on);

	if (ret)
		return ret;
	WRITE_ONCE(cb_global_enable, on);
	for (cid = 1; cid < CB_MAX_CLUSTERS; cid++) {
		struct cb_cluster *c = &cb_clusters[cid];

		raw_spin_lock_irqsave(&c->lock, flags);
		WRITE_ONCE(c->enable, on);
		memset(c->resident_ns, 0, sizeof(c->resident_ns));
		c->acc_ns = 0;
		c->last_ts = 0;
		c->limit_since = 0;
		c->limit_idx = c->nr_freqs ? max(c->min_limit_idx, c->nr_freqs - 1) : 0U;
		raw_spin_unlock_irqrestore(&c->lock, flags);
	}
	return 0;
}

static int param_enable_get(char *buf, const struct kernel_param *kp)
{
	return sysfs_emit(buf, "%d\n", READ_ONCE(cb_global_enable));
}

static const struct kernel_param_ops enable_ops = {
	.set = param_enable_set,
	.get = param_enable_get,
};
module_param_cb(enable, &enable_ops, NULL, 0644);
module_param_named(debug, cb_debug, bool, 0644);

static int param_config_set(const char *val, const struct kernel_param *kp)
{
	unsigned int cid, down_ms, up_ms, thres_ms, down_spd, up_spd;
	int clus, en, limit_lvl, d_spd, u_spd;
	u64 l_thres_ms;
	s64 d_lim_ms, u_lim_ms;
	unsigned long flags;
	struct cb_cluster *c;

	(void)kp;
	/*
	 * Support ColorOS 17 / OnePlus SM8635 8-field comma-separated ABI:
	 *   clus,enable,limit_level,limit_thres_ms,down_speed,down_limit_ms,up_speed,up_limit_ms
	 * as well as the 6-field space-separated format.
	 */
	if (sscanf(val, "%d,%d,%d,%llu,%d,%lld,%d,%lld",
		   &clus, &en, &limit_lvl, &l_thres_ms,
		   &d_spd, &d_lim_ms, &u_spd, &u_lim_ms) == 8) {
		if (clus < 0 || clus >= CB_MAX_CLUSTERS || limit_lvl < 0 ||
		    d_spd < 0 || u_spd < 0 || d_lim_ms < 0 || u_lim_ms < 0 ||
		    l_thres_ms > 60000ULL || d_lim_ms > 60000LL || u_lim_ms > 60000LL)
			return -EINVAL;
		c = &cb_clusters[clus];
		raw_spin_lock_irqsave(&c->lock, flags);
		WRITE_ONCE(c->enable, false);
		memset(c->resident_ns, 0, sizeof(c->resident_ns));
		c->acc_ns = 0;
		c->last_ts = 0;
		c->limit_since = 0;
		/* Match OPlus upstream is_freq(limit_level): >= 1000 is kHz, else OPP index. */
		if (limit_lvl >= 1000) {
			c->req_limit_freq = (unsigned int)limit_lvl;
			c->req_min_limit_idx = c->nr_freqs ?
					       cb_find_idx(c, c->req_limit_freq) : 0U;
		} else {
			c->req_limit_freq = 0U;
			c->req_min_limit_idx = (unsigned int)limit_lvl;
		}
		c->min_limit_idx = c->nr_freqs ?
				   min_t(unsigned int, c->req_min_limit_idx, c->nr_freqs - 1) : 0U;
		c->limit_idx = c->nr_freqs ? max(c->min_limit_idx, c->nr_freqs - 1) : 0U;
		c->limit_thres_ns = l_thres_ms * NSEC_PER_MSEC;
		c->down_speed = min_t(unsigned int, (unsigned int)d_spd, CB_MAX_FREQS);
		c->down_limit_ns = (u64)d_lim_ms * NSEC_PER_MSEC;
		c->up_speed = min_t(unsigned int, (unsigned int)u_spd, CB_MAX_FREQS);
		c->up_limit_ns = (u64)u_lim_ms * NSEC_PER_MSEC;
		if (clus > 0)
			WRITE_ONCE(c->enable, !!en);
		raw_spin_unlock_irqrestore(&c->lock, flags);
		return 0;
	}

	if (sscanf(val, "%u %u %u %u %u %u", &cid, &down_ms, &up_ms, &thres_ms,
		   &down_spd, &up_spd) != 6)
		return -EINVAL;
	if (cid >= CB_MAX_CLUSTERS || down_ms > 5000 || up_ms > 5000 || thres_ms > 5000)
		return -EINVAL;
	c = &cb_clusters[cid];
	raw_spin_lock_irqsave(&c->lock, flags);
	WRITE_ONCE(c->enable, false);
	memset(c->resident_ns, 0, sizeof(c->resident_ns));
	c->acc_ns = 0;
	c->last_ts = 0;
	c->limit_since = 0;
	c->limit_idx = c->nr_freqs ? max(c->min_limit_idx, c->nr_freqs - 1) : 0U;
	c->down_limit_ns = (u64)down_ms * NSEC_PER_MSEC;
	c->up_limit_ns = (u64)up_ms * NSEC_PER_MSEC;
	c->limit_thres_ns = (u64)thres_ms * NSEC_PER_MSEC;
	c->down_speed = min_t(unsigned int, down_spd, CB_MAX_FREQS);
	c->up_speed = min_t(unsigned int, up_spd, CB_MAX_FREQS);
	if (cid > 0)
		WRITE_ONCE(c->enable, down_spd > 0);
	raw_spin_unlock_irqrestore(&c->lock, flags);
	return 0;
}

static int param_config_get(char *buf, const struct kernel_param *kp)
{
	int i, len = 0;

	for (i = 0; i < CB_MAX_CLUSTERS; i++) {
		struct cb_cluster *c = &cb_clusters[i];
		unsigned long flags;

		raw_spin_lock_irqsave(&c->lock, flags);
		len += sysfs_emit_at(buf, len,
				     "c%d en=%d min_idx=%u cur_lim=%u/%u down=%llu up=%llu thres=%llu spd=%u/%u\n",
				     i, c->enable, c->min_limit_idx, c->limit_idx, c->nr_freqs,
				     div64_u64(c->down_limit_ns, NSEC_PER_MSEC),
				     div64_u64(c->up_limit_ns, NSEC_PER_MSEC),
				     div64_u64(c->limit_thres_ns, NSEC_PER_MSEC),
				     c->down_speed, c->up_speed);
		raw_spin_unlock_irqrestore(&c->lock, flags);
	}
	return len;
}

static const struct kernel_param_ops config_ops = {
	.set = param_config_set,
	.get = param_config_get,
};
module_param_cb(config, &config_ops, NULL, 0644);

static int __init marble_cb_init(void)
{
	int i, cpu, ret;

	for (i = 0; i < CB_MAX_CLUSTERS; i++) {
		raw_spin_lock_init(&cb_clusters[i].lock);
		cb_clusters[i].down_limit_ns = CB_DEFAULT_DOWN_NS;
		cb_clusters[i].up_limit_ns = CB_DEFAULT_UP_NS;
		cb_clusters[i].limit_thres_ns = CB_DEFAULT_THRES_NS;
	}
	for_each_online_cpu(cpu) {
		struct cpufreq_policy *pol = cpufreq_cpu_get(cpu);

		if (!pol)
			continue;
		if (cpu == cpumask_first(pol->cpus))
			marble_cb_stuff_init(pol);
		cpufreq_cpu_put(pol);
	}
	ret = walt_register_cb_ops(&marble_cb_walt_ops);
	return ret;
}

static void __exit marble_cb_exit(void)
{
	walt_unregister_cb_ops(&marble_cb_walt_ops);
	irq_work_sync(&cb_dbg_irq_work);
	cancel_work_sync(&cb_dbg_work);
}

module_init(marble_cb_init);
module_exit(marble_cb_exit);
MODULE_SOFTDEP("pre: sched-walt");
MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("Marble SM7475 CPUFreq bouncing hysteresis limiter for WALT");
