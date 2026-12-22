// SPDX-License-Identifier: GPL-2.0-only
/*
 * Marble P1 frame_boost real WALT frequency voting, stune_boost, and game_ed_info.
 *
 * All frequency boost votes are injected as utilization floors into
 * cpufreq_walt.c::waltgov_next_freq_shared() BEFORE get_next_freq(), capped by
 * arch_scale_thermal_pressure() and resolved via cpufreq_driver_resolve_freq(),
 * preserving Xiaomi thermal, LMH DCVSH, and MI DCVS protections unconditionally.
 */
#include <linux/cpumask.h>
#include <linux/irq_work.h>
#include <linux/marble_sa.h>
#include <linux/proc_fs.h>
#include <linux/sched/clock.h>
#include <linux/sched/signal.h>
#include <linux/sched/task.h>
#include <linux/sched/topology.h>
#include <linux/seq_file.h>
#include <linux/spinlock.h>
#include <linux/uaccess.h>
#include <linux/workqueue.h>
#include "fbg_internal.h"

#define FBG_SIG_ED_TO_GPA		44
#define FBG_KICK_MIN_INTERVAL_NS	(2ULL * NSEC_PER_MSEC)
#define FBG_ED_SIG_COOLDOWN_NS		(50ULL * NSEC_PER_MSEC)
#define FBG_DEFAULT_GAME_ED_NS		9500000ULL
#define FBG_ED_DURATION_MAX_NS		100000000

static const char * const stune_names[BOOST_MAX_TYPE] = {
	[BOOST_DEF_MIGR] = "boost_def_migr",
	[BOOST_DEF_FREQ] = "boost_def_freq",
	[BOOST_UTIL_FRAME_RATE] = "util_frame_rate",
	[BOOST_UTIL_MIN_THRESHOLD] = "util_min_threshold",
	[BOOST_UTIL_MIN_OBTAIN_VIEW] = "util_min_obtain_view",
	[BOOST_UTIL_MIN_TIMEOUT] = "util_min_timeout",
	[BOOST_SF_IN_GPU] = "sf_in_gpu",
	[BOOST_SF_FREQ_NONGPU] = "sf_freq_nongpu",
	[BOOST_SF_MIGR_NONGPU] = "sf_migr_nongpu",
	[BOOST_SF_FREQ_GPU] = "sf_freq_gpu",
	[BOOST_SF_MIGR_GPU] = "sf_migr_gpu",
	[BOOST_ED_TASK_MID_DURATION] = "ed_task_mid_duration",
	[BOOST_ED_TASK_MID_UTIL] = "ed_task_mid_util",
	[BOOST_ED_TASK_MAX_DURATION] = "ed_task_max_duration",
	[BOOST_ED_TASK_MAX_UTIL] = "ed_task_max_util",
	[BOOST_ED_TASK_TIME_OUT_DURATION] = "ed_task_timeout_duration",
};

static DEFINE_RAW_SPINLOCK(fbg_rt_lock);
static struct fbg_group_rt fbg_rt[MAX_NUM_FBG_ID];
static u32 fbg_active_mask;
static u64 fbg_last_kick_ns;
static unsigned int fbg_cfbt_util_down = 1024;

void fbg_freq_set_cfbt_util_down(unsigned int q10)
{
	WRITE_ONCE(fbg_cfbt_util_down, clamp_t(unsigned int, q10, 256U, 1024U));
}

/* Game early-detect signal state */
static DEFINE_RAW_SPINLOCK(fbg_ed_lock);
static u64 game_ed_duration_ns = FBG_DEFAULT_GAME_ED_NS;
static pid_t game_ed_user_pid = -1;
static struct pid *game_ed_user_pid_ref;
static u64 game_ed_user_start;
static u64 game_ed_last_sig_ns;
static struct irq_work game_ed_irq_work;
static struct work_struct game_ed_sig_work;

static struct proc_dir_entry *stune_entry, *ed_entry;

static void fbg_init_group_defaults(int id)
{
	struct fbg_group_rt *g = &fbg_rt[id];

	memset(g->stune, 0, sizeof(g->stune));
	g->stune[BOOST_UTIL_FRAME_RATE] = 60;
	g->stune[BOOST_UTIL_MIN_THRESHOLD] = 0;
	g->stune[BOOST_UTIL_MIN_OBTAIN_VIEW] = 300;
	g->stune[BOOST_UTIL_MIN_TIMEOUT] = 600;
	g->stune[BOOST_ED_TASK_MID_DURATION] = 6000000;
	g->stune[BOOST_ED_TASK_MID_UTIL] = 300;
	g->stune[BOOST_ED_TASK_MAX_DURATION] = 8000000;
	g->stune[BOOST_ED_TASK_MAX_UTIL] = 600;
	g->stune[BOOST_ED_TASK_TIME_OUT_DURATION] = 20000000;
	if (id == SF_FRAME_GROUP_ID) {
		g->stune[BOOST_SF_FREQ_GPU] = 30;
		g->stune[BOOST_SF_MIGR_GPU] = 30;
		g->stune[BOOST_SF_FREQ_NONGPU] = 0;
		g->stune[BOOST_SF_MIGR_NONGPU] = 0;
	}
	g->vutil_margin = 0;
}

