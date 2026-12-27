// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2020 Oplus. All rights reserved.
 * Marble 6.6 port of trans_ctrl.c (obs_* and systemserver telemetry).
 *
 * State is kept exclusively in private bounded hash tables (never touches
 * binder_transaction::android_oem_data1 or binder_thread::looper).
 *
 * Implemented via exported multi-probe hooks in Marble 6.6:
 *   - android_vh_binder_preset: captures binder_procs/binder_procs_lock and
 *     identifies system_server ("binder" context, uid 1000), including late
 *     module load discovery via workqueue under binder_procs_lock.
 *   - android_vh_binder_proc_transaction_finish: records candidate 2nd binder
 *     thread PID (obs_bg_thread), caches sender background cgroup status, and
 *     counts system_server contention warnings (warning / warning_cg_bg) using
 *     immutable binder_transaction fields under already-held proc->inner_lock.
 *   - android_vh_binder_alloc_new_buf_locked: real system_server async (O(1))
 *     and rate-limited bounded sync buffer watermark counters.
 *   - android_vh_binder_transaction_received: fallback candidate bg_thread
 *     PID capture if not yet observed during proc_transaction_finish.
 *
 * Honest limitation: Marble 6.6 does not export
 * android_vh_binder_proc_transaction_entry, _has_work_ilocked,
 * _select_worklist_ilocked, _looper_state_registered, _read_done,
 * _thread_release, or _free_proc. Therefore restricted-transaction queue
 * diversion (ob_list) and dedicated BINDER_LOOPER_STATE_BACKGROUND thread
 * routing are NOT active; obs_enabled gates contention monitoring/telemetry
 * only, and obs_bg_thread reports the observed candidate thread PID.
 */

#define pr_fmt(fmt) "oplus_binder_strategy: " fmt

#include <linux/cgroup.h>
#include <linux/hashtable.h>
#include <linux/kernfs.h>
#include <linux/moduleparam.h>
#include <linux/mutex.h>
#include <linux/rbtree.h>
#include <linux/rcupdate.h>
#include <linux/sched/clock.h>
#include <linux/slab.h>
#include <linux/spinlock.h>
#include <linux/timekeeping.h>
#include <linux/workqueue.h>
#include <trace/hooks/binder.h>
#include <uapi/linux/android/binder.h>

#include <drivers/android/binder_internal.h>

#include "obs_internal.h"

#define OBS_BG_CACHE_BITS	7
#define OBS_BG_CACHE_MAX	256

#define OBS_PROC_TRACK_BITS	5
#define OBS_PROC_TRACK_MAX	64

#define OBS_BINDER_LOOPER_REG	0x01

struct obs_target_state {
	const struct binder_proc *proc;
	pid_t pid;
	pid_t bg_thread_pid;
	u64 start_time;
};

struct obs_bg_entry {
	struct hlist_node node;
	bool used;
	pid_t tid;
	bool is_bg;
	u64 ts_ns;
};

struct obs_proc_entry {
	struct hlist_node node;
	bool used;
	const struct binder_proc *proc;
	pid_t pid;
	pid_t bg_thread_pid;
	u64 start_time;
};

/* Default-safe: contention monitoring starts off; passive O(1) async check on. */
unsigned int obs_control_enable;
unsigned int obs_status_record = 1;
unsigned int obs_debug_enable;

static DEFINE_SPINLOCK(obs_state_lock);
static struct obs_target_state obs_target;
static struct hlist_head *obs_procs;
static struct mutex *obs_procs_lock;
static struct work_struct obs_init_work;

static DEFINE_SPINLOCK(obs_bg_lock);
static DEFINE_HASHTABLE(obs_bg_ht, OBS_BG_CACHE_BITS);
static struct obs_bg_entry *obs_bg_pool;
static unsigned int obs_bg_next;

static DEFINE_HASHTABLE(obs_proc_ht, OBS_PROC_TRACK_BITS);
static struct obs_proc_entry *obs_proc_pool;
static unsigned int obs_proc_next;

static atomic64_t obs_last_mem_scan_ns;
static atomic64_t stat_async_mem_over_high;
static atomic64_t stat_async_mem_over_low;
static atomic64_t stat_sync_mem_over_high;
static atomic64_t stat_sync_mem_over_low;
static atomic64_t stat_warning_cg_bg;
static atomic64_t stat_warning;

