// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2020-2022 Oplus. All rights reserved.
 * Marble 6.6 port: opt-in mutex OSQ spin-budget tuning & UX-waiter spin deferral.
 *
 * Coexistence notes:
 *  - oplus_bsp_sched_assist (sa_locking.c) owns UX inheritance and waiter ordering.
 *  - sched-walt (marble_task_info.c) already enforces a 60/100us OSQ budget.
 *  - When LK_OSQ_ENABLE is explicitly enabled (default OFF), this module can
 *    enforce stricter spin budgets and defer non-UX spinners using our own
 *    waiter hash table. It never undoes a veto from sched-walt, never mutates
 *    *cnt, and never touches task_struct or mutex android_oem_data1.
 */

#include <linux/kernel.h>
#include <linux/marble_sa.h>
#include <linux/module.h>
#include <linux/percpu.h>
#include <linux/sched/clock.h>
#include <linux/sched/rt.h>
#include <trace/hooks/dtask.h>

#include "kern_lock_stat.h"
#include "locking_main.h"
#include "mutex.h"

static unsigned int mutex_opt_spin_time_threshold = 60U * NSEC_PER_USEC;
static unsigned int mutex_ux_opt_spin_time_threshold = 100U * NSEC_PER_USEC;

module_param(mutex_opt_spin_time_threshold, uint, 0660);
MODULE_PARM_DESC(mutex_opt_spin_time_threshold,
		 "Opt-in non-UX mutex OSQ spin budget in ns (1000..5000000)");
module_param(mutex_ux_opt_spin_time_threshold, uint, 0660);
MODULE_PARM_DESC(mutex_ux_opt_spin_time_threshold,
		 "Opt-in UX mutex OSQ spin budget in ns (1000..5000000)");

static struct lk_mutex_osq_state __percpu *mutex_osq_cpu;

int mutex_osq_alloc(void)
{
	mutex_osq_cpu = alloc_percpu(struct lk_mutex_osq_state);
	return mutex_osq_cpu ? 0 : -ENOMEM;
}

void mutex_osq_free(void)
{
	free_percpu(mutex_osq_cpu);
	mutex_osq_cpu = NULL;
}

static void lk_mutex_opt_spin_start(void *unused, struct mutex *lock,
				    bool *time_out, int *cnt)
{
	struct lk_mutex_osq_state *s;
	unsigned int budget;
	u64 now;

	(void)lock;
	(void)cnt;

	if (!time_out || *time_out)
		return;
	if (!locking_opt_ready() || !locking_opt_enable(LK_OSQ_ENABLE) ||
	    unlikely(!mutex_osq_cpu))
		return;

	s = this_cpu_ptr(mutex_osq_cpu);

	if (!s->budget_ns) {
		budget = marble_sa_task_ux(current) ?
			 READ_ONCE(mutex_ux_opt_spin_time_threshold) :
			 READ_ONCE(mutex_opt_spin_time_threshold);
		s->budget_ns = clamp_t(unsigned int, budget,
				       LK_OSQ_BUDGET_MIN_NS,
				       LK_OSQ_BUDGET_MAX_NS);
		s->start_ns = sched_clock();
		s->loops = 0;
		s->expired = false;
		s->attempts++;
		return;
	}

	if (s->expired) {
		*time_out = true;
		return;
	}

	if (++s->loops & 15U)
		return;

	now = sched_clock();
	if (now >= s->start_ns && now - s->start_ns >= s->budget_ns) {
		s->timeouts++;
		s->expired = true;
		*time_out = true;
	}
}

static void lk_mutex_opt_spin_finish(void *unused, struct mutex *lock,
				     bool taken)
{
	struct lk_mutex_osq_state *s;
	u64 now, delta;

	(void)lock;

	if (unlikely(!mutex_osq_cpu))
		return;

	s = this_cpu_ptr(mutex_osq_cpu);
	if (!s->budget_ns)
		return;

	now = sched_clock();
	delta = now >= s->start_ns ? now - s->start_ns : 0;
	if (taken)
		s->taken++;
	s->budget_ns = 0;
	s->expired = false;

	if (locking_opt_ready() && locking_opt_enable(LK_MONITOR_ENABLE))
		handle_wait_stats(LK_STAT_OSQ_MUTEX, delta);
}