static unsigned long fbg_apply_margin(unsigned long u, int pct)
{
	if (!u || !pct)
		return u;
	if (pct > 0)
		return u + mult_frac(u, min(pct, 100), 100);
	pct = min(-pct, 90);
	return u - mult_frac(u, pct, 100);
}

static u64 fbg_effective_period(const struct fbg_group_rt *g)
{
	int fps = g->stune[BOOST_UTIL_FRAME_RATE];

	if (fps > 0 && (!g->period || g->period == 16666667ULL))
		return div_u64(NSEC_PER_SEC, (u32)fps);
	return g->period;
}

/*
 * ColorOS OplusUIFirstManager writes ED durations either as percentage of the
 * frame window (0..200, matching OnePlus SM8635 frame_group.c) or directly in
 * nanoseconds (matching Marble's 6ms/8ms/20ms defaults). Support both cleanly.
 */
static u64 fbg_resolve_ed_duration_ns(u64 period_ns, int raw_val)
{
	if (raw_val <= 0)
		return 0;
	if (raw_val <= 1000)
		return mult_frac(period_ns ?: 16666667ULL, (u64)raw_val, 100ULL);
	return (u64)raw_val;
}

static unsigned long fbg_ed_boost_util(const struct fbg_group_rt *g, u64 period_ns,
				       u64 exec_ns)
{
	u64 mid_ns = fbg_resolve_ed_duration_ns(period_ns,
						g->stune[BOOST_ED_TASK_MID_DURATION]);
	u64 max_ns = fbg_resolve_ed_duration_ns(period_ns,
						g->stune[BOOST_ED_TASK_MAX_DURATION]);
	u64 to_ns = fbg_resolve_ed_duration_ns(period_ns,
					       g->stune[BOOST_ED_TASK_TIME_OUT_DURATION]);

	if (to_ns && exec_ns >= to_ns)
		return 0;
	if (max_ns && exec_ns >= max_ns && g->stune[BOOST_ED_TASK_MAX_UTIL] > 0)
		return (unsigned long)g->stune[BOOST_ED_TASK_MAX_UTIL];
	if (mid_ns && exec_ns >= mid_ns && g->stune[BOOST_ED_TASK_MID_UTIL] > 0)
		return (unsigned long)g->stune[BOOST_ED_TASK_MID_UTIL];
	return 0;
}

