// SPDX-License-Identifier: GPL-2.0-only
/*
 * Marble P1 dynamic UX inheritance & waiter ordering on mutex, rwsem, and futex.
 * Never acquires rq->__lock under lock wait_lock / hb->lock; all MVP refreshes
 * are deferred via per-CPU irq_work in marble_p1_walt.c.
 */
#include <linux/fs.h>
#include <linux/futex.h>
#include <linux/hash.h>
#include <linux/irq_work.h>
#include <linux/preempt.h>
#include <linux/workqueue.h>
#include <linux/marble_sa.h>
#include <linux/mutex.h>
#include <linux/pid_namespace.h>
#include <linux/plist.h>
#include <linux/rwsem.h>
#include <linux/sched/prio.h>
#include <linux/sched/rt.h>
#include <linux/sched/signal.h>
#include <linux/spinlock.h>
#include <trace/hooks/dtask.h>
#include <trace/hooks/fs.h>
#include <trace/hooks/futex.h>
#include <trace/hooks/rwsem.h>
#include "sa_internal.h"

/* Exact Linux 6.6.165 kernel/locking/rwsem.c layout */
enum marble_rwsem_waiter_type {
	MARBLE_RWSEM_WAITING_FOR_WRITE,
	MARBLE_RWSEM_WAITING_FOR_READ,
};

struct rwsem_waiter {
	struct list_head list;
	struct task_struct *task;
	enum marble_rwsem_waiter_type type;
	unsigned long timeout;
	bool handoff_set;
};

#define MARBLE_RWSEM_READER_OWNED	(1UL << 0)
#define MARBLE_RWSEM_FLAG_WAITERS	(1UL << 1)
#define MARBLE_OWNER_FLAG_MASK		(0x7UL)

/* Bounded lock->owner table so fastpath unlocks cannot leak UX inherit counts. */
#define SA_INH_BITS	8
#define SA_INH_WAYS	4
#define SA_INH_WAITERS	8

struct sa_inh_slot {
	const void *lock;
	struct pid *owner_pid;
	u64 owner_start;
	/* Waiter identity tags only (never dereferenced; paired within slowpath frame). */
	const struct task_struct *waiters[SA_INH_WAITERS];
	u8 max_prio;
	u8 min_depth;
	u8 type;
	bool used;
};

static DEFINE_RAW_SPINLOCK(sa_inh_lock);
static struct sa_inh_slot sa_inh_tbl[1U << SA_INH_BITS][SA_INH_WAYS];

#define SA_PUT_PID_RING_SIZE	4096U

static DEFINE_RAW_SPINLOCK(sa_put_pid_lock);
static struct pid *sa_put_pid_ring[SA_PUT_PID_RING_SIZE];
static unsigned int sa_put_pid_head;
static unsigned int sa_put_pid_tail;
static atomic64_t sa_put_pid_drops = ATOMIC64_INIT(0);

static void sa_put_pid_drain(void)
{
	struct pid *batch[32];
	unsigned long flags;
	unsigned int n, i;

	for (;;) {
		n = 0;
		raw_spin_lock_irqsave(&sa_put_pid_lock, flags);
		while (sa_put_pid_tail != sa_put_pid_head && n < ARRAY_SIZE(batch)) {
			batch[n++] = sa_put_pid_ring[sa_put_pid_tail % SA_PUT_PID_RING_SIZE];
			sa_put_pid_ring[sa_put_pid_tail % SA_PUT_PID_RING_SIZE] = NULL;
			sa_put_pid_tail++;
		}
		raw_spin_unlock_irqrestore(&sa_put_pid_lock, flags);
		if (!n)
			break;
		for (i = 0; i < n; i++)
			put_pid(batch[i]);
	}
}

static void sa_put_pid_work_fn(struct work_struct *work)
{
	u64 drops;

	sa_put_pid_drain();
	drops = atomic64_xchg(&sa_put_pid_drops, 0);
	if (unlikely(drops))
		pr_warn_ratelimited("sa_locking: deferred put_pid ring overflowed (%llu drops)\n",
				    drops);
}

static DECLARE_WORK(sa_put_pid_work, sa_put_pid_work_fn);

static void sa_put_pid_irq_fn(struct irq_work *work)
{
	queue_work(system_highpri_wq, &sa_put_pid_work);
}

static DEFINE_IRQ_WORK(sa_put_pid_irq_work, sa_put_pid_irq_fn);

