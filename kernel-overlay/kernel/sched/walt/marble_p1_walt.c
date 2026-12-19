// SPDX-License-Identifier: GPL-2.0-only
/*
 * Marble P1 WALT host bridge:
 * - Unload-safe RCU hook registries for frame_boost, cpufreq_bouncing,
 *   task_overload, and sa_ddl.
 * - Lockless per-CPU irq_work deferred MVP refresh (prevents ABBA deadlocks
 *   when called from mutex/rwsem/futex wait_lock or binder locks).
 * - Atomic dynamic UX inheritance, preferred cluster, abnormal flag helpers.
 * - Per-rq deadline (sa_ddl) queue under rq->__lock.
 */
#include <linux/irq_work.h>
#include <linux/marble_sa.h>
#include <linux/rcupdate.h>
#include <linux/sched/signal.h>
#include <linux/sched/task.h>
#include "walt.h"

const struct marble_fbg_ops __rcu *walt_fbg_ops;
const struct marble_cb_ops __rcu *walt_cb_ops;
const struct marble_overload_ops __rcu *walt_overload_ops;
const struct marble_ddl_ops __rcu *walt_ddl_ops;
const struct marble_yield_ops __rcu *walt_yield_ops;
const struct marble_eas_ops __rcu *walt_eas_ops;

static DEFINE_MUTEX(walt_ops_reg_lock);

int walt_register_fbg_ops(const struct marble_fbg_ops *ops)
{
	int ret = 0;

	if (!ops)
		return -EINVAL;
	mutex_lock(&walt_ops_reg_lock);
	if (rcu_dereference_protected(walt_fbg_ops, lockdep_is_held(&walt_ops_reg_lock)))
		ret = -EBUSY;
	else
		rcu_assign_pointer(walt_fbg_ops, ops);
	mutex_unlock(&walt_ops_reg_lock);
	return ret;
}
EXPORT_SYMBOL_GPL(walt_register_fbg_ops);

void walt_unregister_fbg_ops(const struct marble_fbg_ops *ops)
{
	mutex_lock(&walt_ops_reg_lock);
	if (rcu_dereference_protected(walt_fbg_ops, lockdep_is_held(&walt_ops_reg_lock)) == ops)
		RCU_INIT_POINTER(walt_fbg_ops, NULL);
	mutex_unlock(&walt_ops_reg_lock);
	synchronize_rcu();
}
EXPORT_SYMBOL_GPL(walt_unregister_fbg_ops);

void walt_fbg_kick_cpu(int cpu, unsigned int walt_flags)
{
	if (unlikely(READ_ONCE(walt_disabled) || cpu < 0 || cpu >= nr_cpu_ids))
		return;
	rcu_read_lock_sched();
	if (cpu_online(cpu))
		waltgov_run_callback(cpu_rq(cpu), walt_flags | WALT_CPUFREQ_FBG_BIT);
	rcu_read_unlock_sched();
}
EXPORT_SYMBOL_GPL(walt_fbg_kick_cpu);

int walt_register_cb_ops(const struct marble_cb_ops *ops)
{
	int ret = 0;

	if (!ops)
		return -EINVAL;
	mutex_lock(&walt_ops_reg_lock);
	if (rcu_dereference_protected(walt_cb_ops, lockdep_is_held(&walt_ops_reg_lock)))
		ret = -EBUSY;
	else
		rcu_assign_pointer(walt_cb_ops, ops);
	mutex_unlock(&walt_ops_reg_lock);
	return ret;
}
EXPORT_SYMBOL_GPL(walt_register_cb_ops);

void walt_unregister_cb_ops(const struct marble_cb_ops *ops)
{
	mutex_lock(&walt_ops_reg_lock);
	if (rcu_dereference_protected(walt_cb_ops, lockdep_is_held(&walt_ops_reg_lock)) == ops)
		RCU_INIT_POINTER(walt_cb_ops, NULL);
	mutex_unlock(&walt_ops_reg_lock);
	synchronize_rcu();
}
EXPORT_SYMBOL_GPL(walt_unregister_cb_ops);

