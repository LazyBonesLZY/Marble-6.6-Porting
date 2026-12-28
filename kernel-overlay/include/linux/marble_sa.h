/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _LINUX_MARBLE_SA_H
#define _LINUX_MARBLE_SA_H

#include <linux/atomic.h>
#include <linux/ktime.h>
#include <linux/list.h>
#include <linux/sched.h>
#include <linux/sched/walt.h>

#ifdef CONFIG_MARBLE_SA_CORE
struct binder_proc;
struct cpufreq_policy;
struct cpumask;
struct proc_dir_entry;
struct rq;
struct sock;

/* Values exchanged with ColorOS. Not the native WALT low_latency bits. */
#define MSA_LIGHT	BIT(0)
#define MSA_HEAVY	BIT(1)
#define MSA_ANIMATOR	BIT(2)
#define MSA_LISTPICK	BIT(3)
#define MSA_TYPES	GENMASK(3, 0)
#define MSA_SWIFT	BIT(14)
#define MSA_PRIO	GENMASK(31, 24)
#define MSA_PRIO_MAX	10U
#define MSA_AUDIO	BIT(6)
/* Donor enum IM_FLAG_TYPE bit positions */
#define MSA_IM_SF		BIT(1)
#define MSA_IM_RENDERENGINE	BIT(3)
#define MSA_IM_WEBVIEW		BIT(4)
#define MSA_IM_CAMERA_HAL	BIT(5)
#define MSA_IM_AUDIO		BIT(6)
#define MSA_IM_HWBINDER		BIT(7)
#define MSA_IM_LAUNCHER		BIT(8)
#define MSA_IM_SS_LOCK_OWNER		BIT(10)
#define MSA_IM_FORBID_SET_CPU_AFFINITY	BIT(11)
#define MSA_IM_SYSTEMSERVER	BIT(12)
#define MSA_IM_MIDASD		BIT(13)
#define MSA_IM_AUDIO_CAMERA_HAL	BIT(14)
#define MSA_IM_AFFINITY_THREAD	BIT(15)
#define MSA_IM_TPD_SET_CPU_AFFINITY	BIT(16)
#define MSA_IM_COMPRESS_THREAD		BIT(17)
#define MSA_IM_RENDER_THREAD	BIT(18)
#define MSA_IM_GC_DAEMON	BIT(19)

#define MSA_LAUNCH	BIT(0)
#define MSA_SLIDE	BIT(1)
#define MSA_CAMERA	BIT(2)
#define MSA_ANIM_START	BIT(3)
#define MSA_ANIM	BIT(4)
#define MSA_INPUT	BIT(5)
#define MSA_LAUNCHER_SI BIT(6)
#define MSA_SCENE_EXT	BIT(8)
#define MSA_AFS_SCENE_BITS	7U

/*
 * Lockless 64-bit dynamic state packed inside walt_task_struct::sa_inherit_ux:
 *   bits  0..3  : MUTEX inherit refcount (0..15)
 *   bits  4..7  : RWSEM inherit refcount (0..15)
 *   bits  8..11 : FUTEX inherit refcount (0..15)
 *   bits 12..15 : BINDER sync inherit refcount (0..15)
 *   bits 16..19 : BINDER async inherit refcount (0..15)
 *   bits 20..23 : IO (F2FS checkpoint) inherit refcount (0..15)
 *   bits 40..43 : inherit chain depth (0..5)
 *   bits 44..47 : inherited ux_prio (0..10)
 *   bits 48..50 : preferred cluster + 1 (0=none, 1=Silver, 2=Gold, 3=Prime)
 *   bits 52..55 : task_overload abnormal flags
 *   bits 56..57 : explicit async binder ux_flag (0=off, 1=enqueue, 2=insert_queue, 3=multi_level)
 *   bit  58     : kernel multi-level async binder relay active
 */
enum msa_inherit_type {
	MSA_INH_MUTEX = 0,
	MSA_INH_RWSEM = 1,
	MSA_INH_FUTEX = 2,
	MSA_INH_BINDER = 3,
	MSA_INH_BINDER_ASYNC = 4,
	MSA_INH_IO = 5,
	MSA_INH_MAX = 6,
};