/*
 * Never run final put_pid() -> free_pid() -> kmem_cache_free() (SLUB non-raw
 * spinlock_t / page-pool spinlock_t) while holding mutex/rwsem raw wait_lock.
 */
static void sa_put_pid_safe(struct pid *pid)
{
	unsigned long flags;
	bool queued = false;

	if (!pid)
		return;
	if (refcount_dec_not_one(&pid->count))
		return;
	if (!in_atomic() && !irqs_disabled()) {
		put_pid(pid);
		return;
	}

	raw_spin_lock_irqsave(&sa_put_pid_lock, flags);
	if (sa_put_pid_head - sa_put_pid_tail < SA_PUT_PID_RING_SIZE) {
		sa_put_pid_ring[sa_put_pid_head % SA_PUT_PID_RING_SIZE] = pid;
		sa_put_pid_head++;
		queued = true;
	}
	raw_spin_unlock_irqrestore(&sa_put_pid_lock, flags);

	if (likely(queued))
		irq_work_queue(&sa_put_pid_irq_work);
	else
		atomic64_inc(&sa_put_pid_drops);
}

static inline void sa_inh_add_waiter(struct sa_inh_slot *slot,
				     const struct task_struct *waiter)
{
	int k, empty = -1;

	for (k = 0; k < SA_INH_WAITERS; k++) {
		if (slot->waiters[k] == waiter)
			return;
		if (empty < 0 && !slot->waiters[k])
			empty = k;
	}
	if (empty >= 0)
		slot->waiters[empty] = waiter;
}

static inline bool sa_inh_remove_waiter(struct sa_inh_slot *slot,
					const struct task_struct *waiter,
					bool *still_waiting)
{
	bool matched = false, any = false;
	int k;

	for (k = 0; k < SA_INH_WAITERS; k++) {
		if (slot->waiters[k] == waiter) {
			slot->waiters[k] = NULL;
			matched = true;
		} else if (slot->waiters[k]) {
			any = true;
		}
	}
	*still_waiting = any;
	return matched;
}

static inline bool sa_inh_has_other_waiter(const struct sa_inh_slot *slot,
					   const struct task_struct *exclude)
{
	int k;

	for (k = 0; k < SA_INH_WAITERS; k++) {
		if (slot->waiters[k] && slot->waiters[k] != exclude)
			return true;
	}
	return false;
}

static inline bool sa_skip_compress_thread(struct task_struct *p)
{
	const struct walt_task_struct *wts = marble_sa_wts(p);

	return marble_sa_current(wts) &&
	       (READ_ONCE(wts->sa_im) & MSA_IM_COMPRESS_THREAD);
}

static inline struct task_struct *lock_owner_task(unsigned long raw)
{
	return (struct task_struct *)(raw & ~MARBLE_OWNER_FLAG_MASK);
}

static inline struct task_struct *sa_inh_current_owner(const void *lock,
						       enum msa_inherit_type type)
{
	unsigned long raw;

	if (type == MSA_INH_MUTEX) {
		raw = atomic_long_read(&((const struct mutex *)lock)->owner);
		return lock_owner_task(raw);
	}
	if (type == MSA_INH_RWSEM) {
		raw = atomic_long_read(&((const struct rw_semaphore *)lock)->owner);
		if (raw && !(raw & MARBLE_RWSEM_READER_OWNED))
			return lock_owner_task(raw);
	}
	return NULL;
}

static bool sa_inh_track_and_boost(const void *lock, struct task_struct *owner,
				   enum msa_inherit_type type, u8 prio, u8 depth)
{
	struct sa_inh_slot *bucket = sa_inh_tbl[hash_ptr(lock, SA_INH_BITS)];
	struct sa_inh_slot *free_slot = NULL;
	struct pid *owner_pid;
	unsigned long flags;
	int i;

	/* Caller holds rcu_read_lock(); get_task_pid() RCU-dereferences thread_pid safely. */
	owner_pid = get_task_pid(owner, PIDTYPE_PID);
	if (!owner_pid)
		return false;

