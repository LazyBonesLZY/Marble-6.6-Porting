// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2020 Oplus. All rights reserved.
 * Marble 6.6 port of binder_sched.c complementary strategies.
 *
 * Uses only exported multi-probe DECLARE_HOOK tracepoints (zero rvh hooks).
 * Never touches binder_transaction::android_oem_data1 (owned by binder.c bit 0
 * and sa_binder_async.c bits 1..15) or task_struct::android_oem_data1 (owned
 * by marble_p1_task_ext). Uses free binder_proc::android_oem_data1 and
 * binder_work::android_oem_data1 exclusively for fg_todo, with all other state
 * in private bounded hash tables.
 *
 * Features backed by real 6.6 multi-probe hooks:
 *   - ux_flag / all_tasks_ux_sts: private per-task async UX enable table
 *     keyed by (pid, start_time), mirrored into walt_task_struct::sa_inherit_ux
 *     bits 56..57 (modes 0..3 incl. MULTI_LEVEL) so sa_binder_async.c tags,
 *     head-inserts (mode 2), and relays (mode 3) async UX transactions.
 *   - fg_list_enable / fg_list_async_first: foreground sync UX priority queue
 *     (fg_todo) using all 8 native 6.6 binder hooks, non-blocking allocation
 *     in android_vh_binder_preset, tracked hash table with safe splice-back and
 *     wakeup on disable/rmmod, and non-sleeping RCU bridge to oplus_hans.ko.
 *   - set_last_async_ux: tracks last binder thread per binder_node across
 *     proc_transaction_finish, set_priority, transaction_received, and
 *     buffer_release; boosts that thread when a pending async UX txn arrives.
 *   - set_async_ux_after_pending: records pending/no-thread async UX txns in
 *     a private table and grants a tracked inherit boost on set_priority.
 *   - sync_insert_queue: on system_server proc->todo, inserts sync UX/RT
 *     transactions ahead of the first non-UX/non-RT sync item via
 *     android_vh_binder_special_task (sync == true, which sa_binder_async.c
 *     ignores). Uses expiring 2-slot limiter and immutable pt->priority plus
 *     a private UX sync txn table (never acquires pt->lock).
 *   - get_random_binder_task: when no binder thread is available, boosts up
 *     to desired running non-UX/non-RT binder threads (with bounded poll_idle
 *     fallback for BINDER_LOOPER_STATE_POLL threads) via tracked inherit.
 *   - sched_debug: bitmask gating rate-limited debug logs.
 *
 * Honest config/telemetry-only toggle:
 *   - unset_ux_match_t: donor servicemanager unset matching runs in
 *     binder_restore_priority, already owned by sa_binder_async.c.
 */

#define pr_fmt(fmt) "oplus_binder_strategy: " fmt

#include <linux/hashtable.h>
#include <linux/moduleparam.h>
#include <linux/mutex.h>
#include <linux/pid.h>
#include <linux/rbtree.h>
#include <linux/rcupdate.h>
#include <linux/sched/clock.h>
#include <linux/sched/signal.h>
#include <linux/seq_file.h>
#include <linux/slab.h>
#include <linux/spinlock.h>
#include <linux/threads.h>
#include <linux/timekeeping.h>
#include <linux/wait.h>
#include <linux/workqueue.h>
#include <trace/hooks/binder.h>
#include <uapi/linux/android/binder.h>

#include <drivers/android/binder_internal.h>

#include "obs_internal.h"

#define OBS_UX_BITS		7
#define OBS_UX_MAX		256

#define OBS_NODE_BITS		8
#define OBS_NODE_MAX		512

#define OBS_THRNODE_BITS	7
#define OBS_THRNODE_MAX		256

#define OBS_TXN_BITS		7
#define OBS_TXN_MAX		256

#define OBS_SYNC_BITS		6
#define OBS_SYNC_MAX		128

#define OBS_INH_BITS		6
#define OBS_INH_MAX		128
#define OBS_INH_TTL_NS		(2ULL * NSEC_PER_SEC)
#define OBS_INH_REAP_JIFFIES	msecs_to_jiffies(2000)

#define OBS_OBP_BITS		6

#define OBS_INSERT_SLOTS	2

#define OBS_TXN_PENDING_ASYNC	BIT(0)
#define OBS_TXN_NO_THREAD	BIT(1)

/* Default-safe toggles: individual strategies start disabled. */
unsigned int obs_sched_enable = 1;
unsigned int obs_set_last_async_ux;
unsigned int obs_set_async_ux_after_pending;
unsigned int obs_unset_ux_match_t;
unsigned int obs_sync_insert_queue;
unsigned int obs_fg_list_enable;
unsigned int obs_fg_list_async_first;
unsigned int obs_get_random_binder_task;
u64 obs_sched_debug;

static int obs_desired_select_num = 1;
static int obs_select_more_tasks = 1;

struct obs_ux_entry {
	struct hlist_node node;
	bool used;
	pid_t pid;
	pid_t tgid;
	u64 start_time;
	int enable;
	char comm[TASK_COMM_LEN];
};

struct obs_node_entry {
	struct hlist_node node;
	bool used;
	const struct binder_node *bnode;
	const struct binder_proc *proc;
	pid_t tid;
	u64 start_time;
};

struct obs_thrnode_entry {
	struct hlist_node node;
	bool used;
	pid_t tid;
	const struct binder_node *bnode;
};

struct obs_txn_entry {
	struct hlist_node node;
	bool used;
	const struct binder_transaction *txn;
	int debug_id;
	u8 prio;
	u8 depth;
	u8 flags;
};

struct obs_sync_entry {
	struct hlist_node node;
	bool used;
	const struct binder_transaction *txn;
	int debug_id;
};

struct obs_inh_entry {
	struct hlist_node node;
	bool used;
	pid_t tid;
	u64 start_time;
	u64 grant_ns;
	struct pid *pid_ref;
};

struct obs_insert_slot {
	int debug_id;
	u64 ts_ns;
};

struct obs_binder_proc {
	struct list_head fg_todo;
	struct hlist_node hnode;
	struct binder_proc *proc;
	int continuous_fg;
	bool fg_inited;
};

static DEFINE_SPINLOCK(obs_ux_lock);
static DEFINE_HASHTABLE(obs_ux_ht, OBS_UX_BITS);
static struct obs_ux_entry *obs_ux_pool;
static unsigned int obs_ux_next;
static atomic_t obs_ux_active = ATOMIC_INIT(0);

static DEFINE_SPINLOCK(obs_node_lock);
static DEFINE_HASHTABLE(obs_node_ht, OBS_NODE_BITS);
static DEFINE_HASHTABLE(obs_thrnode_ht, OBS_THRNODE_BITS);
static struct obs_node_entry *obs_node_pool;
static struct obs_thrnode_entry *obs_thrnode_pool;
static unsigned int obs_node_next;
static unsigned int obs_thrnode_next;
static atomic_t obs_thrnode_active = ATOMIC_INIT(0);

static DEFINE_SPINLOCK(obs_txn_lock);
static DEFINE_HASHTABLE(obs_txn_ht, OBS_TXN_BITS);
static struct obs_txn_entry *obs_txn_pool;
static unsigned int obs_txn_next;
static atomic_t obs_txn_active = ATOMIC_INIT(0);

static DEFINE_SPINLOCK(obs_sync_lock);
static DEFINE_HASHTABLE(obs_sync_ht, OBS_SYNC_BITS);
static struct obs_sync_entry *obs_sync_pool;
static unsigned int obs_sync_next;
static struct obs_insert_slot obs_insert_limit[OBS_INSERT_SLOTS];
static atomic_t obs_sync_active = ATOMIC_INIT(0);

static DEFINE_SPINLOCK(obs_inh_lock);
static DEFINE_HASHTABLE(obs_inh_ht, OBS_INH_BITS);
static struct obs_inh_entry *obs_inh_pool;
static unsigned int obs_inh_count;
static atomic_t obs_inh_active = ATOMIC_INIT(0);
static bool obs_inh_shutting_down;
static void obs_inh_reap_fn(struct work_struct *work);
static DECLARE_DEFERRABLE_WORK(obs_inh_reap_work, obs_inh_reap_fn);

static DEFINE_SPINLOCK(obs_obp_lock);
static atomic_t obs_obp_count = ATOMIC_INIT(0);
static DECLARE_WAIT_QUEUE_HEAD(obs_obp_drained);
static DEFINE_HASHTABLE(obs_obp_ht, OBS_OBP_BITS);
static struct hlist_head *obs_binder_procs;
static struct mutex *obs_binder_procs_lock;
static atomic64_t obs_work_seq = ATOMIC64_INIT(0);
static bool obs_fg_ops_registered;

static atomic64_t stat_last_async_ux_hit;
static atomic64_t stat_async_after_pending_hit;
static atomic64_t stat_sync_insert_hit;
static atomic64_t stat_random_task_boost;
static atomic64_t stat_poll_idle_fallback;
static atomic64_t stat_fg_list_enqueued;
static atomic64_t stat_fg_list_selected;
static atomic64_t stat_inh_granted;
static atomic64_t stat_inh_released;
static atomic64_t stat_inh_table_full;

static inline bool obs_hooks_active(void)
{
	return READ_ONCE(obs_sched_enable) != 0;
}

