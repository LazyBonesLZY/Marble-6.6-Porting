// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2020-2022 Oplus. All rights reserved.
 * Marble 6.6 port: opt-in rwsem OSQ spin-budget tuning, UX-waiter spin
 * deferral, and read-trylock-failed contention telemetry.
 *
 * Coexistence notes:
 *  - oplus_bsp_sched_assist (sa_locking.c) owns alter_rwsem_list_add and
 *    RWSEM UX inheritance.
 *  - sched-walt (marble_task_info.c) already enforces a 15/40us OSQ budget.
 *  - Never undoes a veto from sched-walt, never mutates *cnt, and never
 *    touches task_struct or rw_semaphore android_oem_data1.
 */

#include <linux/atomic.h>
#include <linux/jiffies.h>
#include <linux/kernel.h>
#include <linux/list.h>
#include <linux/marble_sa.h>
#include <linux/math64.h>
#include <linux/module.h>
#include <linux/percpu.h>
#include <linux/preempt.h>
#include <linux/proc_fs.h>
#include <linux/sched/clock.h>
#include <linux/sched/rt.h>
#include <linux/seq_file.h>
#include <linux/spinlock.h>
#include <trace/hooks/dtask.h>
#include <trace/hooks/rwsem.h>

#include "kern_lock_stat.h"
#include "locking_main.h"
#include "rwsem.h"

/* Exact Linux 6.6.165 kernel/locking/rwsem.c count bit masks & waiter layout */
#define RWSEM_WRITER_LOCKED	(1UL << 0)
#define RWSEM_FLAG_WAITERS	(1UL << 1)
#define RWSEM_FLAG_HANDOFF	(1UL << 2)
#define RWSEM_FLAG_READFAIL	(1UL << (BITS_PER_LONG - 1))

#define RWSEM_READER_SHIFT	8
#define RWSEM_READER_BIAS	(1UL << RWSEM_READER_SHIFT)
#define RWSEM_READER_MASK	(~(RWSEM_READER_BIAS - 1))
#define RWSEM_WRITER_MASK	RWSEM_WRITER_LOCKED

#define RWSEM_WAIT_TIMEOUT	DIV_ROUND_UP(HZ, 250)

#define LK_RWSEM_PRIO_NORMAL_MS	64U
#define LK_RWSEM_PRIO_UX_MS	8U

enum rwsem_waiter_type {
	RWSEM_WAITING_FOR_WRITE,
	RWSEM_WAITING_FOR_READ,
};

struct rwsem_waiter {
	struct list_head list;
	struct task_struct *task;
	enum rwsem_waiter_type type;
	unsigned long timeout;
	bool handoff_set;
};

enum rwsem_process_type {
	RWSEM_PROCESS_NORMAL = 0,
	RWSEM_PROCESS_UX = 1,
	RWSEM_PROCESS_RT = 2,
	RWSEM_PROCESS_MAX,
};

static atomic64_t rwsem_priority_bypass_count = ATOMIC64_INIT(0);
static atomic64_t rwsem_priority_blocked_count = ATOMIC64_INIT(0);
static atomic64_t rwsem_priority_attempt_count = ATOMIC64_INIT(0);
static struct proc_dir_entry *rwsem_priority_stats_entry;

static unsigned int rwsem_opt_spin_time_threshold = 15U * NSEC_PER_USEC;
static unsigned int rwsem_ux_opt_spin_time_threshold = 40U * NSEC_PER_USEC;

module_param(rwsem_opt_spin_time_threshold, uint, 0660);
MODULE_PARM_DESC(rwsem_opt_spin_time_threshold,
		 "Opt-in non-UX rwsem OSQ spin budget in ns (1000..5000000)");
module_param(rwsem_ux_opt_spin_time_threshold, uint, 0660);
MODULE_PARM_DESC(rwsem_ux_opt_spin_time_threshold,
		 "Opt-in UX rwsem OSQ spin budget in ns (1000..5000000)");

struct lk_rwsem_trylock_cpu {
	u64 ux_fail;
	u64 rt_fail;
	u64 ot_fail;
};

static struct lk_rwsem_osq_state __percpu *rwsem_osq_cpu;
static struct lk_rwsem_trylock_cpu __percpu *rwsem_trylock_cpu;

int rwsem_osq_alloc(void)
{
	rwsem_osq_cpu = alloc_percpu(struct lk_rwsem_osq_state);
	if (!rwsem_osq_cpu)
		return -ENOMEM;

	rwsem_trylock_cpu = alloc_percpu(struct lk_rwsem_trylock_cpu);
	if (!rwsem_trylock_cpu) {
		free_percpu(rwsem_osq_cpu);
		rwsem_osq_cpu = NULL;
		return -ENOMEM;
	}
	return 0;
}