int walt_register_overload_ops(const struct marble_overload_ops *ops)
{
	int ret = 0;

	if (!ops)
		return -EINVAL;
	mutex_lock(&walt_ops_reg_lock);
	if (rcu_dereference_protected(walt_overload_ops, lockdep_is_held(&walt_ops_reg_lock)))
		ret = -EBUSY;
	else
		rcu_assign_pointer(walt_overload_ops, ops);
	mutex_unlock(&walt_ops_reg_lock);
	return ret;
}
EXPORT_SYMBOL_GPL(walt_register_overload_ops);

void walt_unregister_overload_ops(const struct marble_overload_ops *ops)
{
	mutex_lock(&walt_ops_reg_lock);
	if (rcu_dereference_protected(walt_overload_ops, lockdep_is_held(&walt_ops_reg_lock)) == ops)
		RCU_INIT_POINTER(walt_overload_ops, NULL);
	mutex_unlock(&walt_ops_reg_lock);
	synchronize_rcu();
}
EXPORT_SYMBOL_GPL(walt_unregister_overload_ops);

int walt_register_ddl_ops(const struct marble_ddl_ops *ops)
{
	int ret = 0;

	if (!ops)
		return -EINVAL;
	mutex_lock(&walt_ops_reg_lock);
	if (rcu_dereference_protected(walt_ddl_ops, lockdep_is_held(&walt_ops_reg_lock)))
		ret = -EBUSY;
	else
		rcu_assign_pointer(walt_ddl_ops, ops);
	mutex_unlock(&walt_ops_reg_lock);
	return ret;
}
EXPORT_SYMBOL_GPL(walt_register_ddl_ops);

void walt_unregister_ddl_ops(const struct marble_ddl_ops *ops)
{
	mutex_lock(&walt_ops_reg_lock);
	if (rcu_dereference_protected(walt_ddl_ops, lockdep_is_held(&walt_ops_reg_lock)) == ops)
		RCU_INIT_POINTER(walt_ddl_ops, NULL);
	mutex_unlock(&walt_ops_reg_lock);
	synchronize_rcu();
}
EXPORT_SYMBOL_GPL(walt_unregister_ddl_ops);

int walt_register_yield_ops(const struct marble_yield_ops *ops)
{
	int ret = 0;

	if (!ops)
		return -EINVAL;
	mutex_lock(&walt_ops_reg_lock);
	if (rcu_dereference_protected(walt_yield_ops, lockdep_is_held(&walt_ops_reg_lock)))
		ret = -EBUSY;
	else
		rcu_assign_pointer(walt_yield_ops, ops);
	mutex_unlock(&walt_ops_reg_lock);
	return ret;
}
EXPORT_SYMBOL_GPL(walt_register_yield_ops);

void walt_unregister_yield_ops(const struct marble_yield_ops *ops)
{
	mutex_lock(&walt_ops_reg_lock);
	if (rcu_dereference_protected(walt_yield_ops, lockdep_is_held(&walt_ops_reg_lock)) == ops)
		RCU_INIT_POINTER(walt_yield_ops, NULL);
	mutex_unlock(&walt_ops_reg_lock);
	synchronize_rcu();
}
EXPORT_SYMBOL_GPL(walt_unregister_yield_ops);

int walt_register_eas_ops(const struct marble_eas_ops *ops)
{
	int ret = 0;

	if (!ops)
		return -EINVAL;
	mutex_lock(&walt_ops_reg_lock);
	if (rcu_dereference_protected(walt_eas_ops, lockdep_is_held(&walt_ops_reg_lock)))
		ret = -EBUSY;
	else
		rcu_assign_pointer(walt_eas_ops, ops);
	mutex_unlock(&walt_ops_reg_lock);
	return ret;
}
EXPORT_SYMBOL_GPL(walt_register_eas_ops);