static bool fbg_freq_policy_util(unsigned int policy_flags,
				 const struct cpumask *query_cpus,
				 unsigned long *util)
{
	unsigned long flags, max_u = 0;
	u64 now;
	u32 qmask = 0, scene;
	int cpu, i, afs_enh = 0;
	bool slide, input;

	if (!fbg_sysctl_enabled() || !READ_ONCE(fbg_active_mask) || !query_cpus || !util)
		return false;

	for_each_cpu(cpu, query_cpus)
		if (cpu < 32)
			qmask |= BIT(cpu);
	if (!qmask)
		return false;

	now = ktime_get_ns();
	slide = fbg_sysctl_slide() != 0;
	input = fbg_sysctl_input() != 0;
	scene = READ_ONCE(marble_sa.scene);
	if (scene) {
		unsigned int bit;
		int max_enh = 0;

		for (bit = 0; bit < MSA_AFS_SCENE_BITS; bit++) {
			int enh = 0;

			if ((scene & BIT(bit)) &&
			    afs_config_get_scene((int)bit + 1, NULL, &enh) &&
			    enh > max_enh)
				max_enh = enh;
		}
		if (max_enh > 0)
			afs_enh = clamp(max_enh * 5, 0, 25);
	}

	raw_spin_lock_irqsave(&fbg_rt_lock, flags);
	for (i = SF_FRAME_GROUP_ID; i < MAX_NUM_FBG_ID; i++) {
		struct fbg_group_rt *g = &fbg_rt[i];
		unsigned long gu = 0, vutil = 0;
		int margin = 0;

		if (!g->active || !g->period)
			continue;
		if (g->until && now > g->until)
			continue;
		if (g->cpu_mask && !(g->cpu_mask & qmask))
			continue;

		gu = max(g->curr_util, g->prev_util);

		/* Progressive virtual utilization ramp + 2-tier ED util floors inside frame window */
		if (g->start && now > g->start) {
			u64 elapsed = now - g->start;
			u64 eff_period = fbg_effective_period(g);
			u64 to_ns = fbg_resolve_ed_duration_ns(
				eff_period, g->stune[BOOST_ED_TASK_TIME_OUT_DURATION]);
			u64 target = eff_period;

			if (g->vutil_margin && g->vutil_margin < 50)
				target = mult_frac(target, 100 - g->vutil_margin, 100);
			if ((!to_ns || elapsed < to_ns) && elapsed * 2 >= target) {
				vutil = min_t(unsigned long, SCHED_CAPACITY_SCALE,
					      div64_u64(elapsed << SCHED_CAPACITY_SHIFT,
							max_t(u64, target, 1)));
			}
			if ((slide || input ||
			     (READ_ONCE(marble_sa.scene) & (MSA_LAUNCH | MSA_ANIM_START | MSA_ANIM))) &&
			    i >= MULTI_FBG_ID)
				vutil = max(vutil, fbg_ed_boost_util(g, eff_period, elapsed));
		}

		gu = max(gu, vutil);
		if (g->obtain_view && g->stune[BOOST_UTIL_MIN_OBTAIN_VIEW] > 0)
			gu = max_t(unsigned long, gu, g->stune[BOOST_UTIL_MIN_OBTAIN_VIEW]);
		if (g->rescue && g->stune[BOOST_UTIL_MIN_TIMEOUT] > 0) {
			unsigned long rmin = g->stune[BOOST_UTIL_MIN_TIMEOUT];
			unsigned int q10 = READ_ONCE(fbg_cfbt_util_down);

			if (q10 < 1024U)
				rmin = (rmin * q10) >> 10;
			gu = max_t(unsigned long, gu, rmin);
		}
		if ((slide || input) && i >= MULTI_FBG_ID)
			gu = max_t(unsigned long, gu, 400UL);

		if (i == SF_FRAME_GROUP_ID) {
			if (g->stune[BOOST_SF_IN_GPU] &&
			    fbg_effective_period(g) <= 9000000ULL)
				gu = max_t(unsigned long, gu, 420UL);
			margin = g->stune[BOOST_SF_IN_GPU] ?
				 g->stune[BOOST_SF_FREQ_GPU] : g->stune[BOOST_SF_FREQ_NONGPU];
		} else if (gu >= (unsigned long)max(0, g->stune[BOOST_UTIL_MIN_THRESHOLD])) {
			margin = g->stune[BOOST_DEF_FREQ];
		}
		if (afs_enh && i >= MULTI_FBG_ID)
			margin = min(100, margin + afs_enh);

		gu = min_t(unsigned long, SCHED_CAPACITY_SCALE, fbg_apply_margin(gu, margin));
		if (gu > max_u)
			max_u = gu;
	}
	raw_spin_unlock_irqrestore(&fbg_rt_lock, flags);

	if (max_u > *util) {
		*util = max_u;
		return true;
	}
	return false;
}

static inline u64 fbg_task_wake_ts(struct task_struct *tsk)
{
	u64 walt_wake = READ_ONCE(marble_sa_wts(tsk)->last_wake_ts);
	u64 vote_wake = READ_ONCE(marble_p1_ext(tsk)->fbg_wake_ts);

	return max(walt_wake, vote_wake);
}