	{
		struct pid *evict_pid = NULL;
		struct sa_inh_slot *orphan_slot = NULL;
		u64 evict_start = 0;
		bool same_lock = false;

		raw_spin_lock_irqsave(&sa_inh_lock, flags);
		for (i = 0; i < SA_INH_WAYS; i++) {
			if (bucket[i].used && bucket[i].lock == lock && bucket[i].type == type) {
				if (bucket[i].owner_pid == owner_pid &&
				    bucket[i].owner_start == owner->start_time) {
					bool upgraded = false;

					sa_inh_add_waiter(&bucket[i], current);
					if (prio > bucket[i].max_prio) {
						bucket[i].max_prio = prio;
						upgraded = true;
					}
					if (depth < bucket[i].min_depth) {
						bucket[i].min_depth = depth;
						upgraded = true;
					}
					if (upgraded)
						marble_sa_upgrade_inherit_ux(owner, type,
									     bucket[i].max_prio,
									     bucket[i].min_depth);
					raw_spin_unlock_irqrestore(&sa_inh_lock, flags);
					sa_put_pid_safe(owner_pid);
					return false;
				}
				evict_pid = bucket[i].owner_pid;
				evict_start = bucket[i].owner_start;
				free_slot = &bucket[i];
				same_lock = true;
				break;
			}
			if (!free_slot && !bucket[i].used)
				free_slot = &bucket[i];
			else if (!orphan_slot && bucket[i].used && !bucket[i].owner_pid)
				orphan_slot = &bucket[i];
		}
		if (!free_slot)
			free_slot = orphan_slot;
		if (!free_slot) {
			raw_spin_unlock_irqrestore(&sa_inh_lock, flags);
			sa_put_pid_safe(owner_pid);
			return false;
		}
		free_slot->used = true;
		free_slot->lock = lock;
		free_slot->owner_pid = owner_pid;
		free_slot->owner_start = owner->start_time;
		if (same_lock) {
			bool dummy;

			sa_inh_remove_waiter(free_slot, owner, &dummy);
			sa_inh_add_waiter(free_slot, current);
			if (prio > free_slot->max_prio)
				free_slot->max_prio = prio;
			if (depth < free_slot->min_depth)
				free_slot->min_depth = depth;
		} else {
			memset(free_slot->waiters, 0, sizeof(free_slot->waiters));
			free_slot->waiters[0] = current;
			free_slot->max_prio = prio;
			free_slot->min_depth = depth;
		}
		free_slot->type = (u8)type;
		if (evict_pid) {
			struct task_struct *old_owner = pid_task(evict_pid, PIDTYPE_PID);

			if (old_owner && old_owner->start_time == evict_start)
				marble_sa_unset_inherit_ux(old_owner, type);
		}
		marble_sa_set_inherit_ux(owner, type, free_slot->max_prio,
					 free_slot->min_depth);
		raw_spin_unlock_irqrestore(&sa_inh_lock, flags);

		if (evict_pid)
			sa_put_pid_safe(evict_pid);
	}

	return true;
}

static void sa_inh_release(const void *lock, enum msa_inherit_type type,
			   struct task_struct *hint_owner, bool is_unlock)
{
	struct sa_inh_slot *bucket = sa_inh_tbl[hash_ptr(lock, SA_INH_BITS)];
	unsigned long flags;
	struct pid *owner_pid = NULL;
	struct pid *hint_pid;
	struct task_struct *rehome_owner = NULL;
	u8 rehome_prio = 0, rehome_depth = 0;
	u64 start = 0;
	bool found = false;
	int i;