static bool obs_task_is_bg_cgroup(struct task_struct *task)
{
	struct cgroup_subsys_state *css;
	const char *name;
	bool is_bg = false;

	if (!task)
		return false;

	rcu_read_lock();
	css = task_css(task, cpu_cgrp_id);
	if (css && css->cgroup && css->cgroup->level == 1 && css->cgroup->kn) {
		name = READ_ONCE(css->cgroup->kn->name);
		if (name && !strcmp(name, "background"))
			is_bg = true;
	}
	rcu_read_unlock();
	return is_bg;
}

static void obs_bg_cache_put(pid_t tid, bool is_bg, u64 now)
{
	struct obs_bg_entry *e;
	unsigned long flags;

	if (!tid || !obs_bg_pool)
		return;

	spin_lock_irqsave(&obs_bg_lock, flags);
	hash_for_each_possible(obs_bg_ht, e, node, (u32)tid) {
		if (e->used && e->tid == tid) {
			e->is_bg = is_bg;
			e->ts_ns = now;
			spin_unlock_irqrestore(&obs_bg_lock, flags);
			return;
		}
	}
	e = &obs_bg_pool[obs_bg_next];
	obs_bg_next = (obs_bg_next + 1) % OBS_BG_CACHE_MAX;
	if (e->used)
		hash_del(&e->node);
	e->used = true;
	e->tid = tid;
	e->is_bg = is_bg;
	e->ts_ns = now;
	hash_add(obs_bg_ht, &e->node, (u32)tid);
	spin_unlock_irqrestore(&obs_bg_lock, flags);
}

static bool obs_bg_cache_get(pid_t tid, u64 now)
{
	struct obs_bg_entry *e;
	unsigned long flags;
	bool is_bg = false;

	if (!tid || !obs_bg_pool)
		return false;

	spin_lock_irqsave(&obs_bg_lock, flags);
	hash_for_each_possible(obs_bg_ht, e, node, (u32)tid) {
		if (e->used && e->tid == tid) {
			if (now - e->ts_ns <= OBS_BG_TTL_NS)
				is_bg = e->is_bg;
			break;
		}
	}
	spin_unlock_irqrestore(&obs_bg_lock, flags);
	return is_bg;
}

static bool obs_is_system_server_binder(const struct binder_proc *proc)
{
	if (!proc || !proc->context || !proc->context->name)
		return false;
	if (strcmp(proc->context->name, OBS_BINDER_CTX_NAME))
		return false;
	return obs_task_is_system_server(proc->tsk, proc->cred);
}

static void obs_proc_track_update_locked(const struct binder_proc *proc,
					 pid_t pid, pid_t bg_tid)
{
	u64 start_time = (proc && proc->tsk) ? proc->tsk->start_time : 0;
	struct obs_proc_entry *e;

	if (!obs_proc_pool)
		return;
	hash_for_each_possible(obs_proc_ht, e, node, (u32)pid) {
		if (e->used && e->pid == pid && e->start_time == start_time) {
			e->proc = proc;
			if (bg_tid)
				e->bg_thread_pid = bg_tid;
			return;
		}
	}
	e = &obs_proc_pool[obs_proc_next];
	obs_proc_next = (obs_proc_next + 1) % OBS_PROC_TRACK_MAX;
	if (e->used)
		hash_del(&e->node);
	e->used = true;
	e->proc = proc;
	e->pid = pid;
	e->start_time = start_time;
	e->bg_thread_pid = bg_tid;
	hash_add(obs_proc_ht, &e->node, (u32)pid);
}

static inline u64 obs_proc_start_time(const struct binder_proc *proc)
{
	return (proc && proc->tsk) ? proc->tsk->start_time : 0;
}

static void obs_record_target(const struct binder_proc *proc)
{
	u64 start_time = obs_proc_start_time(proc);
	unsigned long flags;
	bool updated = false;

	if (!obs_is_system_server_binder(proc))
		return;

	spin_lock_irqsave(&obs_state_lock, flags);
	if (obs_target.proc != proc || obs_target.pid != proc->pid ||
	    obs_target.start_time != start_time) {
		WRITE_ONCE(obs_target.proc, proc);
		WRITE_ONCE(obs_target.pid, proc->pid);
		obs_target.start_time = start_time;
		WRITE_ONCE(obs_target.bg_thread_pid, 0);
		obs_proc_track_update_locked(proc, proc->pid, 0);
		updated = true;
	}
	spin_unlock_irqrestore(&obs_state_lock, flags);

	if (updated && READ_ONCE(obs_debug_enable))
		pr_info_ratelimited("system_server binder target pid=%d\n", proc->pid);
}