void walt_unregister_eas_ops(const struct marble_eas_ops *ops)
{
	mutex_lock(&walt_ops_reg_lock);
	if (rcu_dereference_protected(walt_eas_ops, lockdep_is_held(&walt_ops_reg_lock)) == ops)
		RCU_INIT_POINTER(walt_eas_ops, NULL);
	mutex_unlock(&walt_ops_reg_lock);
	synchronize_rcu();
}
EXPORT_SYMBOL_GPL(walt_unregister_eas_ops);

/*
 * Deferred MVP refresh ring via per-CPU irq_work so mutex/rwsem/futex/binder
 * hooks never take rq->__lock while holding wait_lock / hb->lock / proc->lock.
 */
#define MSA_REFRESH_RING 32
struct msa_refresh_cpu {
	raw_spinlock_t lock;
	struct irq_work work;
	struct task_struct *ring[MSA_REFRESH_RING];
	unsigned int head, tail;
};
static DEFINE_PER_CPU(struct msa_refresh_cpu, msa_refresh_q);

static void msa_refresh_irq_fn(struct irq_work *work)
{
	struct msa_refresh_cpu *q = container_of(work, struct msa_refresh_cpu, work);
	unsigned long flags;
	struct task_struct *p;

	for (;;) {
		raw_spin_lock_irqsave(&q->lock, flags);
		if (q->head == q->tail) {
			raw_spin_unlock_irqrestore(&q->lock, flags);
			break;
		}
		p = q->ring[q->tail % MSA_REFRESH_RING];
		q->ring[q->tail % MSA_REFRESH_RING] = NULL;
		q->tail++;
		raw_spin_unlock_irqrestore(&q->lock, flags);
		if (p) {
			marble_walt_sa_refresh(p);
			put_task_struct(p);
		}
	}
}

void marble_walt_sa_refresh_deferred(struct task_struct *p)
{
	struct msa_refresh_cpu *q;
	unsigned long flags;
	bool queued = false;

	if (!p || !marble_walt_sa_ready() || !marble_sa_normal(p))
		return;
	local_irq_save(flags);
	q = this_cpu_ptr(&msa_refresh_q);
	raw_spin_lock(&q->lock);
	if (q->head - q->tail < MSA_REFRESH_RING) {
		get_task_struct(p);
		q->ring[q->head % MSA_REFRESH_RING] = p;
		q->head++;
		queued = true;
	}
	raw_spin_unlock(&q->lock);
	if (queued)
		irq_work_queue(&q->work);
	local_irq_restore(flags);
}
EXPORT_SYMBOL_GPL(marble_walt_sa_refresh_deferred);

void marble_sa_set_inherit_ux(struct task_struct *owner, enum msa_inherit_type type,
			      u8 ux_prio, u8 depth)
{
	struct walt_task_struct *wts;
	u64 old, next, cnt, prio, cur_prio, cur_depth, new_depth;
	u64 shift, mask;

	if (!owner || (unsigned int)type >= MSA_INH_MAX || depth >= MSA_INH_DEPTH_MAX ||
	    !READ_ONCE(marble_sa.enabled) || !marble_sa_normal(owner))
		return;
	wts = marble_sa_wts(owner);
	shift = MSA_INH_SHIFT(type);
	mask = MSA_INH_MASK(type);
	prio = min_t(u64, ux_prio, MSA_PRIO_MAX);
	new_depth = min_t(u64, depth + 1U, MSA_INH_DEPTH_MAX);

	old = (u64)atomic64_read(&wts->sa_inherit_ux);
	do {
		cnt = (old & mask) >> shift;
		if (cnt < 15ULL)
			cnt++;
		next = (old & ~mask) | (cnt << shift);
		cur_prio = (old & MSA_INH_PRIO_MASK) >> MSA_INH_PRIO_SHIFT;
		if (!(old & MSA_INH_ANY_MASK) || prio > cur_prio)
			next = (next & ~MSA_INH_PRIO_MASK) | (prio << MSA_INH_PRIO_SHIFT);
		cur_depth = (old & MSA_INH_DEPTH_MASK) >> MSA_INH_DEPTH_SHIFT;
		if (!(old & MSA_INH_ANY_MASK) || new_depth < cur_depth)
			next = (next & ~MSA_INH_DEPTH_MASK) | (new_depth << MSA_INH_DEPTH_SHIFT);
	} while (!atomic64_try_cmpxchg(&wts->sa_inherit_ux, (s64 *)&old, (s64)next));

	if (owner != current && task_on_rq_queued(owner))
		marble_walt_sa_refresh_deferred(owner);
}
EXPORT_SYMBOL_GPL(marble_sa_set_inherit_ux);