	rcu_read_lock();
	hint_pid = hint_owner ? rcu_dereference(hint_owner->thread_pid) : NULL;
	raw_spin_lock_irqsave(&sa_inh_lock, flags);
	for (i = 0; i < SA_INH_WAYS; i++) {
		bool still_waiting = false;

		if (!bucket[i].used || bucket[i].lock != lock || bucket[i].type != type)
			continue;
		if (is_unlock) {
			struct task_struct *new_owner;
			struct pid *new_pid = NULL;

			if (hint_owner && bucket[i].owner_pid &&
			    (bucket[i].owner_pid != hint_pid ||
			     bucket[i].owner_start != hint_owner->start_time))
				continue;
			owner_pid = bucket[i].owner_pid;
			start = bucket[i].owner_start;
			found = owner_pid != NULL;

			new_owner = READ_ONCE(marble_sa.enabled) ?
				    sa_inh_current_owner(lock, type) : NULL;
			if (new_owner && new_owner != hint_owner &&
			    pid_alive(new_owner) &&
			    sa_inh_has_other_waiter(&bucket[i], new_owner))
				new_pid = get_task_pid(new_owner, PIDTYPE_PID);
			if (new_pid) {
				bool dummy;

				sa_inh_remove_waiter(&bucket[i], new_owner, &dummy);
				bucket[i].owner_pid = new_pid;
				bucket[i].owner_start = new_owner->start_time;
				rehome_owner = new_owner;
				rehome_prio = bucket[i].max_prio;
				rehome_depth = bucket[i].min_depth;
				break;
			}
		} else {
			if (!sa_inh_remove_waiter(&bucket[i], current,
						  &still_waiting) ||
			    still_waiting)
				break;
			owner_pid = bucket[i].owner_pid;
			start = bucket[i].owner_start;
			found = true;
		}
		bucket[i].used = false;
		bucket[i].lock = NULL;
		bucket[i].owner_pid = NULL;
		bucket[i].max_prio = 0;
		bucket[i].min_depth = 0;
		memset(bucket[i].waiters, 0, sizeof(bucket[i].waiters));
		break;
	}
	if (found && owner_pid) {
		if (hint_owner && hint_pid == owner_pid &&
		    hint_owner->start_time == start) {
			marble_sa_unset_inherit_ux(hint_owner, type);
		} else {
			struct task_struct *t = pid_task(owner_pid, PIDTYPE_PID);

			if (t && t->start_time == start)
				marble_sa_unset_inherit_ux(t, type);
		}
	}
	if (rehome_owner)
		marble_sa_set_inherit_ux(rehome_owner, type,
					 rehome_prio, rehome_depth);
	raw_spin_unlock_irqrestore(&sa_inh_lock, flags);
	rcu_read_unlock();

	if (found && owner_pid)
		sa_put_pid_safe(owner_pid);
}

static void sa_mutex_wait_start(void *unused, struct mutex *lock)
{
	struct task_struct *owner;
	unsigned long raw;
	int prio;
	u8 depth;

	if (!lock || !READ_ONCE(marble_sa.enabled) || sa_skip_compress_thread(current))
		return;
	prio = marble_sa_ux_prio(current);
	if (prio < 0)
		return;
	depth = marble_sa_inherit_depth(current);
	if (depth >= MSA_INH_DEPTH_MAX)
		return;

	rcu_read_lock();
	raw = atomic_long_read(&lock->owner);
	owner = lock_owner_task(raw);
	if (owner && owner != current && pid_alive(owner))
		sa_inh_track_and_boost(lock, owner, MSA_INH_MUTEX, (u8)prio, depth);
	rcu_read_unlock();
}

static void sa_mutex_wait_finish(void *unused, struct mutex *lock)
{
	if (lock)
		sa_inh_release(lock, MSA_INH_MUTEX, NULL, false);
}

static void sa_mutex_unlock_slowpath(void *unused, struct mutex *lock)
{
	if (lock)
		sa_inh_release(lock, MSA_INH_MUTEX, current, true);
}

static void sa_alter_rwsem_list_add(void *unused, struct rwsem_waiter *waiter,
				    struct rw_semaphore *sem, bool *already_on_list)
{
	struct rwsem_waiter *pos;
	int wprio;

	if (!waiter || !sem || !waiter->task || *already_on_list ||
	    !READ_ONCE(marble_sa.enabled) || sa_skip_compress_thread(waiter->task))
		return;
	wprio = marble_sa_ux_prio(waiter->task);
	if (wprio < 0)
		return;

	if (list_empty(&sem->wait_list))
		return;

	list_for_each_entry(pos, &sem->wait_list, list) {
		/* Never jump ahead of rwsem_first_waiter(sem) (preserves handoff/wake invariants). */
		if (pos == list_first_entry(&sem->wait_list, struct rwsem_waiter, list))
			continue;
		/* Never jump a UX reader ahead of a waiting writer (prevents starvation). */
		if (waiter->type == MARBLE_RWSEM_WAITING_FOR_READ &&
		    pos->type == MARBLE_RWSEM_WAITING_FOR_WRITE)
			return;
		if (pos->handoff_set)
			continue;
		if (!pos->task || marble_sa_ux_prio(pos->task) < wprio) {
			list_add(&waiter->list, pos->list.prev);
			*already_on_list = true;
			return;
		}
	}
}