static inline void obs_sched_trace(u64 mask, const char *tag, int a, int b)
{
	if (READ_ONCE(obs_sched_debug) & mask)
		pr_info_ratelimited("obs %s a=%d b=%d\n", tag, a, b);
}

static inline bool obs_proc_is_system_server(const struct binder_proc *proc)
{
	return proc && obs_task_is_system_server(proc->tsk, proc->cred);
}

static inline bool obs_sender_async_ux(struct task_struct *sender,
				       u8 *out_prio, u8 *out_depth)
{
	int prio;
	int flag;
	u8 depth;

	if (!sender)
		return false;

	prio = marble_sa_ux_prio(sender);
	if (prio >= 0) {
		depth = marble_sa_inherit_depth(sender);
		if (depth >= MSA_INH_DEPTH_MAX)
			return false;
		if (out_prio)
			*out_prio = (u8)min_t(unsigned int, prio, MSA_PRIO_MAX);
		if (out_depth)
			*out_depth = depth;
		return true;
	}

	flag = obs_ux_flag_get_task(sender);
	if (flag > OBS_ASYNC_UX_DISABLE) {
		if (out_prio)
			*out_prio = 2; /* Match donor SA_TYPE_HEAVY default. */
		if (out_depth)
			*out_depth = 0;
		return true;
	}

	return false;
}

/* ---- Per-task ux_flag table ---- */

static struct obs_ux_entry *obs_ux_find_locked(pid_t pid, u64 start_time)
{
	struct obs_ux_entry *e;

	hash_for_each_possible(obs_ux_ht, e, node, (u32)pid) {
		if (e->used && e->pid == pid) {
			if (start_time && e->start_time != start_time)
				continue;
			return e;
		}
	}
	return NULL;
}

static void obs_ux_remove_slot_locked(struct obs_ux_entry *e)
{
	if (!e->used)
		return;
	hash_del(&e->node);
	e->used = false;
	e->pid = 0;
	e->tgid = 0;
	e->start_time = 0;
	e->enable = 0;
	e->comm[0] = '\0';
	atomic_dec(&obs_ux_active);
}

int obs_ux_flag_set(pid_t pid, int enable)
{
	struct task_struct *task;
	struct obs_ux_entry *e;
	pid_t tgid, gpid, evict_pid = 0;
	u64 start_time, evict_start = 0;
	char comm[TASK_COMM_LEN];
	unsigned long flags;
	unsigned int i;

	if (pid <= 0 || pid > PID_MAX_LIMIT)
		return -EINVAL;
	if (enable < 0 || enable >= OBS_ASYNC_UX_MAX)
		return -EINVAL;
	if (!obs_ux_pool)
		return -ENODEV;

	rcu_read_lock();
	task = find_task_by_vpid(pid);
	if (!task) {
		rcu_read_unlock();
		return -ESRCH;
	}
	gpid = task_pid_nr(task);
	tgid = task->tgid;
	start_time = task->start_time;
	strscpy(comm, task->comm, sizeof(comm));
	rcu_read_unlock();

	spin_lock_irqsave(&obs_ux_lock, flags);
	e = obs_ux_find_locked(gpid, 0);
	if (enable == OBS_ASYNC_UX_DISABLE) {
		if (e)
			obs_ux_remove_slot_locked(e);
		rcu_read_lock();
		task = pid_task(find_pid_ns(gpid, &init_pid_ns), PIDTYPE_PID);
		if (task && task->start_time == start_time)
			marble_sa_set_binder_ux_mode(task, 0);
		rcu_read_unlock();
		spin_unlock_irqrestore(&obs_ux_lock, flags);
		return 0;
	}

	if (!e) {
		for (i = 0; i < OBS_UX_MAX; i++) {
			unsigned int idx = (obs_ux_next + i) % OBS_UX_MAX;

			if (!obs_ux_pool[idx].used) {
				e = &obs_ux_pool[idx];
				obs_ux_next = (idx + 1) % OBS_UX_MAX;
				break;
			}
		}
		if (!e) {
			/* Reclaim exited or PID-reused entries before evicting a live task. */
			rcu_read_lock();
			for (i = 0; i < OBS_UX_MAX; i++) {
				unsigned int idx = (obs_ux_next + i) % OBS_UX_MAX;
				struct obs_ux_entry *s = &obs_ux_pool[idx];
				struct task_struct *st;

				if (!s->used)
					continue;
				st = pid_task(find_pid_ns(s->pid, &init_pid_ns), PIDTYPE_PID);
				if (!st || st->start_time != s->start_time ||
				    (READ_ONCE(st->flags) & PF_EXITING)) {
					if (st && st->start_time == s->start_time)
						marble_sa_set_binder_ux_mode(st, 0);
					obs_ux_remove_slot_locked(s);
					if (!e) {
						e = s;
						obs_ux_next = (idx + 1) % OBS_UX_MAX;
					}
				}
			}
			rcu_read_unlock();
		}
		if (!e) {
			/* Bounded table: reclaim oldest ring slot. */
			e = &obs_ux_pool[obs_ux_next];
			obs_ux_next = (obs_ux_next + 1) % OBS_UX_MAX;
			evict_pid = e->pid;
			evict_start = e->start_time;
			obs_ux_remove_slot_locked(e);
		}
		e->used = true;
		e->pid = gpid;
		hash_add(obs_ux_ht, &e->node, (u32)gpid);
		atomic_inc(&obs_ux_active);
	}
	e->tgid = tgid;
	e->start_time = start_time;
	e->enable = enable;
	strscpy(e->comm, comm, sizeof(e->comm));
	rcu_read_lock();
	if (evict_pid) {
		struct task_struct *evict_t =
			pid_task(find_pid_ns(evict_pid, &init_pid_ns), PIDTYPE_PID);

		if (evict_t && evict_t->start_time == evict_start)
			marble_sa_set_binder_ux_mode(evict_t, 0);
	}
	task = pid_task(find_pid_ns(gpid, &init_pid_ns), PIDTYPE_PID);
	if (task && task->start_time == start_time)
		marble_sa_set_binder_ux_mode(task, (u8)enable);
	rcu_read_unlock();
	spin_unlock_irqrestore(&obs_ux_lock, flags);

	if (READ_ONCE(obs_sched_debug) & OBS_LOG_SET_ASYNC_UX)
		pr_info_ratelimited("ux_flag set pid=%d tgid=%d comm=%s enable=%d\n",
				    gpid, tgid, comm, enable);
	return 0;
}

int obs_ux_flag_clear(pid_t pid)
{
	struct obs_ux_entry *e;
	struct task_struct *task;
	pid_t gpid = pid;
	u64 start_time = 0;
	unsigned long flags;

	if (pid <= 0 || pid > PID_MAX_LIMIT)
		return -EINVAL;
	if (!obs_ux_pool)
		return -ENODEV;

	rcu_read_lock();
	task = find_task_by_vpid(pid);
	if (task) {
		gpid = task_pid_nr(task);
		start_time = task->start_time;
	}
	rcu_read_unlock();

	spin_lock_irqsave(&obs_ux_lock, flags);
	e = obs_ux_find_locked(gpid, 0);
	if (e)
		obs_ux_remove_slot_locked(e);
	if (start_time) {
		rcu_read_lock();
		task = pid_task(find_pid_ns(gpid, &init_pid_ns), PIDTYPE_PID);
		if (task && task->start_time == start_time)
			marble_sa_set_binder_ux_mode(task, 0);
		rcu_read_unlock();
	}
	spin_unlock_irqrestore(&obs_ux_lock, flags);
	return 0;
}

int obs_ux_flag_get_task(struct task_struct *task)
{
	struct obs_ux_entry *e;
	unsigned long flags;
	int enable = 0;

	if (!task || !obs_ux_pool || !atomic_read(&obs_ux_active))
		return 0;

	spin_lock_irqsave(&obs_ux_lock, flags);
	e = obs_ux_find_locked(task->pid, task->start_time);
	if (e)
		enable = e->enable;
	spin_unlock_irqrestore(&obs_ux_lock, flags);
	return enable;
}

struct obs_ux_snap {
	pid_t pid;
	pid_t tgid;
	u64 start_time;
	int enable;
	bool dead;
	int prio;
	char comm[TASK_COMM_LEN];
};