void rwsem_osq_free(void)
{
	free_percpu(rwsem_trylock_cpu);
	rwsem_trylock_cpu = NULL;
	free_percpu(rwsem_osq_cpu);
	rwsem_osq_cpu = NULL;
}

static void lk_rwsem_opt_spin_start(void *unused, struct rw_semaphore *sem,
				    bool *time_out, int *cnt, bool chk_only)
{
	struct lk_rwsem_osq_state *s;
	unsigned int budget;
	u64 now;

	(void)sem;
	(void)cnt;

	if (!time_out || *time_out)
		return;
	if (!locking_opt_ready() || !locking_opt_enable(LK_OSQ_ENABLE) ||
	    unlikely(!rwsem_osq_cpu))
		return;

	s = this_cpu_ptr(rwsem_osq_cpu);

	if (!s->budget_ns) {
		if (chk_only)
			return;
		budget = marble_sa_task_ux(current) ?
			 READ_ONCE(rwsem_ux_opt_spin_time_threshold) :
			 READ_ONCE(rwsem_opt_spin_time_threshold);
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

static void lk_rwsem_opt_spin_finish(void *unused, struct rw_semaphore *sem,
				     bool taken)
{
	struct lk_rwsem_osq_state *s;
	u64 now, delta;

	(void)sem;

	if (unlikely(!rwsem_osq_cpu))
		return;

	s = this_cpu_ptr(rwsem_osq_cpu);
	if (!s->budget_ns)
		return;

	now = sched_clock();
	delta = now >= s->start_ns ? now - s->start_ns : 0;
	if (taken)
		s->taken++;
	s->budget_ns = 0;
	s->expired = false;

	if (locking_opt_ready() && locking_opt_enable(LK_MONITOR_ENABLE))
		handle_wait_stats(LK_STAT_OSQ_RWSEM_WRITE, delta);
}

static void lk_rwsem_can_spin_on_owner(void *unused, struct rw_semaphore *sem,
				       bool *ret)
{
	if (!sem || !ret || !*ret)
		return;
	if (!locking_opt_ready() || !locking_opt_enable(LK_OSQ_ENABLE) ||
	    unlikely(!rwsem_osq_cpu))
		return;
	if (rt_task(current) || marble_sa_task_ux(current))
		return;

	if (lk_osq_veto_non_ux() || lk_has_ux_waiter(sem)) {
		this_cpu_inc(rwsem_osq_cpu->deferred);
		*ret = false;
	}
}

static enum rwsem_process_type rwsem_get_process_type(struct task_struct *task)
{
	if (!task)
		return RWSEM_PROCESS_NORMAL;

	if (rt_task(task))
		return RWSEM_PROCESS_RT;

	if (marble_sa_task_ux(task))
		return RWSEM_PROCESS_UX;

	return RWSEM_PROCESS_NORMAL;
}

static unsigned long rwsem_get_wait_threshold(enum rwsem_process_type type)
{
	switch (type) {
	case RWSEM_PROCESS_NORMAL:
		return msecs_to_jiffies(LK_RWSEM_PRIO_NORMAL_MS);
	case RWSEM_PROCESS_UX:
		return msecs_to_jiffies(LK_RWSEM_PRIO_UX_MS);
	case RWSEM_PROCESS_RT:
	default:
		return 0;
	}
}

static inline bool rwsem_priority_count_eligible(long count)
{
	if (count < 0)
		return false;
	if (count & (RWSEM_WRITER_MASK | RWSEM_FLAG_HANDOFF | RWSEM_FLAG_READFAIL))
		return false;
	if (!(count & RWSEM_READER_MASK))
		return false;
	if (!(count & RWSEM_FLAG_WAITERS))
		return false;
	return true;
}

/*
 * Linux 6.6 rwsem_down_write_slowpath() initializes waiter.timeout to
 * (jiffies + RWSEM_WAIT_TIMEOUT). Recover enqueue time and compare with
 * wrap-safe time_before() so wait < 4ms never underflows unsigned long.
 */
static inline bool rwsem_priority_wait_within_cap(unsigned long now,
						  unsigned long waiter_timeout,
						  unsigned long threshold)
{
	if (!threshold)
		return false;
	return time_before(now, waiter_timeout - RWSEM_WAIT_TIMEOUT + threshold);
}

static bool rwsem_priority_check_allowed(struct rw_semaphore *sem,
					 enum rwsem_process_type reader_type)
{
	struct rwsem_waiter *first_waiter;
	struct task_struct *writer;
	enum rwsem_process_type writer_type;
	unsigned long threshold, flags;
	bool allowed = false;

	raw_spin_lock_irqsave(&sem->wait_lock, flags);
	if (list_empty(&sem->wait_list))
		goto out_unlock;

	if (atomic_long_read(&sem->count) &
	    (RWSEM_WRITER_MASK | RWSEM_FLAG_HANDOFF | RWSEM_FLAG_READFAIL))
		goto out_unlock;

	first_waiter = list_first_entry(&sem->wait_list,
					struct rwsem_waiter, list);
	if (first_waiter->type != RWSEM_WAITING_FOR_WRITE)
		goto out_unlock;

	if (first_waiter->handoff_set)
		goto out_unlock;

	writer = first_waiter->task;
	if (!writer)
		goto out_unlock;

	writer_type = rwsem_get_process_type(writer);
	if (reader_type <= writer_type)
		goto out_unlock;

	threshold = rwsem_get_wait_threshold(writer_type);
	if (!rwsem_priority_wait_within_cap(jiffies, first_waiter->timeout,
					    threshold))
		goto out_unlock;

	allowed = true;

out_unlock:
	raw_spin_unlock_irqrestore(&sem->wait_lock, flags);
	return allowed;
}

static void lk_rwsem_read_trylock_failed(void *unused, struct rw_semaphore *sem,
					 long *cntp, int *ret)
{
	if (!ret || *ret)
		return;
	if (!sem || !in_task() || !locking_opt_ready())
		return;

	if (locking_opt_enable(LK_RWSEM_PRIORITY_ENABLE)) {
		long count = cntp ? *cntp : atomic_long_read(&sem->count);

		if (rwsem_priority_count_eligible(count)) {
			enum rwsem_process_type reader_type =
				rwsem_get_process_type(current);

			if (reader_type > RWSEM_PROCESS_NORMAL) {
				atomic64_inc(&rwsem_priority_attempt_count);
				if (rwsem_priority_check_allowed(sem, reader_type)) {
					if (cntp) {
						*ret = 1;
					} else {
						long tmp = count;
						long next = (long)((unsigned long)tmp +
								   RWSEM_READER_BIAS);

						if (next >= 0 &&
						    !(next & RWSEM_FLAG_READFAIL) &&
						    atomic_long_try_cmpxchg_acquire(
							&sem->count, &tmp, next))
							*ret = 1;
					}
				}
				if (*ret) {
					atomic64_inc(&rwsem_priority_bypass_count);
					return;
				}
				atomic64_inc(&rwsem_priority_blocked_count);
			}
		}
	}

	if (!locking_opt_enable(LK_MONITOR_ENABLE | LK_RWSEM_ENABLE) ||
	    unlikely(!rwsem_trylock_cpu))
		return;

	if (rt_task(current))
		this_cpu_inc(rwsem_trylock_cpu->rt_fail);
	else if (marble_sa_task_ux(current))
		this_cpu_inc(rwsem_trylock_cpu->ux_fail);
	else
		this_cpu_inc(rwsem_trylock_cpu->ot_fail);
}

static int rwsem_priority_stats_show(struct seq_file *m, void *v)
{
	u64 bypass_count = (u64)atomic64_read(&rwsem_priority_bypass_count);
	u64 blocked_count = (u64)atomic64_read(&rwsem_priority_blocked_count);
	u64 attempt_count = (u64)atomic64_read(&rwsem_priority_attempt_count);
	u64 bypass_rate = attempt_count ?
			  div64_u64(bypass_count * 100ULL, attempt_count) : 0;
	u64 blocked_rate = attempt_count ?
			   div64_u64(blocked_count * 100ULL, attempt_count) : 0;

	(void)v;

	seq_puts(m, "RWSEM Priority Reader Statistics\n");
	seq_puts(m, "================================\n");
	seq_printf(m, "Feature Status: %s\n\n",
		   locking_opt_enable(LK_RWSEM_PRIORITY_ENABLE) ?
		   "Enabled" : "Disabled");
	seq_printf(m, "Priority Reader Bypass Count:  %llu\n", bypass_count);
	seq_printf(m, "Priority Reader Blocked Count: %llu\n", blocked_count);
	seq_printf(m, "Total Priority Attempts:       %llu\n", attempt_count);
	seq_printf(m, "Bypass Success Rate:           %llu%%\n", bypass_rate);
	seq_printf(m, "Blocked Priority Rate:         %llu%%\n\n", blocked_rate);
	seq_puts(m, "Configuration:\n");
	seq_printf(m, "  - Normal process wait threshold: %u ms\n",
		   LK_RWSEM_PRIO_NORMAL_MS);
	seq_printf(m, "  - UX process wait threshold: %u ms\n",
		   LK_RWSEM_PRIO_UX_MS);
	seq_puts(m, "  - RT process wait threshold: 0 ms (no optimization)\n");
	return 0;
}

static int rwsem_priority_stats_open(struct inode *inode, struct file *file)
{
	if (!locking_opt_ready() || !lk_proc_allowed())
		return -EACCES;
	return single_open(file, rwsem_priority_stats_show, NULL);
}

static ssize_t rwsem_priority_stats_read(struct file *file, char __user *buf,
					 size_t count, loff_t *ppos)
{
	if (!lk_proc_allowed())
		return -EACCES;
	return seq_read(file, buf, count, ppos);
}

static const struct proc_ops rwsem_priority_stats_proc_ops = {
	.proc_open	= rwsem_priority_stats_open,
	.proc_read	= rwsem_priority_stats_read,
	.proc_lseek	= seq_lseek,
	.proc_release	= single_release,
};

int rwsem_priority_create_procs(void)
{
	rwsem_priority_stats_entry = lk_proc_create_file(
		"oplus_locking/rwsem_priority_stats", 0440,
		&rwsem_priority_stats_proc_ops, NULL);
	if (!rwsem_priority_stats_entry)
		return -ENOENT;
	return 0;
}

void rwsem_priority_remove_procs(void)
{
	proc_remove(rwsem_priority_stats_entry);
	rwsem_priority_stats_entry = NULL;
}

void rwsem_osq_get_stats(u64 *attempts, u64 *taken, u64 *timeouts,
			 u64 *deferred)
{
	u64 a = 0, t = 0, to = 0, d = 0;
	int cpu;

	if (likely(rwsem_osq_cpu)) {
		for_each_possible_cpu(cpu) {
			struct lk_rwsem_osq_state *s =
				per_cpu_ptr(rwsem_osq_cpu, cpu);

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

void rwsem_osq_get_cfg(unsigned int *non_ux_ns, unsigned int *ux_ns)
{
	*non_ux_ns = READ_ONCE(rwsem_opt_spin_time_threshold);
	*ux_ns = READ_ONCE(rwsem_ux_opt_spin_time_threshold);
}

int rwsem_osq_set_cfg(unsigned int non_ux_ns, unsigned int ux_ns)
{
	if (non_ux_ns < LK_OSQ_BUDGET_MIN_NS ||
	    non_ux_ns > LK_OSQ_BUDGET_MAX_NS ||
	    ux_ns < LK_OSQ_BUDGET_MIN_NS ||
	    ux_ns > LK_OSQ_BUDGET_MAX_NS)
		return -ERANGE;

	WRITE_ONCE(rwsem_opt_spin_time_threshold, non_ux_ns);
	WRITE_ONCE(rwsem_ux_opt_spin_time_threshold, ux_ns);
	return 0;
}

void rwsem_get_trylock_fail_stats(u64 *ux_fail, u64 *rt_fail, u64 *ot_fail)
{
	u64 u = 0, r = 0, o = 0;
	int cpu;

	if (likely(rwsem_trylock_cpu)) {
		for_each_possible_cpu(cpu) {
			struct lk_rwsem_trylock_cpu *s =
				per_cpu_ptr(rwsem_trylock_cpu, cpu);

			u += READ_ONCE(s->ux_fail);
			r += READ_ONCE(s->rt_fail);
			o += READ_ONCE(s->ot_fail);
		}
	}
	*ux_fail = u;
	*rt_fail = r;
	*ot_fail = o;
}

int register_rwsem_vendor_hooks(void)
{
	int ret;

	ret = register_trace_android_vh_rwsem_opt_spin_start(
		lk_rwsem_opt_spin_start, NULL);
	if (ret)
		return ret;

	ret = register_trace_android_vh_rwsem_opt_spin_finish(
		lk_rwsem_opt_spin_finish, NULL);
	if (ret)
		goto err_start;

	ret = register_trace_android_vh_rwsem_can_spin_on_owner(
		lk_rwsem_can_spin_on_owner, NULL);
	if (ret)
		goto err_finish;

	ret = register_trace_android_vh_rwsem_read_trylock_failed(
		lk_rwsem_read_trylock_failed, NULL);
	if (ret)
		goto err_can_spin;

	return 0;

err_can_spin:
	unregister_trace_android_vh_rwsem_can_spin_on_owner(
		lk_rwsem_can_spin_on_owner, NULL);
err_finish:
	unregister_trace_android_vh_rwsem_opt_spin_finish(
		lk_rwsem_opt_spin_finish, NULL);
err_start:
	unregister_trace_android_vh_rwsem_opt_spin_start(
		lk_rwsem_opt_spin_start, NULL);
	return ret;
}

void unregister_rwsem_vendor_hooks(void)
{
	unregister_trace_android_vh_rwsem_read_trylock_failed(
		lk_rwsem_read_trylock_failed, NULL);
	unregister_trace_android_vh_rwsem_can_spin_on_owner(
		lk_rwsem_can_spin_on_owner, NULL);
	unregister_trace_android_vh_rwsem_opt_spin_finish(
		lk_rwsem_opt_spin_finish, NULL);
	unregister_trace_android_vh_rwsem_opt_spin_start(
		lk_rwsem_opt_spin_start, NULL);
}