#define MSA_INH_SHIFT(t)	((unsigned int)(t) * 4U)
#define MSA_INH_MASK(t)		(0xFULL << MSA_INH_SHIFT(t))
#define MSA_INH_ANY_MASK	GENMASK_ULL(23, 0)
#define MSA_INH_DEPTH_SHIFT	40U
#define MSA_INH_DEPTH_MASK	GENMASK_ULL(43, 40)
#define MSA_INH_DEPTH_MAX	5U
#define MSA_INH_PRIO_SHIFT	44U
#define MSA_INH_PRIO_MASK	GENMASK_ULL(47, 44)
#define MSA_PREF_CLUS_SHIFT	48U
#define MSA_PREF_CLUS_MASK	GENMASK_ULL(50, 48)
#define MSA_ABNORMAL_SHIFT	52U
#define MSA_ABNORMAL_MASK	GENMASK_ULL(55, 52)
#define MSA_BINDER_UX_SHIFT	56U
#define MSA_BINDER_UX_MASK	GENMASK_ULL(57, 56)
#define MSA_BINDER_MULTI_RELAY	BIT_ULL(58)

/* WALT MVP priority range exclusively assigned to marble_sa UX tasks (WALT_LL_MVP_BASE + 1..10). */
#define MSA_WALT_SA_MVP_MIN	4
#define MSA_WALT_SA_MVP_MAX	13

#define MSA_ABNORMAL_OVERLOAD	BIT(0)
#define MSA_DDL_QUEUED		BIT(0)
#define MSA_DDL_EXPIRED		BIT(1)
#define MSA_RWSEM_DIRECT_RSTEAL	BIT(0)

/*
 * 48-byte P1 per-task extension overlaying task_struct::android_oem_data1[6].
 * Unused by stock Marble 6.6 task_struct code.
 */
struct marble_p1_task_ext {
	struct list_head ddl_node;	/* 16B: per-rq deadline list (off 0) */
	u64 ddl_enq_ts;			/*  8B: rq_clock at enqueue (off 16) */
	void *gts;			/*  8B: optional game_task_struct* (off 24) */
	u64 fbg_wake_ts;		/*  8B: frame_boost last wakeup ts (off 32) */
	u32 fbg_state;			/*  4B: frame group bitmap (off 40) */
	u16 ddl_ms;			/*  2B: deadline budget 0..5000ms (off 44) */
	u8 rwsem_flags;			/*  1B: rwsem_opt flags (off 46) */
	u8 ddl_active;			/*  1B: bits 0..1 DDL, bits 4..7 futex (off 47) */
};

static_assert(sizeof(struct marble_p1_task_ext) <=
	      sizeof(((struct task_struct *)0)->android_oem_data1));

static inline struct marble_p1_task_ext *marble_p1_ext(struct task_struct *p)
{
	return (struct marble_p1_task_ext *)p->android_oem_data1;
}

struct marble_sa_policy {
	u32 generation, enabled, scene, audio_enable, audio_status, audio_threshold;
	struct pid __rcu *top, *audio;
};
extern struct marble_sa_policy marble_sa;
extern u32 marble_eas_iowait_skip_min;

static inline struct walt_task_struct *marble_sa_wts(struct task_struct *p)
{
	return (struct walt_task_struct *)p->android_vendor_data1;
}

static inline bool marble_sa_fair_alive(struct task_struct *p)
{
	return READ_ONCE(p->policy) == SCHED_NORMAL && READ_ONCE(p->prio) >= MAX_RT_PRIO &&
	       !(READ_ONCE(p->flags) & PF_EXITING);
}

static inline bool marble_sa_normal(struct task_struct *p)
{
	if (!marble_sa_fair_alive(p))
		return false;
	if (unlikely(READ_ONCE(p->flags) & PF_KTHREAD)) {
		struct walt_task_struct *wts = marble_sa_wts(p);
		int mp = READ_ONCE(wts->mvp_prio);

		/*
		 * Only IO-checkpoint kthreads holding MSA_INH_IO (or draining
		 * their exclusive marble_sa WALT MVP slot 4..13 right after
		 * unset) may enter the UX/MVP path; all other kthreads stay out.
		 */
		return (((u64)atomic64_read(&wts->sa_inherit_ux) &
			 MSA_INH_MASK(MSA_INH_IO)) != 0) ||
		       (mp >= MSA_WALT_SA_MVP_MIN && mp <= MSA_WALT_SA_MVP_MAX);
	}
	return true;
}