void obs_ux_flag_dump_seq(struct seq_file *m)
{
	struct obs_ux_snap *snap;
	unsigned long flags;
	unsigned int i, n = 0;
	bool any_dead = false;
	int printed = 0;

	if (!obs_ux_pool) {
		seq_puts(m, "none\n");
		return;
	}

	snap = kvmalloc_array(OBS_UX_MAX, sizeof(*snap), GFP_KERNEL);
	if (!snap) {
		seq_puts(m, "none\n");
		return;
	}

	spin_lock_irqsave(&obs_ux_lock, flags);
	for (i = 0; i < OBS_UX_MAX; i++) {
		struct obs_ux_entry *e = &obs_ux_pool[i];

		if (!e->used)
			continue;
		snap[n].pid = e->pid;
		snap[n].tgid = e->tgid;
		snap[n].start_time = e->start_time;
		snap[n].enable = e->enable;
		snap[n].dead = false;
		n++;
	}
	spin_unlock_irqrestore(&obs_ux_lock, flags);

	rcu_read_lock();
	for (i = 0; i < n; i++) {
		struct task_struct *t =
			pid_task(find_pid_ns(snap[i].pid, &init_pid_ns), PIDTYPE_PID);

		if (!t || t->start_time != snap[i].start_time) {
			snap[i].dead = true;
			any_dead = true;
			continue;
		}
		snap[i].prio = marble_sa_ux_prio(t);
		strscpy(snap[i].comm, t->comm, sizeof(snap[i].comm));
	}
	rcu_read_unlock();

	if (any_dead) {
		spin_lock_irqsave(&obs_ux_lock, flags);
		for (i = 0; i < n; i++) {
			struct obs_ux_entry *e;

			if (!snap[i].dead)
				continue;
			e = obs_ux_find_locked(snap[i].pid, snap[i].start_time);
			if (e)
				obs_ux_remove_slot_locked(e);
		}
		spin_unlock_irqrestore(&obs_ux_lock, flags);
	}

	for (i = 0; i < n; i++) {
		if (snap[i].dead)
			continue;
		seq_printf(m, "pid=%d tgid=%d comm=%s enable=%d ux_prio=%d\n",
			   snap[i].pid, snap[i].tgid, snap[i].comm,
			   snap[i].enable, snap[i].prio);
		printed++;
	}

	kvfree(snap);
	if (!printed)
		seq_puts(m, "none\n");
}

/* ---- Balanced tracked inherit boost (never leaks refcount) ---- */

static struct obs_inh_entry *obs_inh_find_locked(pid_t tid, u64 start_time)
{
	struct obs_inh_entry *e;

	hash_for_each_possible(obs_inh_ht, e, node, (u32)tid) {
		if (e->used && e->tid == tid && e->start_time == start_time)
			return e;
	}
	return NULL;
}

static int obs_inh_sweep_locked(u64 now_ns, struct pid **to_put, int max_put)
{
	unsigned int remaining = obs_inh_count;
	int n_put = 0;
	unsigned int i;

	if (!obs_inh_pool || !remaining)
		return 0;

	rcu_read_lock();
	for (i = 0; i < OBS_INH_MAX && n_put < max_put; i++) {
		struct obs_inh_entry *s = &obs_inh_pool[i];
		struct task_struct *st;
		bool expired;

		if (!s->used)
			continue;
		st = pid_task(s->pid_ref, PIDTYPE_PID);
		expired = s->grant_ns && now_ns >= s->grant_ns &&
			  now_ns - s->grant_ns >= OBS_INH_TTL_NS;
		if (!st || st->start_time != s->start_time ||
		    (READ_ONCE(st->flags) & PF_EXITING) || expired) {
			if (st && st->start_time == s->start_time)
				marble_sa_unset_inherit_ux(st, MSA_INH_BINDER_ASYNC);
			hash_del(&s->node);
			s->used = false;
			s->tid = 0;
			s->start_time = 0;
			s->grant_ns = 0;
			obs_inh_count--;
			atomic_dec(&obs_inh_active);
			to_put[n_put++] = s->pid_ref;
			s->pid_ref = NULL;
		}
		/* Count every occupied slot, including those just reclaimed. */
		if (!--remaining)
			break;
	}
	rcu_read_unlock();
	return n_put;
}

static void obs_inh_reap_fn(struct work_struct *work)
{
	struct pid *stale_put[32];
	unsigned long flags;
	u64 now_ns = ktime_get_mono_fast_ns();
	int n_put, i;

	do {
		spin_lock_irqsave(&obs_inh_lock, flags);
		n_put = obs_inh_sweep_locked(now_ns, stale_put,
					     ARRAY_SIZE(stale_put));
		spin_unlock_irqrestore(&obs_inh_lock, flags);
		for (i = 0; i < n_put; i++)
			put_pid(stale_put[i]);
		if (n_put > 0)
			atomic64_add(n_put, &stat_inh_released);
	} while (n_put == ARRAY_SIZE(stale_put));

	if (!READ_ONCE(obs_inh_shutting_down) &&
	    atomic_read(&obs_inh_active) > 0)
		queue_delayed_work(system_power_efficient_wq,
				   &obs_inh_reap_work, OBS_INH_REAP_JIFFIES);
}

static bool obs_inh_grant(struct task_struct *task, u8 prio, u8 depth)
{
	struct obs_inh_entry *e = NULL;
	struct pid *pid_ref;
	struct pid *stale_put[32];
	u64 now_ns;
	int n_put = 0;
	unsigned long flags;
	unsigned int i;

	if (!task || !obs_inh_pool || !marble_sa_normal(task))
		return false;
	if (depth >= MSA_INH_DEPTH_MAX || marble_sa_is_inherited(task))
		return false;

	pid_ref = get_task_pid(task, PIDTYPE_PID);
	if (!pid_ref)
		return false;

	now_ns = ktime_get_mono_fast_ns();
	spin_lock_irqsave(&obs_inh_lock, flags);
	/* Always reclaim exited, PID-reused, or TTL-expired boosts before lookup/alloc. */
	n_put = obs_inh_sweep_locked(now_ns, stale_put, ARRAY_SIZE(stale_put));
	if (obs_inh_find_locked(task->pid, task->start_time)) {
		spin_unlock_irqrestore(&obs_inh_lock, flags);
		put_pid(pid_ref);
		for (i = 0; i < (unsigned int)n_put; i++)
			put_pid(stale_put[i]);
		if (n_put > 0)
			atomic64_add(n_put, &stat_inh_released);
		return false;
	}

	for (i = 0; i < OBS_INH_MAX; i++) {
		if (!obs_inh_pool[i].used) {
			e = &obs_inh_pool[i];
			break;
		}
	}
	if (!e) {
		spin_unlock_irqrestore(&obs_inh_lock, flags);
		put_pid(pid_ref);
		for (i = 0; i < (unsigned int)n_put; i++)
			put_pid(stale_put[i]);
		if (n_put > 0)
			atomic64_add(n_put, &stat_inh_released);
		atomic64_inc(&stat_inh_table_full);
		return false;
	}

	e->used = true;
	e->tid = task->pid;
	e->start_time = task->start_time;
	e->grant_ns = now_ns;
	e->pid_ref = pid_ref;
	hash_add(obs_inh_ht, &e->node, (u32)e->tid);
	obs_inh_count++;
	atomic_inc(&obs_inh_active);
	/* Hold obs_inh_lock across set_inherit_ux so concurrent release sees it. */
	marble_sa_set_inherit_ux(task, MSA_INH_BINDER_ASYNC, prio, depth);
	spin_unlock_irqrestore(&obs_inh_lock, flags);

	if (!READ_ONCE(obs_inh_shutting_down))
		queue_delayed_work(system_power_efficient_wq,
				   &obs_inh_reap_work, OBS_INH_REAP_JIFFIES);

	for (i = 0; i < (unsigned int)n_put; i++)
		put_pid(stale_put[i]);
	if (n_put > 0)
		atomic64_add(n_put, &stat_inh_released);
	atomic64_inc(&stat_inh_granted);
	return true;
}

static void obs_inh_release(struct task_struct *task)
{
	struct obs_inh_entry *e;
	struct pid *to_put = NULL;
	unsigned long flags;

	if (!task || !obs_inh_pool || !atomic_read(&obs_inh_active))
		return;

	spin_lock_irqsave(&obs_inh_lock, flags);
	e = obs_inh_find_locked(task->pid, task->start_time);
	if (e) {
		marble_sa_unset_inherit_ux(task, MSA_INH_BINDER_ASYNC);
		hash_del(&e->node);
		e->used = false;
		e->tid = 0;
		e->start_time = 0;
		e->grant_ns = 0;
		to_put = e->pid_ref;
		e->pid_ref = NULL;
		obs_inh_count--;
		atomic_dec(&obs_inh_active);
	}
	spin_unlock_irqrestore(&obs_inh_lock, flags);

	if (to_put) {
		put_pid(to_put);
		atomic64_inc(&stat_inh_released);
	}
}

/* ---- Last async binder node -> thread mapping ---- */

static void obs_node_set(const struct binder_node *bnode,
			 const struct binder_proc *proc,
			 struct task_struct *task)
{
	struct obs_node_entry *ne = NULL;
	struct obs_thrnode_entry *te = NULL;
	unsigned long flags;

	if (!bnode || !proc || !task || !obs_node_pool || !obs_thrnode_pool)
		return;

	spin_lock_irqsave(&obs_node_lock, flags);
	hash_for_each_possible(obs_node_ht, ne, node, (unsigned long)bnode) {
		if (ne->used && ne->bnode == bnode)
			goto update_node;
	}
	ne = &obs_node_pool[obs_node_next];
	obs_node_next = (obs_node_next + 1) % OBS_NODE_MAX;
	if (ne->used)
		hash_del(&ne->node);
	ne->used = true;
	ne->bnode = bnode;
	hash_add(obs_node_ht, &ne->node, (unsigned long)bnode);

update_node:
	ne->proc = proc;
	ne->tid = task->pid;
	ne->start_time = task->start_time;

	hash_for_each_possible(obs_thrnode_ht, te, node, (u32)task->pid) {
		if (te->used && te->tid == task->pid)
			goto update_thr;
	}
	te = &obs_thrnode_pool[obs_thrnode_next];
	obs_thrnode_next = (obs_thrnode_next + 1) % OBS_THRNODE_MAX;
	if (te->used)
		hash_del(&te->node);
	else
		atomic_inc(&obs_thrnode_active);
	te->used = true;
	te->tid = task->pid;
	hash_add(obs_thrnode_ht, &te->node, (u32)task->pid);

update_thr:
	te->bnode = bnode;
	spin_unlock_irqrestore(&obs_node_lock, flags);