static bool obs_proc_matches_target(const struct binder_proc *proc)
{
	u64 start_time;
	unsigned long flags;
	bool match;

	if (!proc || READ_ONCE(obs_target.proc) != proc)
		return false;

	start_time = obs_proc_start_time(proc);
	spin_lock_irqsave(&obs_state_lock, flags);
	match = obs_target.proc == proc && obs_target.pid == proc->pid &&
		obs_target.start_time == start_time;
	spin_unlock_irqrestore(&obs_state_lock, flags);

	return match && obs_is_system_server_binder(proc);
}

static void obs_maybe_record_bg_thread(const struct binder_proc *proc,
				       const struct task_struct *task)
{
	u64 start_time = obs_proc_start_time(proc);
	unsigned long flags;
	pid_t recorded = 0;

	if (!task || READ_ONCE(obs_target.bg_thread_pid) ||
	    READ_ONCE(proc->requested_threads_started) != OBS_BG_THREAD_ORDER)
		return;

	spin_lock_irqsave(&obs_state_lock, flags);
	if (obs_target.proc == proc && obs_target.pid == proc->pid &&
	    obs_target.start_time == start_time &&
	    !obs_target.bg_thread_pid) {
		WRITE_ONCE(obs_target.bg_thread_pid, task->pid);
		obs_proc_track_update_locked(proc, proc->pid, task->pid);
		recorded = task->pid;
	}
	spin_unlock_irqrestore(&obs_state_lock, flags);

	if (recorded && READ_ONCE(obs_debug_enable))
		pr_info_ratelimited("candidate bg_thread pid=%d\n", recorded);
}

static void obs_init_target_workfn(struct work_struct *work)
{
	struct hlist_head *head;
	struct mutex *lock;
	struct binder_proc *proc;

	lock = smp_load_acquire(&obs_procs_lock);
	head = READ_ONCE(obs_procs);
	if (!lock || !head)
		return;

	mutex_lock(lock);
	hlist_for_each_entry(proc, head, proc_node) {
		if (obs_is_system_server_binder(proc)) {
			obs_record_target(proc);
			break;
		}
	}
	mutex_unlock(lock);
}

static inline bool obs_txn_is_restrict_snap(const struct binder_transaction *t,
					    u64 now)
{
	u32 app_uid = __kuid_val(t->sender_euid) % OBS_PER_USER_RANGE;

	if (app_uid < OBS_APP_UID_BASE)
		return false;
	if (t->from_pid == t->from_tid)
		return false;
	return obs_bg_cache_get(t->from_tid, now);
}

static size_t obs_safe_buffer_size(const struct binder_alloc *alloc,
				   const struct binder_buffer *buffer)
{
	unsigned long end;

	if (list_is_last(&buffer->entry, &alloc->buffers)) {
		end = alloc->buffer + alloc->buffer_size;
	} else {
		const struct binder_buffer *next =
			list_entry(buffer->entry.next, struct binder_buffer, entry);
		end = next->user_data;
	}
	if (end < buffer->user_data)
		return 0;
	return end - buffer->user_data;
}

/* ---- Vendor hook handlers ---- */

static void obs_vh_binder_preset(void *unused, struct hlist_head *hhead,
				 struct mutex *lock, struct binder_proc *proc)
{
	unsigned long flags;
	bool need_scan;

	WRITE_ONCE(obs_procs, hhead);
	smp_store_release(&obs_procs_lock, lock);

	if (proc && obs_is_system_server_binder(proc)) {
		obs_record_target(proc);
		return;
	}

	spin_lock_irqsave(&obs_state_lock, flags);
	need_scan = (obs_target.pid == 0);
	spin_unlock_irqrestore(&obs_state_lock, flags);
	if (need_scan)
		schedule_work(&obs_init_work);
}