void marble_sa_unset_inherit_ux(struct task_struct *owner, enum msa_inherit_type type)
{
	struct walt_task_struct *wts;
	u64 old, next, cnt, shift, mask;

	if (!owner || (unsigned int)type >= MSA_INH_MAX)
		return;
	wts = marble_sa_wts(owner);
	shift = MSA_INH_SHIFT(type);
	mask = MSA_INH_MASK(type);

	old = (u64)atomic64_read(&wts->sa_inherit_ux);
	do {
		cnt = (old & mask) >> shift;
		if (!cnt)
			return;
		next = (old & ~mask) | ((cnt - 1ULL) << shift);
		if (!(next & MSA_INH_ANY_MASK))
			next &= ~(MSA_INH_PRIO_MASK | MSA_INH_DEPTH_MASK);
	} while (!atomic64_try_cmpxchg(&wts->sa_inherit_ux, (s64 *)&old, (s64)next));

	if (!(next & MSA_INH_ANY_MASK) && task_on_rq_queued(owner))
		marble_walt_sa_refresh_deferred(owner);
}
EXPORT_SYMBOL_GPL(marble_sa_unset_inherit_ux);

static void marble_sa_clear_mask_all(u64 clear_mask)
{
	struct task_struct *g, *p;

	rcu_read_lock();
	for_each_process_thread(g, p) {
		struct walt_task_struct *wts = marble_sa_wts(p);

		if (atomic64_read(&wts->sa_inherit_ux) & clear_mask)
			atomic64_andnot((s64)clear_mask, &wts->sa_inherit_ux);
	}
	rcu_read_unlock();
}

void marble_sa_clear_all_inherit(void)
{
	marble_sa_clear_mask_all(MSA_INH_ANY_MASK | MSA_INH_DEPTH_MASK | MSA_INH_PRIO_MASK);
}
EXPORT_SYMBOL_GPL(marble_sa_clear_all_inherit);

void marble_sa_set_pref_cluster(struct task_struct *p, int cluster)
{
	struct walt_task_struct *wts;
	u64 old, next, encoded;

	if (!p || !marble_sa_normal(p))
		return;
	if (cluster < -1 || cluster >= num_sched_clusters || cluster > 6)
		return;
	wts = marble_sa_wts(p);
	encoded = cluster < 0 ? 0ULL : (u64)(cluster + 1);
	old = (u64)atomic64_read(&wts->sa_inherit_ux);
	do {
		next = (old & ~MSA_PREF_CLUS_MASK) | (encoded << MSA_PREF_CLUS_SHIFT);
	} while (!atomic64_try_cmpxchg(&wts->sa_inherit_ux, (s64 *)&old, (s64)next));
}
EXPORT_SYMBOL_GPL(marble_sa_set_pref_cluster);

void marble_sa_clear_all_pref_cluster(void)
{
	marble_sa_clear_mask_all(MSA_PREF_CLUS_MASK);
}
EXPORT_SYMBOL_GPL(marble_sa_clear_all_pref_cluster);