static bool fbg_is_ed_task(struct task_struct *tsk, u64 wall_clock)
{
	struct marble_p1_task_ext *ext;
	u32 st;
	u64 wake_ts, exec_ns, period_ns, mid_ns, max_ns, to_ns;
	int id, raw_mid, raw_max, raw_to, fps;

	if (!tsk || !fbg_sysctl_enabled())
		return false;
	ext = marble_p1_ext(tsk);
	st = READ_ONCE(ext->fbg_state);
	/* Keep SF and app frame groups eligible across cold launches; exclude GAME and IME. */
	st &= ~((u32)(BIT(GAME_FRAME_GROUP_ID) | BIT(INPUTMETHOD_FRAME_GROUP_ID)));
	if (!st)
		return false;
	wake_ts = fbg_task_wake_ts(tsk);
	if (!wake_ts || wall_clock <= wake_ts)
		return false;
	id = __ffs(st);
	if (id != SF_FRAME_GROUP_ID && (id < MULTI_FBG_ID || id >= MAX_NUM_FBG_ID))
		return false;

	period_ns = READ_ONCE(fbg_rt[id].period);
	fps = READ_ONCE(fbg_rt[id].stune[BOOST_UTIL_FRAME_RATE]);
	if (fps > 0 && (!period_ns || period_ns == 16666667ULL))
		period_ns = div_u64(NSEC_PER_SEC, (u32)fps);

	raw_mid = READ_ONCE(fbg_rt[id].stune[BOOST_ED_TASK_MID_DURATION]);
	raw_max = READ_ONCE(fbg_rt[id].stune[BOOST_ED_TASK_MAX_DURATION]);
	raw_to = READ_ONCE(fbg_rt[id].stune[BOOST_ED_TASK_TIME_OUT_DURATION]);
	mid_ns = fbg_resolve_ed_duration_ns(period_ns, raw_mid);
	max_ns = fbg_resolve_ed_duration_ns(period_ns, raw_max);
	to_ns = fbg_resolve_ed_duration_ns(period_ns, raw_to);

	exec_ns = wall_clock - wake_ts;
	if (to_ns && exec_ns >= to_ns)
		return false;
	if (max_ns && exec_ns >= max_ns)
		return true;
	if (mid_ns && exec_ns >= mid_ns)
		return true;
	return false;
}

static bool fbg_skip_migration(struct task_struct *p, int src_cpu, int dst_cpu)
{
	unsigned long src_cap, dst_cap, flags, raw_u, req_cap = 0;
	u32 st, active_mask;
	u64 now;
	int id;

	if (!p || !fbg_sysctl_enabled() || src_cpu < 0 || dst_cpu < 0 ||
	    src_cpu == dst_cpu || src_cpu >= nr_cpu_ids || dst_cpu >= nr_cpu_ids)
		return false;
	active_mask = READ_ONCE(fbg_active_mask);
	if (!active_mask)
		return false;

	src_cap = arch_scale_cpu_capacity(src_cpu);
	dst_cap = arch_scale_cpu_capacity(dst_cpu);
	/* Only guard against down-migration onto a lower-capacity cluster (e.g. Silver). */
	if (dst_cap >= src_cap)
		return false;

	st = READ_ONCE(marble_p1_ext(p)->fbg_state) & active_mask;
	if (!st)
		return false;
	id = __ffs(st);
	if (id != SF_FRAME_GROUP_ID && (id < MULTI_FBG_ID || id >= MAX_NUM_FBG_ID))
		return false;

	now = ktime_get_ns();
	raw_spin_lock_irqsave(&fbg_rt_lock, flags);
	{
		const struct fbg_group_rt *g = &fbg_rt[id];
		int migr = 0;

		if (g->active && g->period && (!g->until || now <= g->until)) {
			raw_u = max(g->curr_util, g->prev_util);
			if (id == SF_FRAME_GROUP_ID) {
				migr = g->stune[BOOST_SF_IN_GPU] ?
				       g->stune[BOOST_SF_MIGR_GPU] :
				       g->stune[BOOST_SF_MIGR_NONGPU];
			} else if (raw_u > (unsigned long)max(0, g->stune[BOOST_UTIL_MIN_THRESHOLD])) {
				migr = g->stune[BOOST_DEF_MIGR];
			}
			req_cap = min_t(unsigned long, SCHED_CAPACITY_SCALE,
					fbg_apply_margin(raw_u, migr));
		}
	}
	raw_spin_unlock_irqrestore(&fbg_rt_lock, flags);

	return req_cap > 0 && dst_cap < req_cap;
}

static void fbg_game_ed_sig_work_fn(struct work_struct *work)
{
	struct pid *id = NULL;
	struct task_struct *t = NULL;
	u64 start = 0;
	unsigned long flags;

	raw_spin_lock_irqsave(&fbg_ed_lock, flags);
	if (game_ed_user_pid_ref) {
		id = get_pid(game_ed_user_pid_ref);
		start = game_ed_user_start;
	}
	raw_spin_unlock_irqrestore(&fbg_ed_lock, flags);
	if (!id)
		return;

	rcu_read_lock();
	t = pid_task(id, PIDTYPE_PID);
	if (t && t->start_time == start && !(READ_ONCE(t->flags) & PF_EXITING))
		get_task_struct(t);
	else
		t = NULL;
	rcu_read_unlock();

	if (t) {
		send_sig_info(FBG_SIG_ED_TO_GPA, SEND_SIG_PRIV, t);
		put_task_struct(t);
	} else {
		struct pid *stale = NULL;

		raw_spin_lock_irqsave(&fbg_ed_lock, flags);
		if (game_ed_user_pid_ref == id && game_ed_user_start == start) {
			stale = game_ed_user_pid_ref;
			game_ed_user_pid_ref = NULL;
			game_ed_user_start = 0;
			game_ed_user_pid = -1;
		}
		raw_spin_unlock_irqrestore(&fbg_ed_lock, flags);
		put_pid(stale);
	}
	put_pid(id);
}

