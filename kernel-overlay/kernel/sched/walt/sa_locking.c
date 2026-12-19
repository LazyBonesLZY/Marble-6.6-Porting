// SPDX-License-Identifier: GPL-2.0-only
/*
 * Marble P1 dynamic UX inheritance & waiter ordering on mutex, rwsem, and futex.
 * Never acquires rq->__lock under lock wait_lock / hb->lock; all MVP refreshes
 * are deferred via per-CPU irq_work in marble_p1_walt.c.
 */
#include <linux/futex.h>
#include <linux/marble_sa.h>
#include <linux/mutex.h>
#include <linux/plist.h>
#include <linux/rwsem.h>
#include <linux/sched/signal.h>
#include <linux/uaccess.h>
#include <trace/hooks/dtask.h>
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
#define MARBLE_OWNER_FLAG_MASK		(0x7UL)
#define MARBLE_FUTEX_THREAD_INFO_MAGIC	0xdead0002U

static inline struct task_struct *lock_owner_task(unsigned long raw)
{
	return (struct task_struct *)(raw & ~MARBLE_OWNER_FLAG_MASK);
}

static void sa_mutex_wait_start(void *unused, struct mutex *lock)
{
	struct task_struct *owner;
	unsigned long raw;
	int prio;
	u8 depth;

	if (!lock || !READ_ONCE(marble_sa.enabled))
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
		marble_sa_set_inherit_ux(owner, MSA_INH_MUTEX, (u8)prio, depth);
	rcu_read_unlock();
}

static void sa_mutex_unlock_slowpath(void *unused, struct mutex *lock)
{
	if (marble_sa_is_inherited(current))
		marble_sa_unset_inherit_ux(current, MSA_INH_MUTEX);
}

static void sa_alter_rwsem_list_add(void *unused, struct rwsem_waiter *waiter,
				    struct rw_semaphore *sem, bool *already_on_list)
{
	struct rwsem_waiter *pos;
	int wprio;

	if (!waiter || !sem || !waiter->task || *already_on_list ||
	    !READ_ONCE(marble_sa.enabled))
		return;
	wprio = marble_sa_ux_prio(waiter->task);
	if (wprio < 0)
		return;