/* Separate time-limited grants. The low bit distinguishes late-frame rescue. */
static inline u32 marble_sa_timed_ux(struct walt_task_struct *wts)
{
	u64 frame = READ_ONCE(wts->sa_frame_until);
	u64 game = READ_ONCE(wts->sa_game_until);
	u64 now;

	if (likely(!(frame | game)))
		return 0;
	now = ktime_get_ns();
	if ((frame > now && (frame & 1)) || (game > now && (game & 1)))
		return MSA_ANIMATOR | (10U << 24);
	return max(frame, game) > now ? MSA_LIGHT | (6U << 24) : 0;
}

static inline bool marble_sa_current(const struct walt_task_struct *wts)
{
	return smp_load_acquire(&wts->sa_generation) == READ_ONCE(marble_sa.generation);
}

/* Application hints never grant block priority or a Binder donation. */
static inline u32 marble_sa_system_ux(struct walt_task_struct *wts)
{
	u32 ux, pipe, timed = marble_sa_timed_ux(wts);

	if (!marble_sa_current(wts))
		return timed;

	ux = READ_ONCE(wts->sa_ux);
	pipe = READ_ONCE(wts->sa_pipe);
	if (pipe)
		ux = pipe & (MSA_PRIO | MSA_TYPES);
	if ((READ_ONCE(wts->sa_im) & MSA_AUDIO) && READ_ONCE(marble_sa.audio_enable))
		ux |= MSA_SWIFT;
	if (READ_ONCE(wts->sa_im) & MSA_IM_SS_LOCK_OWNER)
		ux |= MSA_LIGHT;
	return ((ux | timed) & ~MSA_PRIO) | max(ux & MSA_PRIO, timed & MSA_PRIO);
}

static inline u64 marble_sa_inherit_word(struct task_struct *p)
{
	return (u64)atomic64_read(&marble_sa_wts(p)->sa_inherit_ux);
}

static inline bool marble_sa_is_inherited(struct task_struct *p)
{
	return (marble_sa_inherit_word(p) & MSA_INH_ANY_MASK) != 0;
}

static inline u8 marble_sa_inherit_depth(struct task_struct *p)
{
	u64 w = marble_sa_inherit_word(p);

	if (!(w & MSA_INH_ANY_MASK))
		return 0;
	return (u8)((w & MSA_INH_DEPTH_MASK) >> MSA_INH_DEPTH_SHIFT);
}

static inline u32 marble_sa_effective_ux(struct task_struct *p)
{
	struct walt_task_struct *wts = marble_sa_wts(p);
	u32 ux = marble_sa_system_ux(wts);
	u64 inh = marble_sa_inherit_word(p);

	if (inh & MSA_INH_ANY_MASK) {
		u32 iprio = min_t(u32, (u32)((inh & MSA_INH_PRIO_MASK) >> MSA_INH_PRIO_SHIFT),
				  MSA_PRIO_MAX);
		u32 cur_prio = ux >> 24;

		ux |= MSA_LIGHT;
		if (iprio > cur_prio)
			ux = (ux & ~MSA_PRIO) | (iprio << 24);
	}
	return ux;
}

static inline int marble_sa_ux_prio(struct task_struct *p)
{
	u32 ux;
	unsigned int prio;

	if (!READ_ONCE(marble_sa.enabled) || !marble_sa_normal(p))
		return -1;
	ux = marble_sa_effective_ux(p);
	if (!(ux & (MSA_TYPES | MSA_SWIFT)))
		return -1;
	prio = min_t(unsigned int, ux >> 24, MSA_PRIO_MAX);
	if (!prio) {
		if (ux & MSA_SWIFT)
			prio = 6;
		else if (ux & MSA_ANIMATOR)
			prio = 5;
		else if (ux & MSA_LIGHT)
			prio = 3;
		else if (ux & MSA_HEAVY)
			prio = 2;
		else
			prio = 1;
	}
	return (int)prio;
}