static void fbg_game_ed_irq_fn(struct irq_work *work)
{
	schedule_work(&game_ed_sig_work);
}

static void fbg_game_ed_tick(struct task_struct *p)
{
	struct marble_p1_task_ext *ext;
	u64 now, start, walt_now, wake_ts, dur;
	unsigned long flags;

	if (!p || !fbg_sysctl_enabled())
		return;
	ext = marble_p1_ext(p);
	if (!(READ_ONCE(ext->fbg_state) & BIT(GAME_FRAME_GROUP_ID)))
		return;
	dur = READ_ONCE(game_ed_duration_ns);
	if (!dur || !READ_ONCE(game_ed_user_pid_ref))
		return;

	walt_now = sched_clock();
	wake_ts = fbg_task_wake_ts(p);
	if (!wake_ts || walt_now <= wake_ts || (walt_now - wake_ts) < dur)
		return;
	now = ktime_get_ns();
	start = READ_ONCE(fbg_rt[GAME_FRAME_GROUP_ID].start);
	if (start && (now <= start || (now - start) < dur))
		return;

	raw_spin_lock_irqsave(&fbg_ed_lock, flags);
	if (game_ed_user_pid_ref && now - game_ed_last_sig_ns >= FBG_ED_SIG_COOLDOWN_NS) {
		game_ed_last_sig_ns = now;
		irq_work_queue(&game_ed_irq_work);
	}
	raw_spin_unlock_irqrestore(&fbg_ed_lock, flags);
}

static const struct marble_fbg_ops fbg_walt_ops = {
	.freq_policy_util = fbg_freq_policy_util,
	.is_ed_task = fbg_is_ed_task,
	.game_ed_tick = fbg_game_ed_tick,
	.skip_migration = fbg_skip_migration,
};

void fbg_freq_update_group(int id, bool active, bool rescue, bool obtain_view,
			   u64 start, u64 until, u64 period,
			   u64 curr_scale, u64 prev_scale, u32 cpu_mask)
{
	unsigned long flags;
	u64 denom = max_t(u64, period, 1);

	if (id < SF_FRAME_GROUP_ID || id >= MAX_NUM_FBG_ID)
		return;

	raw_spin_lock_irqsave(&fbg_rt_lock, flags);
	fbg_rt[id].active = active;
	fbg_rt[id].rescue = rescue;
	fbg_rt[id].obtain_view = obtain_view;
	fbg_rt[id].start = start;
	fbg_rt[id].until = until;
	fbg_rt[id].period = period;
	fbg_rt[id].curr_util = min_t(u64, SCHED_CAPACITY_SCALE,
				     div64_u64(curr_scale << SCHED_CAPACITY_SHIFT, denom));
	fbg_rt[id].prev_util = min_t(u64, SCHED_CAPACITY_SCALE,
				     div64_u64(prev_scale << SCHED_CAPACITY_SHIFT, denom));
	fbg_rt[id].cpu_mask = cpu_mask;
	if (active && period)
		WRITE_ONCE(fbg_active_mask, fbg_active_mask | BIT(id));
	else
		WRITE_ONCE(fbg_active_mask, fbg_active_mask & ~BIT(id));
	raw_spin_unlock_irqrestore(&fbg_rt_lock, flags);
}

void fbg_freq_kick(u32 cpu_mask)
{
	u64 now;
	int cpu;

	if (!fbg_sysctl_enabled() || !cpu_mask)
		return;
	now = ktime_get_ns();
	if (now - READ_ONCE(fbg_last_kick_ns) < FBG_KICK_MIN_INTERVAL_NS)
		return;
	WRITE_ONCE(fbg_last_kick_ns, now);

	/* Kick one representative online CPU per cluster bit present in cpu_mask. */
	for_each_online_cpu(cpu) {
		if (cpu < 32 && (cpu_mask & BIT(cpu))) {
			walt_fbg_kick_cpu(cpu, 0);
			/* Skip remaining CPUs in the same Marble cluster (0-3, 4-6, 7). */
			if (cpu <= 3)
				cpu_mask &= ~0x0FU;
			else if (cpu <= 6)
				cpu_mask &= ~0x70U;
			else
				cpu_mask &= ~BIT(cpu);
		}
	}
}