void marble_sa_set_abnormal_flag(struct task_struct *p, u8 flags)
{
	struct walt_task_struct *wts;
	u64 old, next;

	if (!p)
		return;
	wts = marble_sa_wts(p);
	old = (u64)atomic64_read(&wts->sa_inherit_ux);
	do {
		next = (old & ~MSA_ABNORMAL_MASK) | (((u64)(flags & 0xFU)) << MSA_ABNORMAL_SHIFT);
	} while (!atomic64_try_cmpxchg(&wts->sa_inherit_ux, (s64 *)&old, (s64)next));
}
EXPORT_SYMBOL_GPL(marble_sa_set_abnormal_flag);

void marble_sa_clear_all_abnormal(void)
{
	marble_sa_clear_mask_all(MSA_ABNORMAL_MASK);
}
EXPORT_SYMBOL_GPL(marble_sa_clear_all_abnormal);

/*
 * Per-CPU deadline queue (sa_ddl), strictly synchronized by rq->__lock.
 * Storing deadline ordering inside WALT guarantees zero dangling list pointers
 * if oplus_bsp_sched_assist.ko is unloaded.
 */
static DEFINE_PER_CPU(struct list_head, msa_ddl_rq);

void marble_p1_ddl_enqueue(struct rq *rq, struct task_struct *p)
{
	struct marble_p1_task_ext *ext = marble_p1_ext(p);
	struct list_head *head = &per_cpu(msa_ddl_rq, cpu_of(rq));
	u16 ms = READ_ONCE(ext->ddl_ms);

	if (likely(!ms))
		return;
	if (!ext->ddl_node.next)
		INIT_LIST_HEAD(&ext->ddl_node);
	if (!list_empty(&ext->ddl_node))
		return;
	ext->ddl_enq_ts = rq_clock(rq);
	ext->ddl_active = (ext->ddl_active & ~0x3U) | MSA_DDL_QUEUED;
	list_add_tail(&ext->ddl_node, head);
}

void marble_p1_ddl_dequeue(struct rq *rq, struct task_struct *p)
{
	struct marble_p1_task_ext *ext = marble_p1_ext(p);

	if (likely(!(ext->ddl_active & (MSA_DDL_QUEUED | MSA_DDL_EXPIRED))))
		return;
	if (ext->ddl_node.next && !list_empty(&ext->ddl_node))
		list_del_init(&ext->ddl_node);
	ext->ddl_active &= ~(MSA_DDL_QUEUED | MSA_DDL_EXPIRED);
}

void marble_p1_ddl_check_rq(struct rq *rq)
{
	struct list_head *head = &per_cpu(msa_ddl_rq, cpu_of(rq));
	struct marble_p1_task_ext *ext, *tmp;
	const struct marble_ddl_ops *ops;
	u64 now;

	if (likely(list_empty(head)))
		return;
	now = rq_clock(rq);
	list_for_each_entry_safe(ext, tmp, head, ddl_node) {
		struct task_struct *p = container_of((u64 *)ext, struct task_struct,
						     android_oem_data1[0]);
		u16 ms = READ_ONCE(ext->ddl_ms);

		if (!ms || !task_on_rq_queued(p)) {
			list_del_init(&ext->ddl_node);
			ext->ddl_active &= ~(MSA_DDL_QUEUED | MSA_DDL_EXPIRED);
			continue;
		}
		if (ext->ddl_active & MSA_DDL_EXPIRED)
			continue;
		if (now >= ext->ddl_enq_ts + (u64)ms * NSEC_PER_MSEC) {
			ext->ddl_active |= MSA_DDL_EXPIRED;
			walt_cfs_promote_ddl_task(rq, p);
			rcu_read_lock();
			ops = rcu_dereference(walt_ddl_ops);
			if (ops && ops->on_hit)
				ops->on_hit(p);
			rcu_read_unlock();
		}
	}
}

void marble_p1_walt_init(void)
{
	int cpu;

	for_each_possible_cpu(cpu) {
		struct msa_refresh_cpu *q = &per_cpu(msa_refresh_q, cpu);

		raw_spin_lock_init(&q->lock);
		init_irq_work(&q->work, msa_refresh_irq_fn);
		INIT_LIST_HEAD(&per_cpu(msa_ddl_rq, cpu));
	}
}