static inline bool marble_sa_task_ux(struct task_struct *p)
{
	return marble_sa_ux_prio(p) >= 0;
}

static inline int marble_sa_pref_cluster(struct task_struct *p)
{
	u64 w = marble_sa_inherit_word(p);
	unsigned int v = (unsigned int)((w & MSA_PREF_CLUS_MASK) >> MSA_PREF_CLUS_SHIFT);

	return v ? (int)(v - 1U) : -1;
}

static inline u8 marble_sa_abnormal_flags(struct task_struct *p)
{
	u64 w = marble_sa_inherit_word(p);

	return (u8)((w & MSA_ABNORMAL_MASK) >> MSA_ABNORMAL_SHIFT);
}

static inline u8 marble_sa_binder_ux_flag(struct task_struct *p)
{
	u64 w = marble_sa_inherit_word(p);

	return (u8)((w & MSA_BINDER_UX_MASK) >> MSA_BINDER_UX_SHIFT);
}

static inline bool marble_sa_binder_multi_relay(struct task_struct *p)
{
	return (marble_sa_inherit_word(p) & MSA_BINDER_MULTI_RELAY) != 0;
}

static inline void marble_sa_set_binder_multi_relay(struct task_struct *p, bool enable)
{
	struct walt_task_struct *wts;

	if (!p)
		return;
	wts = marble_sa_wts(p);
	if (enable)
		atomic64_or((s64)MSA_BINDER_MULTI_RELAY, &wts->sa_inherit_ux);
	else
		atomic64_andnot((s64)MSA_BINDER_MULTI_RELAY, &wts->sa_inherit_ux);
}

/*
 * Write explicit 2-bit async binder ux_flag (0..3) into sa_inherit_ux[57:56].
 * Preserves mode 3 (OBS_ASYNC_UX_MULTI_LEVEL) without legacy >2 clamping.
 */
static inline void marble_sa_set_binder_ux_mode(struct task_struct *p, u8 mode)
{
	struct walt_task_struct *wts;
	u64 old, next;

	if (!p)
		return;
	if (mode > 3U)
		mode = 3U;
	wts = marble_sa_wts(p);
	old = (u64)atomic64_read(&wts->sa_inherit_ux);
	do {
		next = (old & ~MSA_BINDER_UX_MASK) |
		       (((u64)(mode & 0x3U)) << MSA_BINDER_UX_SHIFT);
	} while (!atomic64_try_cmpxchg(&wts->sa_inherit_ux, (s64 *)&old, (s64)next));
}

/*
 * Refcounted IO-checkpoint (F2FS f2fs_issue_ckpt kthread) UX inheritance.
 * Returns true iff the 4-bit MSA_INH_IO refcount actually incremented so
 * improve/restore callers maintain strict 1:1 refcount balance.
 */
static inline bool marble_sa_try_inc_io_inherit(struct task_struct *owner,
						u8 ux_prio, u8 depth)
{
	struct walt_task_struct *wts;
	u64 old, next, cnt, prio, cur_prio, cur_depth, new_depth;
	const u64 shift = MSA_INH_SHIFT(MSA_INH_IO);
	const u64 mask = MSA_INH_MASK(MSA_INH_IO);

	if (!owner || depth >= MSA_INH_DEPTH_MAX ||
	    !READ_ONCE(marble_sa.enabled) || !marble_sa_fair_alive(owner))
		return false;
	wts = marble_sa_wts(owner);
	prio = min_t(u64, ux_prio, MSA_PRIO_MAX);
	new_depth = min_t(u64, depth + 1U, MSA_INH_DEPTH_MAX);

	old = (u64)atomic64_read(&wts->sa_inherit_ux);
	do {
		cnt = (old & mask) >> shift;
		if (cnt >= 15ULL)
			return false;
		next = (old & ~mask) | ((cnt + 1ULL) << shift);
		cur_prio = (old & MSA_INH_PRIO_MASK) >> MSA_INH_PRIO_SHIFT;
		if (!(old & MSA_INH_ANY_MASK) || prio > cur_prio)
			next = (next & ~MSA_INH_PRIO_MASK) | (prio << MSA_INH_PRIO_SHIFT);
		cur_depth = (old & MSA_INH_DEPTH_MASK) >> MSA_INH_DEPTH_SHIFT;
		if (!(old & MSA_INH_ANY_MASK) || new_depth < cur_depth)
			next = (next & ~MSA_INH_DEPTH_MASK) | (new_depth << MSA_INH_DEPTH_SHIFT);
	} while (!atomic64_try_cmpxchg(&wts->sa_inherit_ux, (s64 *)&old, (s64)next));

	return true;
}