int fbg_freq_apply_stune(const struct ofb_stune_data *d)
{
	unsigned long flags;
	int id = d->m_rtg.group_id;
	int i;

	if (d->m_rtg.level == STUNE_DEF) {
		raw_spin_lock_irqsave(&fbg_rt_lock, flags);
		for (i = SF_FRAME_GROUP_ID; i < MAX_NUM_FBG_ID; i++)
			fbg_init_group_defaults(i);
		raw_spin_unlock_irqrestore(&fbg_rt_lock, flags);
		return 0;
	}
	if (d->m_rtg.level == STUNE_SF)
		id = SF_FRAME_GROUP_ID;
	else if (!id)
		id = MULTI_FBG_ID + 1;
	if (id < SF_FRAME_GROUP_ID || id >= MAX_NUM_FBG_ID)
		return -EINVAL;

	/*
	 * OplusUIFirstManager.setTaskAnimation() passes -1 for untouched fields,
	 * 0xff for untouched vutil_margin, and STUNE_DEF (0x444546) to clear boosts.
	 */
	raw_spin_lock_irqsave(&fbg_rt_lock, flags);
	if (d->boost_freq == STUNE_DEF) {
		fbg_rt[id].stune[BOOST_DEF_FREQ] = 0;
		fbg_rt[id].stune[BOOST_DEF_MIGR] = 0;
	} else if (d->boost_freq >= 0) {
		fbg_rt[id].stune[BOOST_DEF_FREQ] = clamp(d->boost_freq, 0, 100);
	}
	if (d->boost_migr == STUNE_DEF)
		fbg_rt[id].stune[BOOST_DEF_MIGR] = 0;
	else if (d->boost_migr >= 0)
		fbg_rt[id].stune[BOOST_DEF_MIGR] = clamp(d->boost_migr, 0, 100);
	if (d->vutil_margin == STUNE_DEF)
		fbg_rt[id].vutil_margin = 0;
	else if (d->vutil_margin != 0xff)
		fbg_rt[id].vutil_margin = clamp(d->vutil_margin, -100, 100);
	if (d->util_frame_rate >= 0 && d->util_frame_rate != STUNE_DEF)
		fbg_rt[id].stune[BOOST_UTIL_FRAME_RATE] = clamp(d->util_frame_rate, 0, 240);
	if (d->util_min_threshold >= 0 && d->util_min_threshold != STUNE_DEF)
		fbg_rt[id].stune[BOOST_UTIL_MIN_THRESHOLD] = clamp(d->util_min_threshold, 0, 1024);
	if (d->util_min_obtain_view >= 0 && d->util_min_obtain_view != STUNE_DEF)
		fbg_rt[id].stune[BOOST_UTIL_MIN_OBTAIN_VIEW] = clamp(d->util_min_obtain_view, 0, 1024);
	if (d->util_min_timeout >= 0 && d->util_min_timeout != STUNE_DEF)
		fbg_rt[id].stune[BOOST_UTIL_MIN_TIMEOUT] = clamp(d->util_min_timeout, 0, 1024);
	if (d->ed_task_boost_mid_duration >= 0 && d->ed_task_boost_mid_duration != STUNE_DEF)
		fbg_rt[id].stune[BOOST_ED_TASK_MID_DURATION] =
			clamp(d->ed_task_boost_mid_duration, 0, FBG_ED_DURATION_MAX_NS);
	if (d->ed_task_boost_mid_util >= 0 && d->ed_task_boost_mid_util != STUNE_DEF)
		fbg_rt[id].stune[BOOST_ED_TASK_MID_UTIL] = clamp(d->ed_task_boost_mid_util, 0, 1024);
	if (d->ed_task_boost_max_duration >= 0 && d->ed_task_boost_max_duration != STUNE_DEF)
		fbg_rt[id].stune[BOOST_ED_TASK_MAX_DURATION] =
			clamp(d->ed_task_boost_max_duration, 0, FBG_ED_DURATION_MAX_NS);
	if (d->ed_task_boost_max_util >= 0 && d->ed_task_boost_max_util != STUNE_DEF)
		fbg_rt[id].stune[BOOST_ED_TASK_MAX_UTIL] = clamp(d->ed_task_boost_max_util, 0, 1024);
	if (d->ed_task_boost_timeout_duration >= 0 && d->ed_task_boost_timeout_duration != STUNE_DEF)
		fbg_rt[id].stune[BOOST_ED_TASK_TIME_OUT_DURATION] =
			clamp(d->ed_task_boost_timeout_duration, 0, FBG_ED_DURATION_MAX_NS);
	if (d->boost_sf_freq_nongpu >= 0 && d->boost_sf_freq_nongpu != STUNE_DEF)
		fbg_rt[id].stune[BOOST_SF_FREQ_NONGPU] = clamp(d->boost_sf_freq_nongpu, 0, 100);
	if (d->boost_sf_migr_nongpu >= 0 && d->boost_sf_migr_nongpu != STUNE_DEF)
		fbg_rt[id].stune[BOOST_SF_MIGR_NONGPU] = clamp(d->boost_sf_migr_nongpu, 0, 100);
	if (d->boost_sf_freq_gpu >= 0 && d->boost_sf_freq_gpu != STUNE_DEF)
		fbg_rt[id].stune[BOOST_SF_FREQ_GPU] = clamp(d->boost_sf_freq_gpu, 0, 100);
	if (d->boost_sf_migr_gpu >= 0 && d->boost_sf_migr_gpu != STUNE_DEF)
		fbg_rt[id].stune[BOOST_SF_MIGR_GPU] = clamp(d->boost_sf_migr_gpu, 0, 100);
	raw_spin_unlock_irqrestore(&fbg_rt_lock, flags);
	return 0;
}