	if (READ_ONCE(obs_sched_debug) & OBS_LOG_TRACK_NODE)
		pr_info_ratelimited("node_set node=%d tid=%d comm=%s\n",
				    bnode->debug_id, task->pid, task->comm);
}

static void obs_node_clear_task(struct task_struct *task)
{
	struct obs_thrnode_entry *te;
	struct obs_node_entry *ne;
	const struct binder_node *bnode = NULL;
	unsigned long flags;

	if (!task || !obs_node_pool || !obs_thrnode_pool ||
	    !atomic_read(&obs_thrnode_active))
		return;

	spin_lock_irqsave(&obs_node_lock, flags);
	hash_for_each_possible(obs_thrnode_ht, te, node, (u32)task->pid) {
		if (te->used && te->tid == task->pid) {
			bnode = te->bnode;
			hash_del(&te->node);
			te->used = false;
			te->tid = 0;
			te->bnode = NULL;
			atomic_dec(&obs_thrnode_active);
			break;
		}
	}
	if (bnode) {
		hash_for_each_possible(obs_node_ht, ne, node, (unsigned long)bnode) {
			if (ne->used && ne->bnode == bnode &&
			    ne->tid == task->pid &&
			    ne->start_time == task->start_time) {
				hash_del(&ne->node);
				ne->used = false;
				ne->bnode = NULL;
				ne->proc = NULL;
				ne->tid = 0;
				ne->start_time = 0;
				break;
			}
		}
	}
	spin_unlock_irqrestore(&obs_node_lock, flags);
}

/* Caller must hold proc->inner_lock (guaranteed in proc_transaction_finish). */
static struct task_struct *obs_node_find_task_ilocked(struct binder_proc *proc,
						      const struct binder_node *bnode)
{
	struct obs_node_entry *ne;
	struct rb_node *n;
	pid_t tid = 0;
	u64 start_time = 0;
	unsigned long flags;
	unsigned int count = 0;

	if (!proc || !bnode || !obs_node_pool)
		return NULL;

	spin_lock_irqsave(&obs_node_lock, flags);
	hash_for_each_possible(obs_node_ht, ne, node, (unsigned long)bnode) {
		if (ne->used && ne->bnode == bnode && ne->proc == proc) {
			tid = ne->tid;
			start_time = ne->start_time;
			break;
		}
	}
	spin_unlock_irqrestore(&obs_node_lock, flags);

	if (!tid)
		return NULL;

	for (n = rb_first(&proc->threads); n && count < OBS_CHECK_MAX_NODES;
	     n = rb_next(n), count++) {
		struct binder_thread *thr = rb_entry(n, struct binder_thread, rb_node);
		struct task_struct *t = thr->task;

		if (t && t->pid == tid && t->start_time == start_time)
			return t;
	}
	return NULL;
}

/* ---- Pending/no-thread async UX transaction table ---- */

static void obs_txn_put(const struct binder_transaction *t, u8 prio, u8 depth, u8 tflags)
{
	struct obs_txn_entry *e;
	unsigned long flags;

	if (!t || !obs_txn_pool)
		return;

	spin_lock_irqsave(&obs_txn_lock, flags);
	hash_for_each_possible(obs_txn_ht, e, node, (unsigned long)t) {
		if (e->used && e->txn == t)
			goto update;
	}
	e = &obs_txn_pool[obs_txn_next];
	obs_txn_next = (obs_txn_next + 1) % OBS_TXN_MAX;
	if (e->used)
		hash_del(&e->node);
	else
		atomic_inc(&obs_txn_active);
	e->used = true;
	e->txn = t;
	hash_add(obs_txn_ht, &e->node, (unsigned long)t);

update:
	e->debug_id = t->debug_id;
	e->prio = prio;
	e->depth = depth;
	e->flags = tflags;
	spin_unlock_irqrestore(&obs_txn_lock, flags);
}

static bool obs_txn_take(const struct binder_transaction *t, u8 *prio, u8 *depth)
{
	struct obs_txn_entry *e;
	unsigned long flags;
	bool found = false;

	if (!t || !obs_txn_pool || !atomic_read(&obs_txn_active))
		return false;

	spin_lock_irqsave(&obs_txn_lock, flags);
	hash_for_each_possible(obs_txn_ht, e, node, (unsigned long)t) {
		if (e->used && e->txn == t && e->debug_id == t->debug_id) {
			if (prio)
				*prio = e->prio;
			if (depth)
				*depth = e->depth;
			hash_del(&e->node);
			e->used = false;
			e->txn = NULL;
			e->debug_id = 0;
			atomic_dec(&obs_txn_active);
			found = true;
			break;
		}
	}
	spin_unlock_irqrestore(&obs_txn_lock, flags);
	return found;
}

/* ---- sync_insert_queue tracking table and 2-slot limiter ---- */

static void obs_sync_mark_locked(const struct binder_transaction *t)
{
	struct obs_sync_entry *e;

	lockdep_assert_held(&obs_sync_lock);
	hash_for_each_possible(obs_sync_ht, e, node, (unsigned long)t) {
		if (e->used && e->txn == t && e->debug_id == t->debug_id)
			return;
	}
	e = &obs_sync_pool[obs_sync_next];
	obs_sync_next = (obs_sync_next + 1) % OBS_SYNC_MAX;
	if (e->used)
		hash_del(&e->node);
	else
		atomic_inc(&obs_sync_active);
	e->used = true;
	e->txn = t;
	e->debug_id = t->debug_id;
	hash_add(obs_sync_ht, &e->node, (unsigned long)t);
}

static void obs_sync_unmark(const struct binder_transaction *t)
{
	struct obs_sync_entry *e;
	unsigned long flags;
	u64 now;
	int i;

	if (!t || !obs_sync_pool || !atomic_read(&obs_sync_active))
		return;

	now = sched_clock();
	spin_lock_irqsave(&obs_sync_lock, flags);
	hash_for_each_possible(obs_sync_ht, e, node, (unsigned long)t) {
		if (e->used && e->txn == t) {
			hash_del(&e->node);
			e->used = false;
			e->txn = NULL;
			e->debug_id = 0;
			atomic_dec(&obs_sync_active);
			break;
		}
	}
	for (i = 0; i < OBS_INSERT_SLOTS; i++) {
		if (obs_insert_limit[i].debug_id &&
		    (obs_insert_limit[i].debug_id == t->debug_id ||
		     now - obs_insert_limit[i].ts_ns > OBS_INSERT_LIMIT_TTL_NS)) {
			obs_insert_limit[i].debug_id = 0;
			obs_insert_limit[i].ts_ns = 0;
			atomic_dec(&obs_sync_active);
		}
	}
	spin_unlock_irqrestore(&obs_sync_lock, flags);
}

static bool obs_sync_item_is_ux_or_rt_locked(const struct binder_transaction *pt)
{
	struct obs_sync_entry *e;

	if (pt->priority.sched_policy == SCHED_FIFO ||
	    pt->priority.sched_policy == SCHED_RR)
		return true;

	hash_for_each_possible(obs_sync_ht, e, node, (unsigned long)pt) {
		if (e->used && e->txn == pt && e->debug_id == pt->debug_id)
			return true;
	}
	return false;
}

/* ---- Foreground priority queue (fg_todo) using binder_proc/binder_work oem_data1 ---- */

static inline void obs_set_work_seq(struct binder_work *w)
{
	u64 seq;

	if (!w)
		return;
	seq = (u64)atomic64_inc_return(&obs_work_seq);
	WRITE_ONCE(w->android_oem_data1, seq);
}

static inline u64 obs_get_work_seq(const struct binder_work *w)
{
	return w ? READ_ONCE(w->android_oem_data1) : 0ULL;
}

static inline bool obs_seq_before(u64 a, u64 b)
{
	return (s64)(a - b) < 0;
}

static inline struct obs_binder_proc *obs_get_obp_ilocked(struct binder_proc *proc)
{
	if (!proc)
		return NULL;
	return (struct obs_binder_proc *)(uintptr_t)smp_load_acquire(&proc->android_oem_data1);
}

static struct obs_binder_proc *obs_lookup_obp_tracked(struct binder_proc *proc)
{
	struct obs_binder_proc *e, *found = NULL;
	unsigned long flags;
	u64 raw;

	if (!proc)
		return NULL;
	raw = smp_load_acquire(&proc->android_oem_data1);
	if (!raw)
		return NULL;

	spin_lock_irqsave(&obs_obp_lock, flags);
	hash_for_each_possible(obs_obp_ht, e, hnode, (unsigned long)proc) {
		if (e->proc == proc && (u64)(uintptr_t)e == raw) {
			found = e;
			break;
		}
	}
	spin_unlock_irqrestore(&obs_obp_lock, flags);
	return found;
}

