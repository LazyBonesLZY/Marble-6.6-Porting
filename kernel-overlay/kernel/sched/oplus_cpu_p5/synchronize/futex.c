// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2022 Oplus. All rights reserved.
 * Marble 6.6 port: read-only futex contention & protocol telemetry.
 *
 * Coexistence notes:
 *  - oplus_bsp_sched_assist (sa_locking.c) owns futex UX inheritance and
 *    android_vh_alter_futex_plist_add waiter reordering.
 *  - sched-walt (marble_task_info.c) owns the THREAD_INFO userspace response.
 *  - All probes here are strictly read-only: never mutate *flags, userspace
 *    buffers, plist_node::prio, *already_on_hb, or UX inherit counters, and
 *    always use copy_from_user_nofault() without touching preempt state.
 *  - Note: android_vh_futex_{wait_start,wait_end,sleep_start,wake_this,
 *    wake_traverse_plist} are not exported in the current P4 Module.symvers,
 *    so per-sleep futex duration histograms stay 0 until exported.
 */

#include <linux/futex.h>
#include <linux/kernel.h>
#include <linux/marble_sa.h>
#include <linux/percpu.h>
#include <linux/sched/rt.h>
#include <linux/seq_file.h>
#include <linux/uaccess.h>
#include <trace/hooks/futex.h>

#include "locking_main.h"

struct lk_futex_cpu_stats {
	u64 wait_calls;
	u64 wake_calls;
	u64 magic_queries;
	u64 owner_hints;
	u64 ti_queries;
	u64 type_art;
	u64 type_juc;
	u64 type_gc_cond;
	u64 plist_ux_enq;
	u64 plist_rt_enq;
	u64 plist_ot_enq;
	u64 wake_finish_calls;
	u64 wake_nr_total;
	u64 wake_target_total;
	u64 wake_ux_calls;
};

static struct lk_futex_cpu_stats __percpu *futex_cpu_stats;

int futex_stats_alloc(void)
{
	futex_cpu_stats = alloc_percpu(struct lk_futex_cpu_stats);
	return futex_cpu_stats ? 0 : -ENOMEM;
}

void futex_stats_free(void)
{
	free_percpu(futex_cpu_stats);
	futex_cpu_stats = NULL;
}

static void lk_do_futex(void *unused, int cmd, unsigned int *flags,
			u32 __user *uaddr2)
{
	struct lk_futex_uinfo info;
	int op = cmd & FUTEX_CMD_MASK;

	(void)flags;

	if (!locking_opt_ready() ||
	    !locking_opt_enable(LK_FUTEX_ENABLE | LK_MONITOR_ENABLE) ||
	    unlikely(!futex_cpu_stats))
		return;

	if (op == FUTEX_WAKE || op == FUTEX_WAKE_BITSET) {
		this_cpu_inc(futex_cpu_stats->wake_calls);
		return;
	}
	if (op != FUTEX_WAIT && op != FUTEX_WAIT_BITSET)
		return;

	this_cpu_inc(futex_cpu_stats->wait_calls);
	if (!uaddr2)
		return;

	if (copy_from_user_nofault(&info, uaddr2, sizeof(info)))
		return;
	if ((info.cmd & MAGIC_MASK) != MAGIC_NUM)
		return;

	this_cpu_inc(futex_cpu_stats->magic_queries);
	if (info.cmd & OWNER_BIT)
		this_cpu_inc(futex_cpu_stats->owner_hints);
	if (info.cmd & THREAD_INFO_BIT)
		this_cpu_inc(futex_cpu_stats->ti_queries);
	if (info.cmd & TYPE_BIT) {
		if (info.type & LOCK_ART)
			this_cpu_inc(futex_cpu_stats->type_art);
		if (info.type & LOCK_JUC)
			this_cpu_inc(futex_cpu_stats->type_juc);
		if (info.type & LOCK_GC_COND)
			this_cpu_inc(futex_cpu_stats->type_gc_cond);
	}
}

static void lk_alter_futex_plist_add(void *unused, struct plist_node *node,
				     struct plist_head *head,
				     bool *already_on_hb)
{
	/* Strictly read-only: never reorder or alter sa_locking's insertion. */
	(void)node;
	(void)head;
	(void)already_on_hb;

	if (!locking_opt_ready() ||
	    !locking_opt_enable(LK_FUTEX_ENABLE | LK_MONITOR_ENABLE) ||
	    unlikely(!futex_cpu_stats))
		return;

	if (rt_task(current))
		this_cpu_inc(futex_cpu_stats->plist_rt_enq);
	else if (marble_sa_task_ux(current))
		this_cpu_inc(futex_cpu_stats->plist_ux_enq);
	else
		this_cpu_inc(futex_cpu_stats->plist_ot_enq);
}

