/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _LINUX_MARBLE_SA_H
#define _LINUX_MARBLE_SA_H

#include <linux/ktime.h>
#include <linux/sched.h>
#include <linux/sched/walt.h>

#ifdef CONFIG_MARBLE_SA_CORE
/* Values exchanged with ColorOS. Not the native WALT low_latency bits. */
#define MSA_LIGHT	BIT(0)
#define MSA_HEAVY	BIT(1)
#define MSA_ANIMATOR	BIT(2)
#define MSA_LISTPICK	BIT(3)
#define MSA_TYPES	GENMASK(3, 0)
#define MSA_SWIFT	BIT(14)
#define MSA_PRIO	GENMASK(31, 24)
#define MSA_AUDIO	BIT(6)
#define MSA_LAUNCH	BIT(0)
#define MSA_SLIDE	BIT(1)
#define MSA_CAMERA	BIT(2)
#define MSA_ANIM_START	BIT(3)
#define MSA_ANIM	BIT(4)
#define MSA_INPUT	BIT(5)
#define MSA_LAUNCHER_SI BIT(6)

struct marble_sa_policy {
	u32 generation, enabled, scene, audio_enable, audio_status, audio_threshold;
	struct pid __rcu *top, *audio;
};
extern struct marble_sa_policy marble_sa;

static inline struct walt_task_struct *marble_sa_wts(struct task_struct *p)
{
	return (struct walt_task_struct *)p->android_vendor_data1;
}

static inline bool marble_sa_normal(struct task_struct *p)
{
	return READ_ONCE(p->policy) == SCHED_NORMAL && READ_ONCE(p->prio) >= MAX_RT_PRIO &&
	       !(READ_ONCE(p->flags) & (PF_KTHREAD | PF_EXITING));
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
	return ((ux | timed) & ~MSA_PRIO) | max(ux & MSA_PRIO, timed & MSA_PRIO);
}

static inline bool marble_sa_task_ux(struct task_struct *p)
{
	return READ_ONCE(marble_sa.enabled) && marble_sa_normal(p) &&
	       (marble_sa_system_ux(marble_sa_wts(p)) & (MSA_TYPES | MSA_SWIFT));
}

bool marble_walt_sa_ready(void);
void marble_walt_sa_refresh(struct task_struct *p);
void marble_sa_frame_hint(struct task_struct *p, u64 deadline_ns, bool rescue);
void marble_sa_game_hint(struct task_struct *p, u64 deadline_ns, bool rescue);
#else
static inline bool marble_sa_task_ux(struct task_struct *p) { return false; }
#endif
#endif