/* Called with inner_lock held or from binder_free_proc's final release. */
static void obs_drop_obp(struct binder_proc *proc, struct obs_binder_proc *obp)
{
	unsigned long flags;

	WARN_ON_ONCE(!list_empty(&obp->fg_todo));
	WRITE_ONCE(proc->android_oem_data1, 0);
	spin_lock_irqsave(&obs_obp_lock, flags);
	hash_del(&obp->hnode);
	spin_unlock_irqrestore(&obs_obp_lock, flags);
	kfree(obp);
	if (atomic_dec_and_test(&obs_obp_count))
		wake_up_all(&obs_obp_drained);
}

/* Match drivers/android/binder.c binder_wakeup_proc_ilocked(). */
static void obs_wakeup_proc_ilocked(struct binder_proc *proc)
{
	struct binder_thread *thread;
	struct rb_node *n;
	unsigned int count = 0;

	lockdep_assert_held(&proc->inner_lock);

	thread = list_first_entry_or_null(&proc->waiting_threads,
					  struct binder_thread,
					  waiting_thread_node);
	if (thread) {
		list_del_init(&thread->waiting_thread_node);
		wake_up_interruptible(&thread->wait);
		return;
	}

	for (n = rb_first(&proc->threads); n && count < OBS_CHECK_MAX_NODES;
	     n = rb_next(n), count++) {
		thread = rb_entry(n, struct binder_thread, rb_node);
		if ((READ_ONCE(thread->looper) & OBS_BINDER_LOOPER_STATE_POLL) &&
		    !thread->transaction_stack && list_empty(&thread->todo))
			wake_up_interruptible(&thread->wait);
	}
}

static void obs_fg_splice_live_procs(bool clear_oem_data)
{
	struct mutex *lock = smp_load_acquire(&obs_binder_procs_lock);
	struct hlist_head *procs = READ_ONCE(obs_binder_procs);
	struct binder_proc *proc;

	if (!lock || !procs)
		return;

	mutex_lock(lock);
	hlist_for_each_entry(proc, procs, proc_node) {
		struct obs_binder_proc *obp;

		spin_lock(&proc->inner_lock);
		obp = obs_lookup_obp_tracked(proc);
		if (obp) {
			if (!list_empty(&obp->fg_todo)) {
				list_splice_tail_init(&obp->fg_todo, &proc->todo);
				obp->continuous_fg = 0;
				obs_wakeup_proc_ilocked(proc);
			}
			if (clear_oem_data)
				obs_drop_obp(proc, obp);
		}
		spin_unlock(&proc->inner_lock);
	}
	mutex_unlock(lock);
}

void obs_fg_list_set_enable(unsigned int enable)
{
	unsigned int prev = xchg(&obs_fg_list_enable, enable ? 1U : 0U);

	if (prev && !enable)
		obs_fg_splice_live_procs(false);
}

static struct list_head *obs_fg_list_head(struct binder_proc *proc)
{
	struct obs_binder_proc *obp;

	obp = obs_lookup_obp_tracked(proc);
	if (!obp || !obp->fg_inited)
		return NULL;
	return &obp->fg_todo;
}

static const struct marble_binder_fg_ops obs_binder_fg_ops = {
	.fg_list_head = obs_fg_list_head,
};

static bool obs_proc_txn_is_ux_or_rt(const struct binder_transaction *pt)
{
	unsigned long flags;
	bool is_ux = false;

	if (!(pt->flags & TF_ONE_WAY)) {
		if (pt->priority.sched_policy == SCHED_FIFO ||
		    pt->priority.sched_policy == SCHED_RR)
			return true;
		if (!obs_sync_pool || !atomic_read(&obs_sync_active))
			return false;
		spin_lock_irqsave(&obs_sync_lock, flags);
		is_ux = obs_sync_item_is_ux_or_rt_locked(pt);
		spin_unlock_irqrestore(&obs_sync_lock, flags);
		return is_ux;
	}

	if (!obs_txn_pool || !atomic_read(&obs_txn_active))
		return false;
	spin_lock_irqsave(&obs_txn_lock, flags);
	{
		struct obs_txn_entry *e;

		hash_for_each_possible(obs_txn_ht, e, node, (unsigned long)pt) {
			if (e->used && e->txn == pt && e->debug_id == pt->debug_id) {
				is_ux = true;
				break;
			}
		}
	}
	spin_unlock_irqrestore(&obs_txn_lock, flags);
	return is_ux;
}

static bool obs_fg_select_decision(bool proc_empty, u64 fg_seq, u64 proc_seq,
				   bool proc_is_txn, bool proc_is_oneway,
				   bool proc_is_ux_or_rt, bool async_first,
				   int *continuous_fg)
{
	bool select_fg;

	if (proc_empty)
		return true;

	if (proc_is_txn && obs_seq_before(proc_seq, fg_seq)) {
		if (proc_is_ux_or_rt) {
			select_fg = false;
			goto out;
		}
		if (async_first && proc_is_oneway) {
			select_fg = false;
			goto out;
		}
	}

	if (*continuous_fg < OBS_MAX_CONTINUOUS_FG)
		select_fg = true;
	else if (obs_seq_before(proc_seq, fg_seq))
		select_fg = false;
	else
		select_fg = true;

out:
	if (select_fg)
		(*continuous_fg)++;
	else
		*continuous_fg = 0;
	return select_fg;
}

static bool obs_fg_enqueue_work_ilocked(struct binder_proc *proc,
					struct binder_work *w)
{
	struct obs_binder_proc *obp = obs_get_obp_ilocked(proc);
	struct list_head *pos;
	int fg_cnt = 0;

	if (!obp || !obp->fg_inited)
		return false;

	list_for_each(pos, &obp->fg_todo) {
		if (++fg_cnt >= OBS_MAX_WORKS_IN_FGLIST)
			return false;
	}

	obs_set_work_seq(w);
	list_add_tail(&w->entry, &obp->fg_todo);
	return true;
}

/* ---- get_random_binder_task ---- */

static bool obs_is_binder_thread_comm(const struct binder_proc *proc,
				      const struct task_struct *task)
{
	const char *cname;

	if (!proc || !proc->context || !proc->context->name || !task)
		return false;
	cname = proc->context->name;
	if (!strcmp(cname, OBS_BINDER_CTX_NAME))
		return strstr(task->comm, OBS_BINDER_THR_NAME) &&
		       !strstr(task->comm, OBS_VNDBINDER_THR_NAME);
	if (!strcmp(cname, OBS_HWBINDER_CTX_NAME))
		return strstr(task->comm, OBS_HWBINDER_THR_NAME) != NULL;
	if (!strcmp(cname, OBS_VNDBINDER_CTX_NAME))
		return strstr(task->comm, OBS_VNDBINDER_THR_NAME) != NULL;
	return false;
}

static bool obs_need_more_tasks(struct task_struct *from_task)
{
	struct task_struct *leader;

	if (!obs_select_more_tasks || !from_task)
		return false;
	leader = from_task->group_leader;
	if (!leader)
		return false;
	return !strncmp(leader->comm, OBS_SURFACEFLINGER_NAME, TASK_COMM_LEN) &&
	       !strncmp(from_task->comm, OBS_SF_BGEXEC_NAME, TASK_COMM_LEN);
}

static void obs_try_boost_random_task(struct binder_proc *proc, bool sync,
				      bool pending_async, u8 prio, u8 depth)
{
	struct task_struct *selected[OBS_MAX_SELECTED_TASK] = { NULL };
	bool from_poll[OBS_MAX_SELECTED_TASK] = { false };
	struct rb_node *n;
	int desired = READ_ONCE(obs_desired_select_num);
	int found = 0;
	int ux_rt_cnt = 0;
	int thr_cnt = 0;
	int nodes = 0;
	int i;

	/* obs_inh_grant() rejects every candidate at the depth limit. */
	if (depth >= MSA_INH_DEPTH_MAX || !READ_ONCE(obs_get_random_binder_task))
		return;
	if (!proc || !proc->tsk || proc->max_threads <= 0 ||
	    proc->requested_threads_started <= 0)
		return;

	if (obs_need_more_tasks(current))
		desired += obs_select_more_tasks;
	if (desired < 1)
		return;
	if (desired > OBS_MAX_SELECTED_TASK)
		desired = OBS_MAX_SELECTED_TASK;

	for (n = rb_first(&proc->threads); n && nodes < OBS_CHECK_MAX_NODES;
	     n = rb_next(n), nodes++) {
		struct binder_thread *thr = rb_entry(n, struct binder_thread, rb_node);
		struct task_struct *t = thr->task;

		if (!obs_is_binder_thread_comm(proc, t))
			continue;
		if (marble_sa_task_ux(t) || obs_task_is_rt(t)) {
			ux_rt_cnt++;
			if (ux_rt_cnt > OBS_MAX_UX_FOR_RANDOM)
				break;
		} else if (!marble_sa_is_inherited(t) &&
			   READ_ONCE(t->__state) == TASK_RUNNING) {
			selected[found++] = t;
			if (found >= desired)
				break;
		}
		thr_cnt++;
		if (thr_cnt >= proc->requested_threads_started)
			break;
	}

	/* Bounded poll_idle fallback for BINDER_LOOPER_STATE_POLL threads.
	 * Skip when !sync && pending_async because binder does not wake proc
	 * while an async transaction is already in flight on target_node.
	 */
	if ((sync || !pending_async) && found < desired &&
	    ux_rt_cnt <= OBS_MAX_UX_FOR_RANDOM) {
		int poll_nodes = 0;

		for (n = rb_first(&proc->threads);
		     n && found < desired && poll_nodes < OBS_CHECK_MAX_NODES;
		     n = rb_next(n), poll_nodes++) {
			struct binder_thread *thr = rb_entry(n, struct binder_thread, rb_node);
			struct task_struct *t = thr->task;
			bool dup = false;

			if (!t)
				continue;
			if (!(READ_ONCE(thr->looper) & OBS_BINDER_LOOPER_STATE_POLL))
				continue;
			if (thr->transaction_stack || !list_empty(&thr->todo))
				continue;
			if (marble_sa_task_ux(t) || obs_task_is_rt(t) ||
			    marble_sa_is_inherited(t))
				continue;
			for (i = 0; i < found; i++) {
				if (selected[i] == t) {
					dup = true;
					break;
				}
			}
			if (dup)
				continue;
			from_poll[found] = true;
			selected[found++] = t;
		}
	}

	for (i = 0; i < found; i++) {
		if (obs_inh_grant(selected[i], prio, depth)) {
			atomic64_inc(&stat_random_task_boost);
			if (from_poll[i])
				atomic64_inc(&stat_poll_idle_fallback);
			obs_sched_trace(OBS_LOG_SYSTRACE_LVL0,
					from_poll[i] ? "poll_idle" :
					(sync ? "rnd_sync" : "rnd_async"),
					proc->pid, selected[i]->pid);
			if (READ_ONCE(obs_sched_debug) & OBS_LOG_GET_SELECT_TASK)
				pr_info_ratelimited("random boost proc=%d task=%d sync=%d poll=%d\n",
						    proc->pid, selected[i]->pid, sync,
						    from_poll[i]);
		}
	}
}