static void lk_futex_wake_up_q_finish(void *unused, int nr_wake, int target_nr)
{
	if (!locking_opt_ready() ||
	    !locking_opt_enable(LK_FUTEX_ENABLE | LK_MONITOR_ENABLE) ||
	    unlikely(!futex_cpu_stats))
		return;

	this_cpu_inc(futex_cpu_stats->wake_finish_calls);
	if (nr_wake > 0)
		this_cpu_add(futex_cpu_stats->wake_nr_total, (u64)nr_wake);
	if (target_nr > 0)
		this_cpu_add(futex_cpu_stats->wake_target_total, (u64)target_nr);
	if (marble_sa_task_ux(current))
		this_cpu_inc(futex_cpu_stats->wake_ux_calls);
}

void futex_stats_show_seq(struct seq_file *m)
{
	struct lk_futex_cpu_stats sum = {};
	int cpu;

	if (likely(futex_cpu_stats)) {
		for_each_possible_cpu(cpu) {
			struct lk_futex_cpu_stats *s =
				per_cpu_ptr(futex_cpu_stats, cpu);

			sum.wait_calls += READ_ONCE(s->wait_calls);
			sum.wake_calls += READ_ONCE(s->wake_calls);
			sum.magic_queries += READ_ONCE(s->magic_queries);
			sum.owner_hints += READ_ONCE(s->owner_hints);
			sum.ti_queries += READ_ONCE(s->ti_queries);
			sum.type_art += READ_ONCE(s->type_art);
			sum.type_juc += READ_ONCE(s->type_juc);
			sum.type_gc_cond += READ_ONCE(s->type_gc_cond);
			sum.plist_ux_enq += READ_ONCE(s->plist_ux_enq);
			sum.plist_rt_enq += READ_ONCE(s->plist_rt_enq);
			sum.plist_ot_enq += READ_ONCE(s->plist_ot_enq);
			sum.wake_finish_calls += READ_ONCE(s->wake_finish_calls);
			sum.wake_nr_total += READ_ONCE(s->wake_nr_total);
			sum.wake_target_total += READ_ONCE(s->wake_target_total);
			sum.wake_ux_calls += READ_ONCE(s->wake_ux_calls);
		}
	}

	seq_printf(m, "wait_calls %llu\n", sum.wait_calls);
	seq_printf(m, "wake_calls %llu\n", sum.wake_calls);
	seq_printf(m, "magic_queries %llu\n", sum.magic_queries);
	seq_printf(m, "owner_hints %llu\n", sum.owner_hints);
	seq_printf(m, "thread_info_queries %llu\n", sum.ti_queries);
	seq_printf(m, "type_art %llu\n", sum.type_art);
	seq_printf(m, "type_juc %llu\n", sum.type_juc);
	seq_printf(m, "type_gc_cond %llu\n", sum.type_gc_cond);
	seq_printf(m, "plist_ux_enq %llu\n", sum.plist_ux_enq);
	seq_printf(m, "plist_rt_enq %llu\n", sum.plist_rt_enq);
	seq_printf(m, "plist_other_enq %llu\n", sum.plist_ot_enq);
	seq_printf(m, "wake_finish_calls %llu\n", sum.wake_finish_calls);
	seq_printf(m, "wake_nr_total %llu\n", sum.wake_nr_total);
	seq_printf(m, "wake_target_total %llu\n", sum.wake_target_total);
	seq_printf(m, "wake_ux_calls %llu\n", sum.wake_ux_calls);
	seq_puts(m, "sleep_latency_available 0\n");
}

int register_futex_vendor_hooks(void)
{
	int ret;

	ret = register_trace_android_vh_do_futex(lk_do_futex, NULL);
	if (ret)
		return ret;

	ret = register_trace_android_vh_alter_futex_plist_add(
		lk_alter_futex_plist_add, NULL);
	if (ret)
		goto err_do;

	ret = register_trace_android_vh_futex_wake_up_q_finish(
		lk_futex_wake_up_q_finish, NULL);
	if (ret)
		goto err_plist;

	return 0;

err_plist:
	unregister_trace_android_vh_alter_futex_plist_add(
		lk_alter_futex_plist_add, NULL);
err_do:
	unregister_trace_android_vh_do_futex(lk_do_futex, NULL);
	return ret;
}

void unregister_futex_vendor_hooks(void)
{
	unregister_trace_android_vh_futex_wake_up_q_finish(
		lk_futex_wake_up_q_finish, NULL);
	unregister_trace_android_vh_alter_futex_plist_add(
		lk_alter_futex_plist_add, NULL);
	unregister_trace_android_vh_do_futex(lk_do_futex, NULL);
}