static void sa_rwsem_wait_inherit(struct rw_semaphore *sem)
{
	struct task_struct *owner;
	unsigned long raw;
	int prio;
	u8 depth;

	if (!sem || !READ_ONCE(marble_sa.enabled) || sa_skip_compress_thread(current))
		return;
	prio = marble_sa_ux_prio(current);
	if (prio < 0)
		return;
	depth = marble_sa_inherit_depth(current);
	if (depth >= MSA_INH_DEPTH_MAX)
		return;

	rcu_read_lock();
	raw = atomic_long_read(&sem->owner);
	if (raw && !(raw & MARBLE_RWSEM_READER_OWNED)) {
		owner = lock_owner_task(raw);
		if (owner && owner != current && pid_alive(owner))
			sa_inh_track_and_boost(sem, owner, MSA_INH_RWSEM, (u8)prio, depth);
	}
	rcu_read_unlock();
}

static void sa_rwsem_read_wait_start(void *unused, struct rw_semaphore *sem)
{
	sa_rwsem_wait_inherit(sem);
}

static void sa_rwsem_write_wait_start(void *unused, struct rw_semaphore *sem)
{
	sa_rwsem_wait_inherit(sem);
}

static void sa_rwsem_wait_finish(void *unused, struct rw_semaphore *sem)
{
	if (sem)
		sa_inh_release(sem, MSA_INH_RWSEM, NULL, false);
}

/*
 * android_vh_rwsem_write_finished fires BEFORE __up_write() / __downgrade_write()
 * clears sem->owner. Drop current's UX boost immediately, but keep waiter
 * metadata staged (owner_pid == NULL) when RWSEM_FLAG_WAITERS is set so
 * rwsem_wake_finish can still rehome UX onto an optimistic writer spinner.
 */
static void sa_rwsem_write_finished(void *unused, struct rw_semaphore *sem)
{
	struct sa_inh_slot *bucket;
	struct pid *owner_pid = NULL, *cur_pid;
	unsigned long flags;
	int i;

	if (!sem)
		return;
	if (!(atomic_long_read(&sem->count) & MARBLE_RWSEM_FLAG_WAITERS)) {
		sa_inh_release(sem, MSA_INH_RWSEM, current, true);
		return;
	}
	bucket = sa_inh_tbl[hash_ptr(sem, SA_INH_BITS)];
	rcu_read_lock();
	cur_pid = rcu_dereference(current->thread_pid);
	raw_spin_lock_irqsave(&sa_inh_lock, flags);
	for (i = 0; i < SA_INH_WAYS; i++) {
		if (!bucket[i].used || bucket[i].lock != sem ||
		    bucket[i].type != MSA_INH_RWSEM)
			continue;
		if (bucket[i].owner_pid != cur_pid ||
		    bucket[i].owner_start != current->start_time)
			continue;
		owner_pid = bucket[i].owner_pid;
		bucket[i].owner_pid = NULL;
		bucket[i].owner_start = 0;
		if (!READ_ONCE(marble_sa.enabled) ||
		    !sa_inh_has_other_waiter(&bucket[i], NULL)) {
			bucket[i].used = false;
			bucket[i].lock = NULL;
			bucket[i].max_prio = 0;
			bucket[i].min_depth = 0;
			memset(bucket[i].waiters, 0, sizeof(bucket[i].waiters));
		}
		break;
	}
	if (owner_pid)
		marble_sa_unset_inherit_ux(current, MSA_INH_RWSEM);
	raw_spin_unlock_irqrestore(&sa_inh_lock, flags);
	rcu_read_unlock();
	if (owner_pid)
		sa_put_pid_safe(owner_pid);
}

static void sa_rwsem_release_inherit(void *unused, struct rw_semaphore *sem)
{
	if (sem)
		sa_inh_release(sem, MSA_INH_RWSEM, current, true);
}

static void sa_alter_futex_plist_add(void *unused, struct plist_node *node,
				     struct plist_head *head, bool *already_on_hb)
{
	int prio;

	if (!node || !head || *already_on_hb || !READ_ONCE(marble_sa.enabled) ||
	    sa_skip_compress_thread(current))
		return;
	/* Never reorder real RT waiters (0..MAX_RT_PRIO-1); order CFS into UX > normal. */
	if (current->prio < MAX_RT_PRIO)
		return;
	prio = marble_sa_ux_prio(current);
	if (prio >= 0)
		node->prio = MAX_RT_PRIO + (int)MSA_PRIO_MAX -
			     min(prio, (int)MSA_PRIO_MAX);
	else
		node->prio = MAX_RT_PRIO + (int)MSA_PRIO_MAX + 1;
	plist_add(node, head);
	*already_on_hb = true;
}