/* ---- Vendor hook handlers (all multi-probe android_vh_*) ---- */

static void obs_vh_binder_preset(void *unused, struct hlist_head *hhead,
				 struct mutex *lock, struct binder_proc *proc)
{
	struct obs_binder_proc *obp;
	unsigned long flags;
	bool attached = false;

	if (hhead)
		WRITE_ONCE(obs_binder_procs, hhead);
	if (lock)
		smp_store_release(&obs_binder_procs_lock, lock);
	if (!proc)
		return;

	/* Tracepoint probes run with preemption disabled, even outside inner_lock.
	 * This queue is optional: keep native Binder ordering on allocation failure.
	 */
	obp = kzalloc(sizeof(*obp), GFP_NOWAIT);
	if (!obp)
		return;
	INIT_LIST_HEAD(&obp->fg_todo);
	obp->proc = proc;
	obp->fg_inited = true;

	spin_lock(&proc->inner_lock);
	if (!READ_ONCE(proc->android_oem_data1)) {
		spin_lock_irqsave(&obs_obp_lock, flags);
		hash_add(obs_obp_ht, &obp->hnode, (unsigned long)proc);
		atomic_inc(&obs_obp_count);
		smp_store_release(&proc->android_oem_data1, (u64)(uintptr_t)obp);
		spin_unlock_irqrestore(&obs_obp_lock, flags);
		attached = true;
	}
	spin_unlock(&proc->inner_lock);

	if (!attached)
		kfree(obp);
}

static void obs_vh_binder_list_add_work(void *unused, struct binder_work *w,
					struct list_head *target_list)
{
	if (!obs_hooks_active() || !READ_ONCE(obs_fg_list_enable) || !w)
		return;
	obs_set_work_seq(w);
}

static void obs_vh_binder_has_special_work_ilocked(void *unused,
						   struct binder_thread *thread,
						   bool do_proc_work,
						   bool *has_work)
{
	struct obs_binder_proc *obp;

	if (!do_proc_work || !has_work || *has_work || !thread || !thread->proc)
		return;
	obp = obs_get_obp_ilocked(thread->proc);
	if (obp && obp->fg_inited && !list_empty(&obp->fg_todo))
		*has_work = true;
}

static void obs_vh_binder_has_proc_work_ilocked(void *unused,
						struct binder_thread *thread,
						bool do_proc_work,
						bool *has_work)
{
	struct obs_binder_proc *obp;

	if (!do_proc_work || !has_work || *has_work || !thread || !thread->proc)
		return;
	obp = obs_get_obp_ilocked(thread->proc);
	if (obp && obp->fg_inited && !list_empty(&obp->fg_todo))
		*has_work = true;
}

static void obs_vh_binder_select_special_worklist(void *unused,
						  struct list_head **list,
						  struct binder_thread *thread,
						  struct binder_proc *proc,
						  int wait_for_proc_work,
						  bool *nothing_to_do)
{
	struct obs_binder_proc *obp;
	struct binder_work *fg_work;
	struct binder_work *proc_work;
	u64 fg_seq, proc_seq;
	bool async_first;
	bool proc_is_txn = false;
	bool proc_is_oneway = false;
	bool proc_is_ux_or_rt = false;

	if (!list || *list || !thread || !proc)
		return;
	/* thread->todo always has higher priority than proc->fg_todo. */
	if (!list_empty(&thread->todo) || !wait_for_proc_work)
		return;

	obp = obs_get_obp_ilocked(proc);
	if (!obp || !obp->fg_inited)
		return;
	fg_work = list_first_entry_or_null(&obp->fg_todo, struct binder_work, entry);
	if (!fg_work)
		return;
	/* Safe when proc->todo is empty (fixes SM8975 list_first_entry UB). */
	proc_work = list_first_entry_or_null(&proc->todo, struct binder_work, entry);
	fg_seq = obs_get_work_seq(fg_work);
	proc_seq = obs_get_work_seq(proc_work);
	async_first = READ_ONCE(obs_fg_list_async_first);
	/* Only older work can preempt foreground selection. At the quota
	 * it wins regardless of UX, so no nested table locks are needed.
	 */
	if (proc_work && proc_work->type == BINDER_WORK_TRANSACTION &&
	    obs_seq_before(proc_seq, fg_seq) &&
	    obp->continuous_fg < OBS_MAX_CONTINUOUS_FG) {
		struct binder_transaction *pt =
			container_of(proc_work, struct binder_transaction, work);

		proc_is_txn = true;
		proc_is_oneway = (pt->flags & TF_ONE_WAY) != 0;
		if (!proc_is_oneway || !async_first)
			proc_is_ux_or_rt = obs_proc_txn_is_ux_or_rt(pt);
	}

	if (obs_fg_select_decision(!proc_work, fg_seq, proc_seq, proc_is_txn,
				   proc_is_oneway, proc_is_ux_or_rt, async_first,
				   &obp->continuous_fg)) {
		*list = &obp->fg_todo;
		atomic64_inc(&stat_fg_list_selected);
	}
}

static void obs_vh_binder_release_special_work(void *unused,
					       struct binder_proc *proc,
					       struct list_head **special_list)
{
	struct obs_binder_proc *obp;

	if (!proc || !special_list)
		return;

	/* binder_deferred_release has already unlinked this proc. Only return
	 * a Binder-owned list: the private queue can be freed immediately.
	 */
	spin_lock(&proc->inner_lock);
	obp = obs_lookup_obp_tracked(proc);
	if (obp) {
		if (!list_empty(&obp->fg_todo)) {
			list_splice_tail_init(&obp->fg_todo, &proc->todo);
			*special_list = &proc->todo;
		}
		obs_drop_obp(proc, obp);
	}
	spin_unlock(&proc->inner_lock);
}

static void obs_vh_binder_free_proc(void *unused, struct binder_proc *proc)
{
	struct obs_binder_proc *obp = obs_lookup_obp_tracked(proc);

	if (obp)
		obs_drop_obp(proc, obp);
}