/* Unload-safe RCU hook tables registered into sched-walt.ko */
struct marble_fbg_ops {
	bool (*freq_policy_util)(unsigned int policy_flags,
				 const struct cpumask *query_cpus,
				 unsigned long *util);
	bool (*is_ed_task)(struct task_struct *tsk, u64 wall_clock);
	void (*game_ed_tick)(struct task_struct *curr);
	bool (*skip_migration)(struct task_struct *p, int src_cpu, int dst_cpu);
};

struct marble_cb_ops {
	void (*cb_stuff_init)(struct cpufreq_policy *policy);
	void (*cb_update)(struct cpufreq_policy *policy, u64 time);
	unsigned int (*cb_cap)(struct cpufreq_policy *policy, unsigned int freq);
	void (*cb_ceiling_free)(bool free);
	void (*cb_game_bypass)(bool active);
};

struct marble_overload_ops {
	void (*test_overload)(struct task_struct *p);
	bool (*skip_fbt_cpu)(struct task_struct *p, int src_cpu, int dst_cpu);
};

struct marble_ddl_ops {
	void (*on_hit)(struct task_struct *p);
};

struct marble_yield_ops {
	/* Called under rcu_read_lock(); return sleep duration in us (0 = no sleep). */
	unsigned int (*before_yield)(long *skip);
};

struct marble_eas_ops {
	void (*set_iowait)(struct task_struct *p, int *should_iowait_boost);
	void (*update_cpu_capacity)(int cpu, unsigned long *capacity);
};

struct marble_stune_ops {
	void (*on_enqueue)(struct task_struct *p, int cpu);
	void (*on_dequeue)(struct task_struct *p, int cpu);
	bool (*apply_util)(int cpu, unsigned long *util);
};

struct marble_net_rvh_ops {
	void (*udp_recvmsg)(struct sock *sk);
};

struct marble_binder_fg_ops {
	/* Called under proc->inner_lock and rcu_read_lock(); must not sleep. */
	struct list_head *(*fg_list_head)(struct binder_proc *proc);
};

bool marble_walt_sa_ready(void);
void marble_walt_sa_refresh(struct task_struct *p);
void marble_walt_sa_refresh_deferred(struct task_struct *p);
void marble_sa_set_inherit_ux(struct task_struct *owner, enum msa_inherit_type type,
			      u8 ux_prio, u8 depth);
void marble_sa_upgrade_inherit_ux(struct task_struct *owner, enum msa_inherit_type type,
				  u8 ux_prio, u8 depth);
void marble_sa_unset_inherit_ux(struct task_struct *owner, enum msa_inherit_type type);
void marble_sa_clear_all_inherit(void);
void marble_sa_set_pref_cluster(struct task_struct *p, int cluster);
void marble_sa_clear_all_pref_cluster(void);
void marble_sa_set_abnormal_flag(struct task_struct *p, u8 flags);
void marble_sa_clear_all_abnormal(void);
void marble_sa_set_binder_ux_flag(struct task_struct *p, u8 flag);
void marble_sa_clear_all_binder_ux_flag(void);
void marble_sa_frame_hint(struct task_struct *p, u64 deadline_ns, bool rescue);
void marble_sa_game_hint(struct task_struct *p, u64 deadline_ns, bool rescue);
enum msa_ux_tl_cls {
	MSA_TL_LIGHT = 0,
	MSA_TL_HEAVY,
	MSA_TL_ANIMATOR,
	MSA_TL_LISTPICK,
	MSA_TL_SWIFT,
	MSA_TL_DDL,
	MSA_TL_MAX,
};