static void lk_mutex_can_spin_on_owner(void *unused, struct mutex *lock,
				       int *retval)
{
	if (!lock || !retval || !*retval)
		return;
	if (!locking_opt_ready() || !locking_opt_enable(LK_OSQ_ENABLE) ||
	    unlikely(!mutex_osq_cpu))
		return;
	if (rt_task(current) || marble_sa_task_ux(current))
		return;

	if (lk_osq_veto_non_ux() || lk_has_ux_waiter(lock)) {
		this_cpu_inc(mutex_osq_cpu->deferred);
		*retval = 0;
	}
}

void mutex_osq_get_stats(u64 *attempts, u64 *taken, u64 *timeouts,
			 u64 *deferred)
{
	u64 a = 0, t = 0, to = 0, d = 0;
	int cpu;

	if (likely(mutex_osq_cpu)) {
		for_each_possible_cpu(cpu) {
			struct lk_mutex_osq_state *s =
				per_cpu_ptr(mutex_osq_cpu, cpu);

			a += READ_ONCE(s->attempts);
			t += READ_ONCE(s->taken);
			to += READ_ONCE(s->timeouts);
			d += READ_ONCE(s->deferred);
		}
	}
	*attempts = a;
	*taken = t;
	*timeouts = to;
	*deferred = d;
}

void mutex_osq_get_cfg(unsigned int *non_ux_ns, unsigned int *ux_ns)
{
	*non_ux_ns = READ_ONCE(mutex_opt_spin_time_threshold);
	*ux_ns = READ_ONCE(mutex_ux_opt_spin_time_threshold);
}

int mutex_osq_set_cfg(unsigned int non_ux_ns, unsigned int ux_ns)
{
	if (non_ux_ns < LK_OSQ_BUDGET_MIN_NS ||
	    non_ux_ns > LK_OSQ_BUDGET_MAX_NS ||
	    ux_ns < LK_OSQ_BUDGET_MIN_NS ||
	    ux_ns > LK_OSQ_BUDGET_MAX_NS)
		return -ERANGE;

	WRITE_ONCE(mutex_opt_spin_time_threshold, non_ux_ns);
	WRITE_ONCE(mutex_ux_opt_spin_time_threshold, ux_ns);
	return 0;
}

int register_mutex_vendor_hooks(void)
{
	int ret;

	ret = register_trace_android_vh_mutex_opt_spin_start(
		lk_mutex_opt_spin_start, NULL);
	if (ret)
		return ret;

	ret = register_trace_android_vh_mutex_opt_spin_finish(
		lk_mutex_opt_spin_finish, NULL);
	if (ret)
		goto err_start;

	ret = register_trace_android_vh_mutex_can_spin_on_owner(
		lk_mutex_can_spin_on_owner, NULL);
	if (ret)
		goto err_finish;

	return 0;

err_finish:
	unregister_trace_android_vh_mutex_opt_spin_finish(
		lk_mutex_opt_spin_finish, NULL);
err_start:
	unregister_trace_android_vh_mutex_opt_spin_start(
		lk_mutex_opt_spin_start, NULL);
	return ret;
}

void unregister_mutex_vendor_hooks(void)
{
	unregister_trace_android_vh_mutex_can_spin_on_owner(
		lk_mutex_can_spin_on_owner, NULL);
	unregister_trace_android_vh_mutex_opt_spin_finish(
		lk_mutex_opt_spin_finish, NULL);
	unregister_trace_android_vh_mutex_opt_spin_start(
		lk_mutex_opt_spin_start, NULL);
}