int fbg_freq_set_sf_gpu(int level)
{
	unsigned long flags;

	raw_spin_lock_irqsave(&fbg_rt_lock, flags);
	fbg_rt[SF_FRAME_GROUP_ID].stune[BOOST_SF_IN_GPU] = !!level;
	raw_spin_unlock_irqrestore(&fbg_rt_lock, flags);
	return 0;
}

static int stune_show(struct seq_file *m, void *unused)
{
	unsigned long flags;
	int snap[MAX_NUM_FBG_ID][BOOST_MAX_TYPE];
	int i, j;

	if (!fb_system())
		return -EPERM;
	raw_spin_lock_irqsave(&fbg_rt_lock, flags);
	for (i = SF_FRAME_GROUP_ID; i < MAX_NUM_FBG_ID; i++)
		memcpy(snap[i], fbg_rt[i].stune, sizeof(snap[i]));
	raw_spin_unlock_irqrestore(&fbg_rt_lock, flags);

	for (i = SF_FRAME_GROUP_ID; i < MAX_NUM_FBG_ID; i++) {
		seq_printf(m, "grp_id:%d\n", i);
		for (j = 0; j < BOOST_MAX_TYPE; j++)
			seq_printf(m, "%s:%d ", stune_names[j], snap[i][j]);
		seq_putc(m, '\n');
	}
	return 0;
}

static int stune_open(struct inode *inode, struct file *file)
{
	return single_open(file, stune_show, NULL);
}

static ssize_t stune_write(struct file *file, const char __user *buf, size_t count, loff_t *pos)
{
	char text[128];
	int grp_id, boost_type, boost_val;
	unsigned long flags;

	if (!fb_system())
		return -EPERM;
	if (!count || count >= sizeof(text))
		return -EINVAL;
	if (copy_from_user(text, buf, count))
		return -EFAULT;
	if (memchr(text, '\0', count))
		return -EINVAL;
	text[count] = '\0';
	if (sscanf(strim(text), "%d %d %d", &grp_id, &boost_type, &boost_val) != 3)
		return -EINVAL;
	if (grp_id < SF_FRAME_GROUP_ID || grp_id >= MAX_NUM_FBG_ID ||
	    boost_type < 0 || boost_type >= BOOST_MAX_TYPE)
		return -EINVAL;

	if (boost_type == BOOST_UTIL_FRAME_RATE)
		boost_val = clamp(boost_val, 0, 240);
	else if (boost_type == BOOST_DEF_FREQ || boost_type == BOOST_DEF_MIGR ||
		 boost_type == BOOST_SF_FREQ_GPU || boost_type == BOOST_SF_MIGR_GPU ||
		 boost_type == BOOST_SF_FREQ_NONGPU || boost_type == BOOST_SF_MIGR_NONGPU)
		boost_val = clamp(boost_val, -100, 100);
	else if (boost_type == BOOST_SF_IN_GPU)
		boost_val = !!boost_val;
	else if (boost_type <= BOOST_UTIL_MIN_TIMEOUT ||
		 boost_type == BOOST_ED_TASK_MID_UTIL || boost_type == BOOST_ED_TASK_MAX_UTIL)
		boost_val = clamp(boost_val, 0, 1024);
	else
		boost_val = clamp(boost_val, 0, FBG_ED_DURATION_MAX_NS);

	raw_spin_lock_irqsave(&fbg_rt_lock, flags);
	fbg_rt[grp_id].stune[boost_type] = boost_val;
	raw_spin_unlock_irqrestore(&fbg_rt_lock, flags);
	return count;
}

static const struct proc_ops stune_ops = {
	.proc_open = stune_open,
	.proc_read = seq_read,
	.proc_write = stune_write,
	.proc_lseek = seq_lseek,
	.proc_release = single_release,
};