enum msa_im_hit_cat {
	MSA_IM_HIT_CAMERA = 0,
	MSA_IM_HIT_INPUT,
	MSA_IM_HIT_ANIM,
	MSA_IM_HIT_AUDIO,
	MSA_IM_HIT_HWBINDER,
	MSA_IM_HIT_CAM_SUPPRESSED,
	MSA_IM_HIT_APP_UX,
	MSA_IM_HIT_SS_LOCK,
	MSA_IM_HIT_SYSTEMSERVER,
	MSA_IM_HIT_MAX,
};

struct marble_ux_tl_snap {
	u64 enqueues[MSA_TL_MAX];
	u64 dequeues[MSA_TL_MAX];
	u64 ticks[MSA_TL_MAX];
	u64 runtime_ns[MSA_TL_MAX];
	u64 vruntime_credit_ns[MSA_TL_MAX];
	u64 im_hits[MSA_IM_HIT_MAX];
	bool enabled;
};

void marble_sa_read_ux_tl(struct marble_ux_tl_snap *out);
void marble_sa_reset_ux_tl(void);
void marble_sa_set_ux_tl_enabled(bool en);
bool marble_sa_ux_tl_enabled(void);
void marble_sa_im_hit(enum msa_im_hit_cat cat);
int marble_register_net_rvh_ops(const struct marble_net_rvh_ops *ops);
void marble_unregister_net_rvh_ops(const struct marble_net_rvh_ops *ops);
int marble_register_binder_fg_ops(const struct marble_binder_fg_ops *ops);
void marble_unregister_binder_fg_ops(const struct marble_binder_fg_ops *ops);
struct list_head *marble_binder_fg_list_head(struct binder_proc *proc);

/* Integration exports between oplus_bsp_frame_boost.ko and oplus_bsp_uad.ko */
int fbg_ua_get_util_info(unsigned long *prev, unsigned long *curr);
int fbg_ua_notify_status(int status);
int cfbt_register_cx_voter(int (*fn)(int enable, int period_ms));
void cfbt_unregister_cx_voter(int (*fn)(int enable, int period_ms));

struct proc_dir_entry *marble_sa_proc_root(void);

int walt_register_fbg_ops(const struct marble_fbg_ops *ops);
void walt_unregister_fbg_ops(const struct marble_fbg_ops *ops);
void walt_fbg_kick_cpu(int cpu, unsigned int walt_flags);

int walt_register_cb_ops(const struct marble_cb_ops *ops);
void walt_unregister_cb_ops(const struct marble_cb_ops *ops);
void walt_cb_set_game_bypass(bool active);

int walt_register_overload_ops(const struct marble_overload_ops *ops);
void walt_unregister_overload_ops(const struct marble_overload_ops *ops);

int walt_register_ddl_ops(const struct marble_ddl_ops *ops);
void walt_unregister_ddl_ops(const struct marble_ddl_ops *ops);

int walt_register_yield_ops(const struct marble_yield_ops *ops);
void walt_unregister_yield_ops(const struct marble_yield_ops *ops);

int walt_register_eas_ops(const struct marble_eas_ops *ops);
void walt_unregister_eas_ops(const struct marble_eas_ops *ops);
int walt_register_stune_ops(const struct marble_stune_ops *ops);
void walt_unregister_stune_ops(const struct marble_stune_ops *ops);
struct proc_dir_entry *marble_sa_binder_proc_dir(void);
struct proc_dir_entry *oplus_uad_proc_dir(void);
bool marble_sa_task_in_cpugrp(struct task_struct *p);
bool afs_config_get_scene(int scene_type, int *anim_type, int *enhance_level);
#else
struct binder_proc;
static inline bool marble_sa_task_ux(struct task_struct *p) { return false; }
static inline int marble_sa_ux_prio(struct task_struct *p) { return -1; }
static inline bool marble_sa_task_in_cpugrp(struct task_struct *p) { return false; }
static inline struct list_head *marble_binder_fg_list_head(struct binder_proc *proc)
{
	return NULL;
}
#endif
#endif