static void sa_f2fs_improve_priority(void *unused, struct task_struct *p,
				     int *saved_prio, bool *skip)
{
	u8 prio, depth;

	if (!p || !skip || !READ_ONCE(marble_sa.enabled) ||
	    sa_skip_compress_thread(current))
		return;
	if (rt_task(current)) {
		prio = MSA_PRIO_MAX;
		depth = 0;
	} else {
		int cur_prio = marble_sa_ux_prio(current);

		if (cur_prio < 0)
			return;
		depth = marble_sa_inherit_depth(current);
		if (depth >= MSA_INH_DEPTH_MAX)
			return;
		prio = (u8)min_t(unsigned int, cur_prio, MSA_PRIO_MAX);
	}
	/*
	 * Refcounted MSA_INH_IO boost on f2fs_issue_ckpt kthread. Only mark
	 * *skip = true (prio_changed) when the refcount actually incremented
	 * and marble_sa_normal(p) holds so improve/restore stay 1:1 balanced.
	 */
	if (!marble_sa_try_inc_io_inherit(p, prio, depth))
		return;
	if (!marble_sa_normal(p)) {
		marble_sa_unset_inherit_ux(p, MSA_INH_IO);
		return;
	}
	if (p != current)
		marble_walt_sa_refresh_deferred(p);
	if (saved_prio)
		*saved_prio = 0;
	*skip = true;
}

static void sa_f2fs_restore_priority(void *unused, struct task_struct *p,
				     int saved_prio)
{
	(void)saved_prio;
	if (p)
		marble_sa_unset_inherit_ux(p, MSA_INH_IO);
}

int sa_locking_init(void)
{
	unsigned long flags;
	int ret;

	raw_spin_lock_irqsave(&sa_inh_lock, flags);
	memset(sa_inh_tbl, 0, sizeof(sa_inh_tbl));
	raw_spin_unlock_irqrestore(&sa_inh_lock, flags);

	ret = register_trace_android_vh_mutex_wait_start(sa_mutex_wait_start, NULL);
	if (ret)
		return ret;
	ret = register_trace_android_vh_mutex_wait_finish(sa_mutex_wait_finish, NULL);
	if (ret)
		goto err_m_wf;
	ret = register_trace_android_vh_mutex_unlock_slowpath_bf_wakeq(sa_mutex_unlock_slowpath, NULL);
	if (ret)
		goto err_m_unlock;
	ret = register_trace_android_vh_alter_rwsem_list_add(sa_alter_rwsem_list_add, NULL);
	if (ret)
		goto err_rw_list;
	ret = register_trace_android_vh_rwsem_read_wait_start(sa_rwsem_read_wait_start, NULL);
	if (ret)
		goto err_rw_r;
	ret = register_trace_android_vh_rwsem_read_wait_finish(sa_rwsem_wait_finish, NULL);
	if (ret)
		goto err_rw_rf;
	ret = register_trace_android_vh_rwsem_write_wait_start(sa_rwsem_write_wait_start, NULL);
	if (ret)
		goto err_rw_w;
	ret = register_trace_android_vh_rwsem_write_wait_finish(sa_rwsem_wait_finish, NULL);
	if (ret)
		goto err_rw_wfin;
	ret = register_trace_android_vh_rwsem_write_finished(sa_rwsem_write_finished, NULL);
	if (ret)
		goto err_rw_wf;
	ret = register_trace_android_vh_rwsem_downgrade_wake_finish(sa_rwsem_release_inherit, NULL);
	if (ret)
		goto err_rw_dg;
	ret = register_trace_android_vh_rwsem_wake_finish(sa_rwsem_release_inherit, NULL);
	if (ret)
		goto err_rw_wk;
	ret = register_trace_android_vh_alter_futex_plist_add(sa_alter_futex_plist_add, NULL);
	if (ret)
		goto err_f_plist;
	ret = register_trace_android_vh_f2fs_improve_priority(sa_f2fs_improve_priority, NULL);
	if (ret)
		goto err_f2fs_imp;
	ret = register_trace_android_vh_f2fs_restore_priority(sa_f2fs_restore_priority, NULL);
	if (ret)
		goto err_f2fs_rest;
	return 0;

err_f2fs_rest:
	unregister_trace_android_vh_f2fs_improve_priority(sa_f2fs_improve_priority, NULL);
err_f2fs_imp:
	unregister_trace_android_vh_alter_futex_plist_add(sa_alter_futex_plist_add, NULL);
err_f_plist:
	unregister_trace_android_vh_rwsem_wake_finish(sa_rwsem_release_inherit, NULL);
err_rw_wk:
	unregister_trace_android_vh_rwsem_downgrade_wake_finish(sa_rwsem_release_inherit, NULL);
err_rw_dg:
	unregister_trace_android_vh_rwsem_write_finished(sa_rwsem_write_finished, NULL);
err_rw_wf:
	unregister_trace_android_vh_rwsem_write_wait_finish(sa_rwsem_wait_finish, NULL);
err_rw_wfin:
	unregister_trace_android_vh_rwsem_write_wait_start(sa_rwsem_write_wait_start, NULL);
err_rw_w:
	unregister_trace_android_vh_rwsem_read_wait_finish(sa_rwsem_wait_finish, NULL);
err_rw_rf:
	unregister_trace_android_vh_rwsem_read_wait_start(sa_rwsem_read_wait_start, NULL);
err_rw_r:
	unregister_trace_android_vh_alter_rwsem_list_add(sa_alter_rwsem_list_add, NULL);
err_rw_list:
	unregister_trace_android_vh_mutex_unlock_slowpath_bf_wakeq(sa_mutex_unlock_slowpath, NULL);
err_m_unlock:
	unregister_trace_android_vh_mutex_wait_finish(sa_mutex_wait_finish, NULL);
err_m_wf:
	unregister_trace_android_vh_mutex_wait_start(sa_mutex_wait_start, NULL);
	tracepoint_synchronize_unregister();
	irq_work_sync(&sa_put_pid_irq_work);
	cancel_work_sync(&sa_put_pid_work);
	sa_put_pid_drain();
	return ret;
}