static void obs_vh_trans_proc_txn_finish(void *unused, struct binder_proc *proc,
					 struct binder_transaction *t,
					 struct task_struct *binder_th_task,
					 bool pending_async, bool sync)
{
	struct rb_node *n;
	int doing_bg = 0;
	int doing_fg = 0;
	int scanned = 0;
	u64 now;

	if (!proc || !t || READ_ONCE(obs_target.proc) != proc)
		return;
	if ((!READ_ONCE(obs_control_enable) || !READ_ONCE(obs_status_record)) &&
	    (!binder_th_task || READ_ONCE(obs_target.bg_thread_pid)))
		return;
	if (!obs_proc_matches_target(proc))
		return;

	if (binder_th_task)
		obs_maybe_record_bg_thread(proc, binder_th_task);

	if (!READ_ONCE(obs_control_enable) || !READ_ONCE(obs_status_record))
		return;

	now = sched_clock();
	obs_bg_cache_put(t->from_tid, obs_task_is_bg_cgroup(current), now);

	if (pending_async || binder_th_task)
		return;

	/*
	 * proc->inner_lock is held here by binder_proc_transaction(). Read only
	 * immutable transaction snapshot fields (never acquire tmp->lock).
	 */
	for (n = rb_first(&proc->threads); n && scanned < OBS_MAX_THR_SCAN_NODES;
	     n = rb_next(n), scanned++) {
		struct binder_thread *thr = rb_entry(n, struct binder_thread, rb_node);
		struct binder_transaction *tmp;

		if (!(thr->looper & OBS_BINDER_LOOPER_REG))
			continue;
		tmp = thr->transaction_stack;
		if (!tmp || (tmp->flags & TF_ONE_WAY))
			continue;
		if (obs_txn_is_restrict_snap(tmp, now))
			doing_bg++;
		else
			doing_fg++;
	}

	atomic64_inc(&stat_warning);
	if (doing_bg > doing_fg) {
		atomic64_inc(&stat_warning_cg_bg);
		if (READ_ONCE(obs_debug_enable))
			pr_info_ratelimited("system_server bg contention bg=%d fg=%d\n",
					    doing_bg, doing_fg);
	}
}

static void obs_vh_trans_txn_received(void *unused, struct binder_transaction *t,
				      struct binder_proc *proc,
				      struct binder_thread *thread, uint32_t cmd)
{
	if (!proc || !thread || !thread->task)
		return;
	if (READ_ONCE(obs_target.proc) != proc || READ_ONCE(obs_target.bg_thread_pid))
		return;
	if (!obs_proc_matches_target(proc))
		return;
	obs_maybe_record_bg_thread(proc, thread->task);
}

static void obs_vh_binder_alloc_new_buf(void *unused, size_t size,
					size_t *free_async_space, int is_async,
					bool *should_fail)
{
	struct binder_alloc *alloc;
	struct binder_proc *proc;
	size_t buf_size;
	u64 now, last;
	struct rb_node *n;
	size_t sync_used = 0;
	int scanned = 0;

	if (!READ_ONCE(obs_status_record) || !free_async_space)
		return;

	alloc = container_of(free_async_space, struct binder_alloc, free_async_space);
	if (alloc->pid != READ_ONCE(obs_target.pid))
		return;
	/* Skip obs_state_lock under alloc->lock when sync monitoring is off. */
	if (!is_async && !READ_ONCE(obs_control_enable))
		return;
	proc = container_of(alloc, struct binder_proc, alloc);
	if (!obs_proc_matches_target(proc))
		return;

	buf_size = READ_ONCE(alloc->buffer_size);
	if (!buf_size)
		return;

	if (is_async) {
		size_t avail = READ_ONCE(*free_async_space);

		if (avail < buf_size / 10) {
			atomic64_inc(&stat_async_mem_over_low);
			if (avail < buf_size / 20)
				atomic64_inc(&stat_async_mem_over_high);
		}
		return;
	}

	now = ktime_get_mono_fast_ns();
	last = (u64)atomic64_read(&obs_last_mem_scan_ns);
	if (now - last < OBS_CHECK_CYCLE_NS)
		return;
	if (atomic64_cmpxchg(&obs_last_mem_scan_ns, (s64)last, (s64)now) != (s64)last)
		return;

	/* alloc->lock is held by binder_alloc_new_buf(). Bound tree walk. */
	for (n = rb_first(&alloc->allocated_buffers);
	     n && scanned < OBS_MAX_MEM_SCAN_NODES;
	     n = rb_next(n), scanned++) {
		struct binder_buffer *buf = rb_entry(n, struct binder_buffer, rb_node);

		if (!buf->async_transaction)
			sync_used += obs_safe_buffer_size(alloc, buf) + sizeof(*buf);
	}

	if (sync_used > (buf_size / 10) * 7) {
		atomic64_inc(&stat_sync_mem_over_low);
		if (sync_used > (buf_size / 10) * 9)
			atomic64_inc(&stat_sync_mem_over_high);
	}
}