static void obs_vh_binder_special_task(void *unused, struct binder_transaction *t,
				       struct binder_proc *proc,
				       struct binder_thread *thread,
				       struct binder_work *w,
				       struct list_head *head,
				       bool sync, bool *enqueue_task)
{
	struct binder_work *pos;
	struct binder_work *target = NULL;
	unsigned long flags;
	u64 now;
	int i = 0;
	int slot = -1;
	bool fg, insert;

	/* sa_binder_async.c handles async (sync == false); only handle sync here. */
	if (!sync || !obs_hooks_active())
		return;
	fg = READ_ONCE(obs_fg_list_enable);
	insert = READ_ONCE(obs_sync_insert_queue);
	if (!fg && !insert)
		return;
	if (!t || !proc || !w || !head || !enqueue_task || !*enqueue_task)
		return;
	if (head != &proc->todo || !list_empty(&w->entry))
		return;

	if (!marble_sa_task_ux(current) && !obs_task_is_rt(current))
		return;

	if (fg && obs_fg_enqueue_work_ilocked(proc, w)) {
		*enqueue_task = false;
		atomic64_inc(&stat_fg_list_enqueued);
		obs_sched_trace(OBS_LOG_SYSTRACE_LVL0, "fg_enq",
				proc->pid, t->debug_id);
		return;
	}

	/* Mark foreground overflow even when sync insertion is disabled. */
	insert = insert && obs_proc_is_system_server(proc);
	if ((!fg && !insert) || !obs_sync_pool)
		return;

	now = insert ? sched_clock() : 0;
	spin_lock_irqsave(&obs_sync_lock, flags);
	obs_sync_mark_locked(t);
	if (!insert) {
		spin_unlock_irqrestore(&obs_sync_lock, flags);
		return;
	}
	for (i = 0; i < OBS_INSERT_SLOTS; i++) {
		if (obs_insert_limit[i].debug_id &&
		    now - obs_insert_limit[i].ts_ns > OBS_INSERT_LIMIT_TTL_NS) {
			obs_insert_limit[i].debug_id = 0;
			obs_insert_limit[i].ts_ns = 0;
			atomic_dec(&obs_sync_active);
		}
		if (!obs_insert_limit[i].debug_id && slot < 0)
			slot = i;
	}
	if (slot < 0) {
		spin_unlock_irqrestore(&obs_sync_lock, flags);
		return;
	}

	i = 0;
	list_for_each_entry(pos, head, entry) {
		struct binder_transaction *pt;

		if (++i > OBS_MAX_UX_IN_LIST)
			break;
		if (pos->type != BINDER_WORK_TRANSACTION)
			continue;
		pt = container_of(pos, struct binder_transaction, work);
		if (pt->flags & TF_ONE_WAY)
			continue;
		if (obs_sync_item_is_ux_or_rt_locked(pt))
			continue;
		target = pos;
		break;
	}

	if (target) {
		if (fg)
			obs_set_work_seq(w);
		list_add_tail(&w->entry, &target->entry);
		*enqueue_task = false;
		if (t->debug_id) {
			obs_insert_limit[slot].debug_id = t->debug_id;
			obs_insert_limit[slot].ts_ns = now;
			atomic_inc(&obs_sync_active);
		}
		spin_unlock_irqrestore(&obs_sync_lock, flags);
		atomic64_inc(&stat_sync_insert_hit);
		obs_sched_trace(OBS_LOG_SYSTRACE_LVL0, "sync_ins", proc->pid, t->debug_id);
		if (READ_ONCE(obs_sched_debug) & OBS_LOG_SYNC_INSERT)
			pr_info_ratelimited("sync_insert proc=%d txn=%d\n",
					    proc->pid, t->debug_id);
		return;
	}
	spin_unlock_irqrestore(&obs_sync_lock, flags);
}

static void obs_vh_binder_proc_txn_finish(void *unused, struct binder_proc *proc,
					  struct binder_transaction *t,
					  struct task_struct *binder_th_task,
					  bool pending_async, bool sync)
{
	u8 prio = 0;
	u8 depth = 0;
	bool is_ux;

	if (!obs_hooks_active() || !proc || !t)
		return;

	if (!sync && binder_th_task && READ_ONCE(obs_set_last_async_ux) &&
	    t->buffer && t->buffer->target_node) {
		obs_node_set(t->buffer->target_node, proc, binder_th_task);
		return;
	}

	if (binder_th_task)
		return;

	if (sync) {
		int p;

		if (!READ_ONCE(obs_get_random_binder_task))
			return;
		p = marble_sa_ux_prio(current);
		if (p >= 0) {
			prio = (u8)min_t(unsigned int, p, MSA_PRIO_MAX);
			depth = marble_sa_inherit_depth(current);
			obs_try_boost_random_task(proc, true, false, prio, depth);
		} else if (obs_task_is_rt(current)) {
			obs_try_boost_random_task(proc, true, false, 2, 0);
		}
		return;
	}

	if (!READ_ONCE(obs_set_async_ux_after_pending) &&
	    !READ_ONCE(obs_set_last_async_ux) &&
	    !READ_ONCE(obs_get_random_binder_task))
		return;

	is_ux = obs_sender_async_ux(current, &prio, &depth);
	if (!is_ux)
		return;

	if (READ_ONCE(obs_set_async_ux_after_pending))
		obs_txn_put(t, prio, depth,
			    pending_async ? OBS_TXN_PENDING_ASYNC : OBS_TXN_NO_THREAD);

	if (pending_async && READ_ONCE(obs_set_last_async_ux) &&
	    t->buffer && t->buffer->target_node) {
		struct task_struct *last_task;

		last_task = obs_node_find_task_ilocked(proc, t->buffer->target_node);
		if (last_task) {
			if (obs_inh_grant(last_task, prio, depth)) {
				atomic64_inc(&stat_last_async_ux_hit);
				obs_sched_trace(OBS_LOG_SYSTRACE_LVL0, "last_async",
						proc->pid, last_task->pid);
			}
			return;
		}
	}

	obs_try_boost_random_task(proc, false, pending_async, prio, depth);
}

static void obs_vh_binder_set_priority(void *unused, struct binder_transaction *t,
				       struct task_struct *task)
{
	u8 prio = 0;
	u8 depth = 0;

	if (!obs_hooks_active() || !t || !task || !(t->flags & TF_ONE_WAY))
		return;

	if (READ_ONCE(obs_set_last_async_ux) && t->buffer &&
	    t->buffer->target_node && t->to_proc && t->to_proc->tsk &&
	    t->to_proc->tsk->pid == current->tgid)
		obs_node_set(t->buffer->target_node, t->to_proc, task);

	if (READ_ONCE(obs_set_async_ux_after_pending) && obs_txn_take(t, &prio, &depth)) {
		if (obs_inh_grant(task, prio, depth)) {
			atomic64_inc(&stat_async_after_pending_hit);
			obs_sched_trace(OBS_LOG_SYSTRACE_LVL0, "after_pend",
					task->pid, t->debug_id);
			if (READ_ONCE(obs_sched_debug) & OBS_LOG_AFTER_PENDING)
				pr_info_ratelimited("after_pending task=%d txn=%d\n",
						    task->pid, t->debug_id);
		}
	}
}

static void obs_vh_binder_restore_priority(void *unused, struct binder_transaction *t,
					   struct task_struct *task)
{
	if (!t && task)
		obs_inh_release(task);
}

static void obs_vh_binder_txn_received(void *unused, struct binder_transaction *t,
				       struct binder_proc *proc,
				       struct binder_thread *thread, uint32_t cmd)
{
	if (!obs_hooks_active() || !t)
		return;

	if (!(t->flags & TF_ONE_WAY)) {
		if (atomic_read(&obs_sync_active))
			obs_sync_unmark(t);
		return;
	}

	/* Drop pending record if delivery bypassed set_priority. */
	obs_txn_take(t, NULL, NULL);

	if (READ_ONCE(obs_set_last_async_ux) && t->buffer &&
	    t->buffer->target_node && proc && thread && thread->task)
		obs_node_set(t->buffer->target_node, proc, thread->task);
}

static void obs_vh_binder_buffer_release(void *unused, struct binder_proc *proc,
					 struct binder_thread *thread,
					 struct binder_buffer *buffer,
					 bool has_transaction)
{
	if (!thread || !thread->task || !buffer)
		return;

	if (buffer->async_transaction) {
		obs_node_clear_task(thread->task);
		obs_inh_release(thread->task);
	}
}

/* ---- Init / exit ---- */

static int obs_sched_register_hooks(void)
{
	int ret;

	ret = register_trace_android_vh_binder_list_add_work(
		obs_vh_binder_list_add_work, NULL);
	if (ret)
		return ret;
	ret = register_trace_android_vh_binder_has_special_work_ilocked(
		obs_vh_binder_has_special_work_ilocked, NULL);
	if (ret)
		goto err_list_add;
	ret = register_trace_android_vh_binder_has_proc_work_ilocked(
		obs_vh_binder_has_proc_work_ilocked, NULL);
	if (ret)
		goto err_has_spec;
	ret = register_trace_android_vh_binder_select_special_worklist(
		obs_vh_binder_select_special_worklist, NULL);
	if (ret)
		goto err_has_proc;
	ret = register_trace_android_vh_binder_release_special_work(
		obs_vh_binder_release_special_work, NULL);
	if (ret)
		goto err_sel_spec;
	ret = register_trace_android_vh_binder_free_proc(
		obs_vh_binder_free_proc, NULL);
	if (ret)
		goto err_rel_spec;
	ret = register_trace_android_vh_binder_special_task(
		obs_vh_binder_special_task, NULL);
	if (ret)
		goto err_free_proc;
	ret = register_trace_android_vh_binder_proc_transaction_finish(
		obs_vh_binder_proc_txn_finish, NULL);
	if (ret)
		goto err_spec;
	ret = register_trace_android_vh_binder_set_priority(
		obs_vh_binder_set_priority, NULL);
	if (ret)
		goto err_fin;
	ret = register_trace_android_vh_binder_restore_priority(
		obs_vh_binder_restore_priority, NULL);
	if (ret)
		goto err_setp;
	ret = register_trace_android_vh_binder_transaction_received(
		obs_vh_binder_txn_received, NULL);
	if (ret)
		goto err_rest;
	ret = register_trace_android_vh_binder_buffer_release(
		obs_vh_binder_buffer_release, NULL);
	if (ret)
		goto err_recv;
	/* Publish queues only after all their consumer and release hooks exist. */
	ret = register_trace_android_vh_binder_preset(
		obs_vh_binder_preset, NULL);
	if (ret)
		goto err_buffer;
	return 0;

err_buffer:
	unregister_trace_android_vh_binder_buffer_release(
		obs_vh_binder_buffer_release, NULL);
err_recv:
	unregister_trace_android_vh_binder_transaction_received(
		obs_vh_binder_txn_received, NULL);
err_rest:
	unregister_trace_android_vh_binder_restore_priority(
		obs_vh_binder_restore_priority, NULL);
err_setp:
	unregister_trace_android_vh_binder_set_priority(
		obs_vh_binder_set_priority, NULL);
err_fin:
	unregister_trace_android_vh_binder_proc_transaction_finish(
		obs_vh_binder_proc_txn_finish, NULL);
err_spec:
	unregister_trace_android_vh_binder_special_task(
		obs_vh_binder_special_task, NULL);
err_free_proc:
	unregister_trace_android_vh_binder_free_proc(
		obs_vh_binder_free_proc, NULL);
err_rel_spec:
	unregister_trace_android_vh_binder_release_special_work(
		obs_vh_binder_release_special_work, NULL);
err_sel_spec:
	unregister_trace_android_vh_binder_select_special_worklist(
		obs_vh_binder_select_special_worklist, NULL);
err_has_proc:
	unregister_trace_android_vh_binder_has_proc_work_ilocked(
		obs_vh_binder_has_proc_work_ilocked, NULL);
err_has_spec:
	unregister_trace_android_vh_binder_has_special_work_ilocked(
		obs_vh_binder_has_special_work_ilocked, NULL);
err_list_add:
	unregister_trace_android_vh_binder_list_add_work(
		obs_vh_binder_list_add_work, NULL);
	tracepoint_synchronize_unregister();
	return ret;
}