static int game_ed_show(struct seq_file *m, void *unused)
{
	u64 dur;
	pid_t pid;
	unsigned long flags;

	if (!fb_system())
		return -EPERM;
	raw_spin_lock_irqsave(&fbg_ed_lock, flags);
	dur = game_ed_duration_ns;
	pid = game_ed_user_pid;
	raw_spin_unlock_irqrestore(&fbg_ed_lock, flags);
	seq_printf(m, "ed_duration = %llu ns, ed_user_pid = %d\n", dur, pid);
	return 0;
}

static int game_ed_open(struct inode *inode, struct file *file)
{
	return single_open(file, game_ed_show, NULL);
}

static ssize_t game_ed_write(struct file *file, const char __user *buf, size_t count, loff_t *pos)
{
	char text[64];
	int dur, pid;
	struct pid *next_id = NULL, *old_id;
	u64 start_time = 0;
	unsigned long flags;

	if (!fb_system())
		return -EPERM;
	if (!count || count >= sizeof(text))
		return -EINVAL;
	if (copy_from_user(text, buf, count))
		return -EFAULT;
	if (memchr(text, '\0', count))
		return -EINVAL;
	text[count] = '\0';
	if (sscanf(strim(text), "%d %d", &dur, &pid) != 2 || dur < 0)
		return -EINVAL;
	dur = clamp(dur, 0, FBG_ED_DURATION_MAX_NS);

	if (pid > 0) {
		struct task_struct *t;

		next_id = find_get_pid(pid);
		if (!next_id)
			return -ESRCH;
		rcu_read_lock();
		t = pid_task(next_id, PIDTYPE_PID);
		if (t && !(READ_ONCE(t->flags) & PF_EXITING))
			start_time = t->start_time;
		else
			t = NULL;
		rcu_read_unlock();
		if (!t) {
			put_pid(next_id);
			return -ESRCH;
		}
	}

	raw_spin_lock_irqsave(&fbg_ed_lock, flags);
	game_ed_duration_ns = (u64)dur;
	game_ed_user_pid = next_id ? pid : -1;
	old_id = game_ed_user_pid_ref;
	game_ed_user_pid_ref = next_id;
	game_ed_user_start = start_time;
	raw_spin_unlock_irqrestore(&fbg_ed_lock, flags);

	put_pid(old_id);
	return count;
}

static const struct proc_ops game_ed_ops = {
	.proc_open = game_ed_open,
	.proc_read = seq_read,
	.proc_write = game_ed_write,
	.proc_lseek = seq_lseek,
	.proc_release = single_release,
};

int fbg_freq_init(struct proc_dir_entry *fb_dir)
{
	int i, ret;

	for (i = SF_FRAME_GROUP_ID; i < MAX_NUM_FBG_ID; i++)
		fbg_init_group_defaults(i);
	INIT_WORK(&game_ed_sig_work, fbg_game_ed_sig_work_fn);
	init_irq_work(&game_ed_irq_work, fbg_game_ed_irq_fn);

	stune_entry = proc_create("stune_boost", 0660, fb_dir, &stune_ops);
	if (!stune_entry)
		return -ENOMEM;
	proc_set_user(stune_entry, KUIDT_INIT(1000), KGIDT_INIT(1000));

	ed_entry = proc_create("game_ed_info", 0660, fb_dir, &game_ed_ops);
	if (!ed_entry) {
		proc_remove(stune_entry);
		stune_entry = NULL;
		return -ENOMEM;
	}
	proc_set_user(ed_entry, KUIDT_INIT(1000), KGIDT_INIT(1000));

	ret = walt_register_fbg_ops(&fbg_walt_ops);
	if (ret) {
		proc_remove(ed_entry);
		proc_remove(stune_entry);
		ed_entry = stune_entry = NULL;
	}
	return ret;
}

void fbg_freq_exit(void)
{
	struct pid *old;
	unsigned long flags;

	/* Parent fb_dir subtree was already removed by proc_remove(fb_dir). */
	ed_entry = stune_entry = NULL;
	walt_unregister_fbg_ops(&fbg_walt_ops);
	irq_work_sync(&game_ed_irq_work);
	cancel_work_sync(&game_ed_sig_work);

	raw_spin_lock_irqsave(&fbg_ed_lock, flags);
	old = game_ed_user_pid_ref;
	game_ed_user_pid_ref = NULL;
	game_ed_user_start = 0;
	game_ed_user_pid = -1;
	raw_spin_unlock_irqrestore(&fbg_ed_lock, flags);
	put_pid(old);
}