	list_for_each_entry(pos, &sem->wait_list, list) {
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

	if (!sem || !READ_ONCE(marble_sa.enabled))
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
			marble_sa_set_inherit_ux(owner, MSA_INH_RWSEM, (u8)prio, depth);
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

static void sa_rwsem_release_inherit(void *unused, struct rw_semaphore *sem)
{
	if (marble_sa_is_inherited(current))
		marble_sa_unset_inherit_ux(current, MSA_INH_RWSEM);
}

static void sa_do_futex(void *unused, int cmd, unsigned int *flags, u32 __user *uaddr2)
{
	struct task_struct *owner;
	pid_t tid;
	u32 val;
	int prio;
	u8 depth;

	if (!uaddr2 || !READ_ONCE(marble_sa.enabled))
		return;
	if (cmd != FUTEX_WAIT && cmd != FUTEX_WAIT_BITSET)
		return;
	prio = marble_sa_ux_prio(current);
	if (prio < 0)
		return;
	depth = marble_sa_inherit_depth(current);
	if (depth >= MSA_INH_DEPTH_MAX)
		return;
	if (copy_from_user_nofault(&val, uaddr2, sizeof(val)))
		return;
	/* Do not collide with marble_task_info.c THREAD_INFO query magic. */
	if ((val & 0xffff0002U) == MARBLE_FUTEX_THREAD_INFO_MAGIC)
		return;
	tid = (pid_t)(val & FUTEX_TID_MASK);
	if (tid <= 0 || tid == task_pid_vnr(current))
		return;

	rcu_read_lock();
	owner = find_task_by_vpid(tid);
	if (owner && owner != current && pid_alive(owner) &&
	    same_thread_group(owner, current))
		marble_sa_set_inherit_ux(owner, MSA_INH_FUTEX, (u8)prio, depth);
	rcu_read_unlock();
}

static void sa_alter_futex_plist_add(void *unused, struct plist_node *node,
				     struct plist_head *head, bool *already_on_hb)
{
	int prio, target;

	if (!node || !head || *already_on_hb || !READ_ONCE(marble_sa.enabled))
		return;
	prio = marble_sa_ux_prio(current);
	if (prio < 0)
		return;
	target = MAX_RT_PRIO - 1 - min(prio, (int)MSA_PRIO_MAX);
	if (target < node->prio)
		node->prio = target;
	plist_add(node, head);
	*already_on_hb = true;
}

static void sa_futex_wake_up_q_finish(void *unused, int nr_wake, int target_nr)
{
	if (nr_wake > 0 && marble_sa_is_inherited(current))
		marble_sa_unset_inherit_ux(current, MSA_INH_FUTEX);
}

int sa_locking_init(void)
{
	int ret;

	ret = register_trace_android_vh_mutex_wait_start(sa_mutex_wait_start, NULL);
	if (ret)
		return ret;
	ret = register_trace_android_vh_mutex_unlock_slowpath(sa_mutex_unlock_slowpath, NULL);
	if (ret)
		goto err_m_unlock;
	ret = register_trace_android_vh_alter_rwsem_list_add(sa_alter_rwsem_list_add, NULL);
	if (ret)
		goto err_rw_list;
	ret = register_trace_android_vh_rwsem_read_wait_start(sa_rwsem_read_wait_start, NULL);
	if (ret)
		goto err_rw_r;
	ret = register_trace_android_vh_rwsem_write_wait_start(sa_rwsem_write_wait_start, NULL);
	if (ret)
		goto err_rw_w;
	ret = register_trace_android_vh_rwsem_write_finished(sa_rwsem_release_inherit, NULL);
	if (ret)
		goto err_rw_wf;
	ret = register_trace_android_vh_rwsem_downgrade_wake_finish(sa_rwsem_release_inherit, NULL);
	if (ret)
		goto err_rw_dg;
	ret = register_trace_android_vh_rwsem_wake_finish(sa_rwsem_release_inherit, NULL);
	if (ret)
		goto err_rw_wk;
	ret = register_trace_android_vh_do_futex(sa_do_futex, NULL);
	if (ret)
		goto err_f_do;
	ret = register_trace_android_vh_alter_futex_plist_add(sa_alter_futex_plist_add, NULL);
	if (ret)
		goto err_f_plist;
	ret = register_trace_android_vh_futex_wake_up_q_finish(sa_futex_wake_up_q_finish, NULL);
	if (ret)
		goto err_f_wake;
	return 0;

err_f_wake:
	unregister_trace_android_vh_alter_futex_plist_add(sa_alter_futex_plist_add, NULL);
err_f_plist:
	unregister_trace_android_vh_do_futex(sa_do_futex, NULL);
err_f_do:
	unregister_trace_android_vh_rwsem_wake_finish(sa_rwsem_release_inherit, NULL);
err_rw_wk:
	unregister_trace_android_vh_rwsem_downgrade_wake_finish(sa_rwsem_release_inherit, NULL);
err_rw_dg:
	unregister_trace_android_vh_rwsem_write_finished(sa_rwsem_release_inherit, NULL);
err_rw_wf:
	unregister_trace_android_vh_rwsem_write_wait_start(sa_rwsem_write_wait_start, NULL);
err_rw_w:
	unregister_trace_android_vh_rwsem_read_wait_start(sa_rwsem_read_wait_start, NULL);
err_rw_r:
	unregister_trace_android_vh_alter_rwsem_list_add(sa_alter_rwsem_list_add, NULL);
err_rw_list:
	unregister_trace_android_vh_mutex_unlock_slowpath(sa_mutex_unlock_slowpath, NULL);
err_m_unlock:
	unregister_trace_android_vh_mutex_wait_start(sa_mutex_wait_start, NULL);
	tracepoint_synchronize_unregister();
	return ret;
}

void sa_locking_exit(void)
{
	unregister_trace_android_vh_futex_wake_up_q_finish(sa_futex_wake_up_q_finish, NULL);
	unregister_trace_android_vh_alter_futex_plist_add(sa_alter_futex_plist_add, NULL);
	unregister_trace_android_vh_do_futex(sa_do_futex, NULL);
	unregister_trace_android_vh_rwsem_wake_finish(sa_rwsem_release_inherit, NULL);
	unregister_trace_android_vh_rwsem_downgrade_wake_finish(sa_rwsem_release_inherit, NULL);
	unregister_trace_android_vh_rwsem_write_finished(sa_rwsem_release_inherit, NULL);
	unregister_trace_android_vh_rwsem_write_wait_start(sa_rwsem_write_wait_start, NULL);
	unregister_trace_android_vh_rwsem_read_wait_start(sa_rwsem_read_wait_start, NULL);
	unregister_trace_android_vh_alter_rwsem_list_add(sa_alter_rwsem_list_add, NULL);
	unregister_trace_android_vh_mutex_unlock_slowpath(sa_mutex_unlock_slowpath, NULL);
	unregister_trace_android_vh_mutex_wait_start(sa_mutex_wait_start, NULL);
	tracepoint_synchronize_unregister();
}