int oplus_binder_sched_init(void)
{
	int ret = -ENOMEM;

	hash_init(obs_ux_ht);
	hash_init(obs_node_ht);
	hash_init(obs_thrnode_ht);
	hash_init(obs_txn_ht);
	hash_init(obs_sync_ht);
	hash_init(obs_inh_ht);
	hash_init(obs_obp_ht);
	obs_binder_procs = NULL;
	obs_binder_procs_lock = NULL;
	obs_fg_ops_registered = false;
	obs_ux_next = 0;
	obs_node_next = 0;
	obs_thrnode_next = 0;
	obs_txn_next = 0;
	obs_sync_next = 0;
	obs_inh_count = 0;
	atomic_set(&obs_ux_active, 0);
	atomic_set(&obs_thrnode_active, 0);
	atomic_set(&obs_txn_active, 0);
	atomic_set(&obs_sync_active, 0);
	atomic_set(&obs_inh_active, 0);
	WRITE_ONCE(obs_inh_shutting_down, false);
	memset(obs_insert_limit, 0, sizeof(obs_insert_limit));

	obs_ux_pool = kcalloc(OBS_UX_MAX, sizeof(*obs_ux_pool), GFP_KERNEL);
	obs_node_pool = kcalloc(OBS_NODE_MAX, sizeof(*obs_node_pool), GFP_KERNEL);
	obs_thrnode_pool = kcalloc(OBS_THRNODE_MAX, sizeof(*obs_thrnode_pool), GFP_KERNEL);
	obs_txn_pool = kcalloc(OBS_TXN_MAX, sizeof(*obs_txn_pool), GFP_KERNEL);
	obs_sync_pool = kcalloc(OBS_SYNC_MAX, sizeof(*obs_sync_pool), GFP_KERNEL);
	obs_inh_pool = kcalloc(OBS_INH_MAX, sizeof(*obs_inh_pool), GFP_KERNEL);
	if (!obs_ux_pool || !obs_node_pool || !obs_thrnode_pool ||
	    !obs_txn_pool || !obs_sync_pool || !obs_inh_pool)
		goto err_free;

	ret = marble_register_binder_fg_ops(&obs_binder_fg_ops);
	if (ret)
		goto err_free;
	obs_fg_ops_registered = true;

	ret = obs_sched_register_hooks();
	if (ret)
		goto err_free;
	return 0;

err_free:
	oplus_binder_sched_cleanup();
	return ret;
}

void oplus_binder_sched_unregister_hooks(void)
{
	WRITE_ONCE(obs_fg_list_enable, 0);
	unregister_trace_android_vh_binder_preset(
		obs_vh_binder_preset, NULL);
	unregister_trace_android_vh_binder_special_task(
		obs_vh_binder_special_task, NULL);
	tracepoint_synchronize_unregister();

	/* No new queues or foreground transactions. Drain live procs under
	 * binder_procs_lock; already unlinked procs must still reach the
	 * release hook before it can be unregistered. Never wait under a lock.
	 */
	obs_fg_splice_live_procs(true);
	wait_event(obs_obp_drained, !atomic_read(&obs_obp_count));

	unregister_trace_android_vh_binder_buffer_release(
		obs_vh_binder_buffer_release, NULL);
	unregister_trace_android_vh_binder_transaction_received(
		obs_vh_binder_txn_received, NULL);
	unregister_trace_android_vh_binder_restore_priority(
		obs_vh_binder_restore_priority, NULL);
	unregister_trace_android_vh_binder_set_priority(
		obs_vh_binder_set_priority, NULL);
	unregister_trace_android_vh_binder_proc_transaction_finish(
		obs_vh_binder_proc_txn_finish, NULL);
	unregister_trace_android_vh_binder_free_proc(
		obs_vh_binder_free_proc, NULL);
	unregister_trace_android_vh_binder_release_special_work(
		obs_vh_binder_release_special_work, NULL);
	unregister_trace_android_vh_binder_select_special_worklist(
		obs_vh_binder_select_special_worklist, NULL);
	unregister_trace_android_vh_binder_has_proc_work_ilocked(
		obs_vh_binder_has_proc_work_ilocked, NULL);
	unregister_trace_android_vh_binder_has_special_work_ilocked(
		obs_vh_binder_has_special_work_ilocked, NULL);
	unregister_trace_android_vh_binder_list_add_work(
		obs_vh_binder_list_add_work, NULL);
}

void oplus_binder_sched_cleanup(void)
{
	unsigned int i;

	WRITE_ONCE(obs_inh_shutting_down, true);
	cancel_delayed_work_sync(&obs_inh_reap_work);

	if (obs_fg_ops_registered) {
		marble_unregister_binder_fg_ops(&obs_binder_fg_ops);
		obs_fg_ops_registered = false;
	}

	if (obs_inh_pool) {
		for (i = 0; i < OBS_INH_MAX; i++) {
			struct obs_inh_entry *e = &obs_inh_pool[i];
			struct task_struct *t;

			if (!e->used)
				continue;
			rcu_read_lock();
			t = pid_task(e->pid_ref, PIDTYPE_PID);
			if (t && t->start_time == e->start_time)
				marble_sa_unset_inherit_ux(t, MSA_INH_BINDER_ASYNC);
			rcu_read_unlock();
			put_pid(e->pid_ref);
			e->pid_ref = NULL;
			e->used = false;
		}
		obs_inh_count = 0;
	}

	atomic_set(&obs_ux_active, 0);
	atomic_set(&obs_thrnode_active, 0);
	atomic_set(&obs_txn_active, 0);
	atomic_set(&obs_sync_active, 0);
	atomic_set(&obs_inh_active, 0);
	marble_sa_clear_all_binder_ux_flag();
	kfree(obs_inh_pool);
	obs_inh_pool = NULL;
	kfree(obs_sync_pool);
	obs_sync_pool = NULL;
	kfree(obs_txn_pool);
	obs_txn_pool = NULL;
	kfree(obs_thrnode_pool);
	obs_thrnode_pool = NULL;
	kfree(obs_node_pool);
	obs_node_pool = NULL;
	kfree(obs_ux_pool);
	obs_ux_pool = NULL;
}

void obs_sched_get_stats(struct obs_sched_stats *out)
{
	out->last_async_ux_hit = atomic64_read(&stat_last_async_ux_hit);
	out->async_after_pending_hit = atomic64_read(&stat_async_after_pending_hit);
	out->sync_insert_hit = atomic64_read(&stat_sync_insert_hit);
	out->random_task_boost = atomic64_read(&stat_random_task_boost);
	out->poll_idle_fallback = atomic64_read(&stat_poll_idle_fallback);
	out->fg_list_enqueued = atomic64_read(&stat_fg_list_enqueued);
	out->fg_list_selected = atomic64_read(&stat_fg_list_selected);
	out->inh_granted = atomic64_read(&stat_inh_granted);
	out->inh_released = atomic64_read(&stat_inh_released);
	out->inh_table_full = atomic64_read(&stat_inh_table_full);
}

module_param_named(binder_sched_enable, obs_sched_enable, uint, 0660);
module_param_named(binder_set_last_async_ux, obs_set_last_async_ux, uint, 0660);
module_param_named(binder_set_async_ux_after_pending,
		   obs_set_async_ux_after_pending, uint, 0660);
module_param_named(binder_unset_ux_match_t, obs_unset_ux_match_t, uint, 0660);
module_param_named(binder_sync_insert_queue, obs_sync_insert_queue, uint, 0660);
module_param_named(binder_fg_list_enable, obs_fg_list_enable, uint, 0660);
module_param_named(binder_fg_list_async_first, obs_fg_list_async_first, uint, 0660);
module_param_named(get_random_binder_task, obs_get_random_binder_task, uint, 0660);
module_param_named(g_desired_select_task_num, obs_desired_select_num, int, 0660);
module_param_named(select_more_tasks, obs_select_more_tasks, int, 0660);
module_param_named(binder_sched_debug, obs_sched_debug, ullong, 0660);
