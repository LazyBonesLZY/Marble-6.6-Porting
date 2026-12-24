// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2020-2022 Oplus. All rights reserved.
 * Marble 6.6 port: non-conflicting sched_switch UX/RT preemption telemetry.
 *
 * Donor sched_assist_locking.c hooked android_rvh_entity_tick (single-probe
 * RVH owned by sched-walt), registered sched_assist_locking_ops, and wrote
 * task_struct::android_oem_data1 (owned by struct marble_p1_task_ext).
 * Those are intentionally omitted here; this file collects opt-in read-only
 * switch/preemption telemetry when LK_SCHED_ENABLE is set (default OFF).
 */

#include <linux/kernel.h>
#include <linux/marble_sa.h>
#include <linux/percpu.h>
#include <linux/sched/rt.h>
#include <linux/seq_file.h>
#include <trace/events/sched.h>

#include "locking_main.h"

struct lk_sched_cpu_stats {
	u64 switches;
	u64 ux_preempted;
	u64 ux_voluntary;
	u64 rt_preempted;
	u64 non_ux_preempt_ux;
	u64 ux_preempt_non_ux;
};

static struct lk_sched_cpu_stats __percpu *sched_cpu_stats;

int sched_assist_locking_alloc(void)
{
	sched_cpu_stats = alloc_percpu(struct lk_sched_cpu_stats);
	return sched_cpu_stats ? 0 : -ENOMEM;
}

void sched_assist_locking_free(void)
{
	free_percpu(sched_cpu_stats);
	sched_cpu_stats = NULL;
}

static void lk_sched_switch_probe(void *unused, bool preempt,
				  struct task_struct *prev,
				  struct task_struct *next,
				  unsigned int prev_state)
{
	struct lk_sched_cpu_stats *s;
	bool prev_ux, next_ux, prev_rt;

	(void)unused;
	(void)prev_state;

	if (!locking_opt_ready() || !locking_opt_enable(LK_SCHED_ENABLE) ||
	    unlikely(!sched_cpu_stats))
		return;

	s = this_cpu_ptr(sched_cpu_stats);
	s->switches++;

	prev_rt = rt_task(prev);
	prev_ux = marble_sa_task_ux(prev);
	next_ux = marble_sa_task_ux(next);

	if (preempt) {
		if (prev_rt)
			s->rt_preempted++;
		else if (prev_ux)
			s->ux_preempted++;
		if (prev_ux && !next_ux && !rt_task(next))
			s->non_ux_preempt_ux++;
		else if (!prev_ux && !prev_rt && next_ux)
			s->ux_preempt_non_ux++;
	} else if (prev_ux) {
		s->ux_voluntary++;
	}
}

void sched_assist_locking_show_seq(struct seq_file *m)
{
	struct lk_sched_cpu_stats sum = {};
	int cpu;

	if (likely(sched_cpu_stats)) {
		for_each_possible_cpu(cpu) {
			struct lk_sched_cpu_stats *s =
				per_cpu_ptr(sched_cpu_stats, cpu);

			sum.switches += READ_ONCE(s->switches);
			sum.ux_preempted += READ_ONCE(s->ux_preempted);
			sum.ux_voluntary += READ_ONCE(s->ux_voluntary);
			sum.rt_preempted += READ_ONCE(s->rt_preempted);
			sum.non_ux_preempt_ux += READ_ONCE(s->non_ux_preempt_ux);
			sum.ux_preempt_non_ux += READ_ONCE(s->ux_preempt_non_ux);
		}
	}

	seq_printf(m, "enabled %d\n",
		   locking_opt_enable(LK_SCHED_ENABLE) ? 1 : 0);
	seq_printf(m, "switches %llu\n", sum.switches);
	seq_printf(m, "ux_preempted %llu\n", sum.ux_preempted);
	seq_printf(m, "ux_voluntary %llu\n", sum.ux_voluntary);
	seq_printf(m, "rt_preempted %llu\n", sum.rt_preempted);
	seq_printf(m, "non_ux_preempt_ux %llu\n", sum.non_ux_preempt_ux);
	seq_printf(m, "ux_preempt_non_ux %llu\n", sum.ux_preempt_non_ux);
	seq_puts(m, "locking_protect_rvh_owned_by sched-walt\n");
}

int sched_assist_locking_init(void)
{
	return register_trace_sched_switch(lk_sched_switch_probe, NULL);
}

void sched_assist_locking_exit(void)
{
	unregister_trace_sched_switch(lk_sched_switch_probe, NULL);
}