/* ---- Init / exit ---- */

int oplus_trans_ctrl_init(void)
{
	int ret;

	INIT_WORK(&obs_init_work, obs_init_target_workfn);
	hash_init(obs_bg_ht);
	hash_init(obs_proc_ht);
	obs_bg_next = 0;
	obs_proc_next = 0;
	memset(&obs_target, 0, sizeof(obs_target));
	obs_procs = NULL;
	obs_procs_lock = NULL;

	obs_bg_pool = kcalloc(OBS_BG_CACHE_MAX, sizeof(*obs_bg_pool), GFP_KERNEL);
	obs_proc_pool = kcalloc(OBS_PROC_TRACK_MAX, sizeof(*obs_proc_pool), GFP_KERNEL);
	if (!obs_bg_pool || !obs_proc_pool) {
		ret = -ENOMEM;
		goto err_free;
	}

	ret = register_trace_android_vh_binder_preset(obs_vh_binder_preset, NULL);
	if (ret)
		goto err_free;
	ret = register_trace_android_vh_binder_proc_transaction_finish(
		obs_vh_trans_proc_txn_finish, NULL);
	if (ret)
		goto err_preset;
	ret = register_trace_android_vh_binder_transaction_received(
		obs_vh_trans_txn_received, NULL);
	if (ret)
		goto err_fin;
	ret = register_trace_android_vh_binder_alloc_new_buf_locked(
		obs_vh_binder_alloc_new_buf, NULL);
	if (ret)
		goto err_recv;
	return 0;

err_recv:
	unregister_trace_android_vh_binder_transaction_received(
		obs_vh_trans_txn_received, NULL);
err_fin:
	unregister_trace_android_vh_binder_proc_transaction_finish(
		obs_vh_trans_proc_txn_finish, NULL);
err_preset:
	unregister_trace_android_vh_binder_preset(obs_vh_binder_preset, NULL);
	tracepoint_synchronize_unregister();
err_free:
	oplus_trans_ctrl_cleanup();
	return ret;
}

void oplus_trans_ctrl_unregister_hooks(void)
{
	unregister_trace_android_vh_binder_alloc_new_buf_locked(
		obs_vh_binder_alloc_new_buf, NULL);
	unregister_trace_android_vh_binder_transaction_received(
		obs_vh_trans_txn_received, NULL);
	unregister_trace_android_vh_binder_proc_transaction_finish(
		obs_vh_trans_proc_txn_finish, NULL);
	unregister_trace_android_vh_binder_preset(obs_vh_binder_preset, NULL);
}

void oplus_trans_ctrl_cleanup(void)
{
	unsigned long flags;

	cancel_work_sync(&obs_init_work);
	spin_lock_irqsave(&obs_state_lock, flags);
	WRITE_ONCE(obs_target.proc, NULL);
	WRITE_ONCE(obs_target.pid, 0);
	obs_target.start_time = 0;
	WRITE_ONCE(obs_target.bg_thread_pid, 0);
	spin_unlock_irqrestore(&obs_state_lock, flags);
	kfree(obs_proc_pool);
	obs_proc_pool = NULL;
	kfree(obs_bg_pool);
	obs_bg_pool = NULL;
}

void obs_trans_get_stats(struct obs_trans_stats *out)
{
	unsigned long flags;

	out->async_mem_over_high = atomic64_read(&stat_async_mem_over_high);
	out->async_mem_over_low = atomic64_read(&stat_async_mem_over_low);
	out->sync_mem_over_high = atomic64_read(&stat_sync_mem_over_high);
	out->sync_mem_over_low = atomic64_read(&stat_sync_mem_over_low);
	out->warning_cg_bg = atomic64_read(&stat_warning_cg_bg);
	out->warning = atomic64_read(&stat_warning);

	spin_lock_irqsave(&obs_state_lock, flags);
	out->target_pid = obs_target.pid;
	out->bg_thread_pid = obs_target.bg_thread_pid;
	spin_unlock_irqrestore(&obs_state_lock, flags);
}

module_param_named(trans_ctrl_enable, obs_control_enable, uint, 0660);
module_param_named(record_enable, obs_status_record, uint, 0660);