void sa_locking_exit(void)
{
	struct pid *batch[32];
	unsigned int n_put, b, w;
	unsigned long flags;

	unregister_trace_android_vh_f2fs_restore_priority(sa_f2fs_restore_priority, NULL);
	unregister_trace_android_vh_f2fs_improve_priority(sa_f2fs_improve_priority, NULL);
	unregister_trace_android_vh_alter_futex_plist_add(sa_alter_futex_plist_add, NULL);
	unregister_trace_android_vh_rwsem_wake_finish(sa_rwsem_release_inherit, NULL);
	unregister_trace_android_vh_rwsem_downgrade_wake_finish(sa_rwsem_release_inherit, NULL);
	unregister_trace_android_vh_rwsem_write_finished(sa_rwsem_write_finished, NULL);
	unregister_trace_android_vh_rwsem_write_wait_finish(sa_rwsem_wait_finish, NULL);
	unregister_trace_android_vh_rwsem_write_wait_start(sa_rwsem_write_wait_start, NULL);
	unregister_trace_android_vh_rwsem_read_wait_finish(sa_rwsem_wait_finish, NULL);
	unregister_trace_android_vh_rwsem_read_wait_start(sa_rwsem_read_wait_start, NULL);
	unregister_trace_android_vh_alter_rwsem_list_add(sa_alter_rwsem_list_add, NULL);
	unregister_trace_android_vh_mutex_unlock_slowpath_bf_wakeq(sa_mutex_unlock_slowpath, NULL);
	unregister_trace_android_vh_mutex_wait_finish(sa_mutex_wait_finish, NULL);
	unregister_trace_android_vh_mutex_wait_start(sa_mutex_wait_start, NULL);
	tracepoint_synchronize_unregister();
	irq_work_sync(&sa_put_pid_irq_work);
	cancel_work_sync(&sa_put_pid_work);
	sa_put_pid_drain();

	for (b = 0; b < (1U << SA_INH_BITS); ) {
		n_put = 0;
		raw_spin_lock_irqsave(&sa_inh_lock, flags);
		for (; b < (1U << SA_INH_BITS) && n_put <= ARRAY_SIZE(batch) - SA_INH_WAYS; b++) {
			for (w = 0; w < SA_INH_WAYS; w++) {
				if (sa_inh_tbl[b][w].used && sa_inh_tbl[b][w].owner_pid)
					batch[n_put++] = sa_inh_tbl[b][w].owner_pid;
				memset(&sa_inh_tbl[b][w], 0, sizeof(sa_inh_tbl[b][w]));
			}
		}
		raw_spin_unlock_irqrestore(&sa_inh_lock, flags);
		while (n_put-- > 0)
			put_pid(batch[n_put]);
	}
}
