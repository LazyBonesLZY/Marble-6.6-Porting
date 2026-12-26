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
#include <linux/cpuhotplug.h>
#include <linux/irq_work.h>
#include <linux/marble_sa.h>
#include <linux/rcupdate.h>
#include <linux/refcount.h>
#include <linux/sched/signal.h>
#include <linux/sched/task.h>
#include <linux/workqueue.h>
#include "walt.h"

static_assert(sizeof(struct walt_task_struct) <=
	      sizeof_field(struct task_struct, android_vendor_data1));

const struct marble_fbg_ops __rcu *walt_fbg_ops;
const struct marble_cb_ops __rcu *walt_cb_ops;
const struct marble_overload_ops __rcu *walt_overload_ops;
const struct marble_ddl_ops __rcu *walt_ddl_ops;
const struct marble_yield_ops __rcu *walt_yield_ops;
const struct marble_eas_ops __rcu *walt_eas_ops;
const struct marble_stune_ops __rcu *walt_stune_ops;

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
	struct rq *rq;
	unsigned long flags;

	if (unlikely(READ_ONCE(walt_disabled) || cpu < 0 || cpu >= nr_cpu_ids))
		return;
	rq = cpu_rq(cpu);
	/*
	 * waltgov_update_freq() accesses wrq/wg_cpu under cpu_rq(cpu)->__lock
	 * and acquires wg_policy->update_lock with raw_spin_lock() assuming
	 * IRQs are already disabled (same contract as cpufreq_walt boost_store
	 * and walt_irq_work). Calling waltgov_run_callback() with IRQs enabled
	 * self-deadlocks when walt_irq_work IPI preempts this CPU and re-enters
	 * waltgov_update_freq() while holding rq->__lock.
	 */
	raw_spin_lock_irqsave(&rq->__lock, flags);
	if (cpu_online(cpu))
		waltgov_run_callback(rq, walt_flags | WALT_CPUFREQ_FBG_BIT);
	raw_spin_unlock_irqrestore(&rq->__lock, flags);
}
EXPORT_SYMBOL_GPL(walt_fbg_kick_cpu);

static atomic_t walt_cb_game_active = ATOMIC_INIT(0);

int walt_register_cb_ops(const struct marble_cb_ops *ops)
{
	int ret = 0;

	if (!ops)
		return -EINVAL;
	mutex_lock(&walt_ops_reg_lock);
	if (rcu_dereference_protected(walt_cb_ops, lockdep_is_held(&walt_ops_reg_lock))) {
		ret = -EBUSY;
	} else {
		rcu_assign_pointer(walt_cb_ops, ops);
		if (ops->cb_game_bypass && atomic_read(&walt_cb_game_active))
			ops->cb_game_bypass(true);
	}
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

void walt_cb_set_game_bypass(bool active)
{
	const struct marble_cb_ops *ops;

	atomic_set(&walt_cb_game_active, active ? 1 : 0);
	rcu_read_lock();
	ops = rcu_dereference(walt_cb_ops);
	if (ops && ops->cb_game_bypass)
		ops->cb_game_bypass(active);
	rcu_read_unlock();
}
EXPORT_SYMBOL_GPL(walt_cb_set_game_bypass);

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

int walt_register_stune_ops(const struct marble_stune_ops *ops)
{
	int ret = 0;

	if (!ops)
		return -EINVAL;
	mutex_lock(&walt_ops_reg_lock);
	if (rcu_dereference_protected(walt_stune_ops, lockdep_is_held(&walt_ops_reg_lock)))
		ret = -EBUSY;
	else
		rcu_assign_pointer(walt_stune_ops, ops);
	mutex_unlock(&walt_ops_reg_lock);
	return ret;
}
EXPORT_SYMBOL_GPL(walt_register_stune_ops);

void walt_unregister_stune_ops(const struct marble_stune_ops *ops)
{
	mutex_lock(&walt_ops_reg_lock);
	if (rcu_dereference_protected(walt_stune_ops, lockdep_is_held(&walt_ops_reg_lock)) == ops)
		RCU_INIT_POINTER(walt_stune_ops, NULL);
	mutex_unlock(&walt_ops_reg_lock);
	synchronize_rcu();
}
EXPORT_SYMBOL_GPL(walt_unregister_stune_ops);

void marble_p1_stune_enqueue(struct rq *rq, struct task_struct *p)
{
	const struct marble_stune_ops *ops;

	rcu_read_lock();
	ops = rcu_dereference(walt_stune_ops);
	if (ops && ops->on_enqueue)
		ops->on_enqueue(p, cpu_of(rq));
	rcu_read_unlock();
}

void marble_p1_stune_dequeue(struct rq *rq, struct task_struct *p)
{
	const struct marble_stune_ops *ops;

	rcu_read_lock();
	ops = rcu_dereference(walt_stune_ops);
	if (ops && ops->on_dequeue)
		ops->on_dequeue(p, cpu_of(rq));
	rcu_read_unlock();
}

/*
 * Deferred MVP refresh ring via per-CPU irq_work so mutex/rwsem/futex/binder
 * hooks never take rq->__lock while holding wait_lock / hb->lock / proc->lock.
 */
#define MSA_REFRESH_RING 32
#define MSA_PUT_RING 2048
struct msa_refresh_cpu {
	raw_spinlock_t lock;
	struct irq_work work;
	struct task_struct *ring[MSA_REFRESH_RING];
	unsigned int head, tail;
	bool online;
};
static struct msa_refresh_cpu __percpu *msa_refresh_q;

static DEFINE_RAW_SPINLOCK(msa_put_lock);
static struct task_struct *msa_put_ring[MSA_PUT_RING];
static unsigned int msa_put_head, msa_put_tail;
static atomic_t msa_put_reserved = ATOMIC_INIT(0);

static void msa_put_work_fn(struct work_struct *work)
{
	unsigned long flags;
	struct task_struct *p;

	for (;;) {
		raw_spin_lock_irqsave(&msa_put_lock, flags);
		if (msa_put_head == msa_put_tail) {
			raw_spin_unlock_irqrestore(&msa_put_lock, flags);
			break;
		}
		p = msa_put_ring[msa_put_tail % MSA_PUT_RING];
		msa_put_ring[msa_put_tail % MSA_PUT_RING] = NULL;
		msa_put_tail++;
		raw_spin_unlock_irqrestore(&msa_put_lock, flags);
		atomic_dec(&msa_put_reserved);
		if (p)
			put_task_struct(p);
	}
}
static DECLARE_WORK(msa_put_work, msa_put_work_fn);

static void msa_put_task_from_irq(struct task_struct *p)
{
	unsigned long flags;
	bool queued = false;

	/* Fast path: task still has >= 2 references, safe to drop in irq_work. */
	if (refcount_dec_not_one(&p->usage)) {
		atomic_dec(&msa_put_reserved);
		return;
	}
	/* Guaranteed slot reserved at marble_walt_sa_refresh_deferred() enqueue time. */
	raw_spin_lock_irqsave(&msa_put_lock, flags);
	if (likely(msa_put_head - msa_put_tail < MSA_PUT_RING)) {
		msa_put_ring[msa_put_head % MSA_PUT_RING] = p;
		msa_put_head++;
		queued = true;
	}
	raw_spin_unlock_irqrestore(&msa_put_lock, flags);
	queue_work(system_highpri_wq, &msa_put_work);
	if (unlikely(!queued)) {
		atomic_dec(&msa_put_reserved);
		pr_warn_ratelimited("marble_sa: msa_put_ring full (%u)\n", MSA_PUT_RING);
	}
}

static void msa_drain_refresh_cpu(struct msa_refresh_cpu *q)
{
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
			msa_put_task_from_irq(p);
		}
	}
}

static void msa_refresh_irq_fn(struct irq_work *work)
{
	struct msa_refresh_cpu *q = container_of(work, struct msa_refresh_cpu, work);

	msa_drain_refresh_cpu(q);
}

static int msa_refresh_cpu_online(unsigned int cpu)
{
	struct msa_refresh_cpu __percpu *rq_pcpu = smp_load_acquire(&msa_refresh_q);
	struct msa_refresh_cpu *q;
	unsigned long flags;

	if (!rq_pcpu)
		return 0;
	q = per_cpu_ptr(rq_pcpu, cpu);
	raw_spin_lock_irqsave(&q->lock, flags);
	WRITE_ONCE(q->online, true);
	raw_spin_unlock_irqrestore(&q->lock, flags);
	return 0;
}

static int msa_refresh_cpu_offline(unsigned int cpu)
{
	struct msa_refresh_cpu __percpu *rq_pcpu = smp_load_acquire(&msa_refresh_q);
	struct msa_refresh_cpu *q;
	unsigned long flags;

	if (!rq_pcpu)
		return 0;
	q = per_cpu_ptr(rq_pcpu, cpu);
	/*
	 * CPUHP_AP_ONLINE_DYN teardown runs before CPUHP_TEARDOWN_CPU clears
	 * cpu_online(cpu). Gate q->online under q->lock first so no late
	 * enqueue can strand a task_struct reference after msa_drain_refresh_cpu().
	 */
	raw_spin_lock_irqsave(&q->lock, flags);
	WRITE_ONCE(q->online, false);
	raw_spin_unlock_irqrestore(&q->lock, flags);
	irq_work_sync(&q->work);
	msa_drain_refresh_cpu(q);
	return 0;
}

static bool msa_try_enqueue_refresh(struct msa_refresh_cpu *tq,
				    unsigned int dst_cpu, struct task_struct *p,
				    bool remote)
{
	bool queued = false;

	raw_spin_lock(&tq->lock);
	if (tq->online && cpu_online(dst_cpu) &&
	    tq->head - tq->tail < MSA_REFRESH_RING) {
		if (refcount_inc_not_zero(&p->usage)) {
			tq->ring[tq->head % MSA_REFRESH_RING] = p;
			tq->head++;
			if (remote)
				irq_work_queue_on(&tq->work, dst_cpu);
			else
				irq_work_queue(&tq->work);
			queued = true;
		}
	}
	raw_spin_unlock(&tq->lock);
	return queued;
}

void marble_walt_sa_refresh_deferred(struct task_struct *p)
{
	struct msa_refresh_cpu __percpu *rq_pcpu;
	struct msa_refresh_cpu *q;
	unsigned long flags;
	unsigned int this_cpu, dst_cpu;
	bool queued = false;

	if (!p || !marble_walt_sa_ready() || !marble_sa_normal(p))
		return;
	rq_pcpu = smp_load_acquire(&msa_refresh_q);
	if (unlikely(!rq_pcpu))
		return;
	if (unlikely(atomic_fetch_add_unless(&msa_put_reserved, 1, MSA_PUT_RING) >=
		     MSA_PUT_RING))
		return;
	local_irq_save(flags);
	this_cpu = smp_processor_id();
	q = this_cpu_ptr(rq_pcpu);
	if (msa_try_enqueue_refresh(q, this_cpu, p, false)) {
		queued = true;
	} else if (!READ_ONCE(q->online)) {
		for_each_online_cpu(dst_cpu) {
			struct msa_refresh_cpu *tq;

			if (dst_cpu == this_cpu)
				continue;
			tq = per_cpu_ptr(rq_pcpu, dst_cpu);
			if (!READ_ONCE(tq->online))
				continue;
			if (msa_try_enqueue_refresh(tq, dst_cpu, p, true)) {
				queued = true;
				break;
			}
		}
	}
	if (!queued)
		atomic_dec(&msa_put_reserved);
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

void marble_sa_upgrade_inherit_ux(struct task_struct *owner, enum msa_inherit_type type,
				  u8 ux_prio, u8 depth)
{
	struct walt_task_struct *wts;
	u64 old, next, prio, cur_prio, cur_depth, new_depth, mask;
	bool changed = false;

	if (!owner || (unsigned int)type >= MSA_INH_MAX || depth >= MSA_INH_DEPTH_MAX ||
	    !READ_ONCE(marble_sa.enabled) || !marble_sa_normal(owner))
		return;
	wts = marble_sa_wts(owner);
	mask = MSA_INH_MASK(type);
	prio = min_t(u64, ux_prio, MSA_PRIO_MAX);
	new_depth = min_t(u64, depth + 1U, MSA_INH_DEPTH_MAX);

	old = (u64)atomic64_read(&wts->sa_inherit_ux);
	do {
		if (!(old & mask))
			return;
		next = old;
		cur_prio = (old & MSA_INH_PRIO_MASK) >> MSA_INH_PRIO_SHIFT;
		if (prio > cur_prio)
			next = (next & ~MSA_INH_PRIO_MASK) | (prio << MSA_INH_PRIO_SHIFT);
		cur_depth = (old & MSA_INH_DEPTH_MASK) >> MSA_INH_DEPTH_SHIFT;
		if (new_depth < cur_depth)
			next = (next & ~MSA_INH_DEPTH_MASK) | (new_depth << MSA_INH_DEPTH_SHIFT);
		if (next == old)
			return;
		changed = true;
	} while (!atomic64_try_cmpxchg(&wts->sa_inherit_ux, (s64 *)&old, (s64)next));

	if (changed && owner != current && task_on_rq_queued(owner))
		marble_walt_sa_refresh_deferred(owner);
}
EXPORT_SYMBOL_GPL(marble_sa_upgrade_inherit_ux);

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

void marble_sa_set_binder_ux_flag(struct task_struct *p, u8 flag)
{
	struct walt_task_struct *wts;
	u64 old, next;

	if (!p)
		return;
	if (flag > 2U)
		flag = 2U;
	wts = marble_sa_wts(p);
	old = (u64)atomic64_read(&wts->sa_inherit_ux);
	do {
		next = (old & ~MSA_BINDER_UX_MASK) |
		       (((u64)(flag & 0x3U)) << MSA_BINDER_UX_SHIFT);
	} while (!atomic64_try_cmpxchg(&wts->sa_inherit_ux, (s64 *)&old, (s64)next));
}
EXPORT_SYMBOL_GPL(marble_sa_set_binder_ux_flag);

void marble_sa_clear_all_binder_ux_flag(void)
{
	marble_sa_clear_mask_all(MSA_BINDER_UX_MASK);
}
EXPORT_SYMBOL_GPL(marble_sa_clear_all_binder_ux_flag);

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

	if (likely(!ms) || unlikely(!head->next))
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

	if (likely(!head->next || list_empty(head)))
		return;
	if (!(rq->clock_update_flags & RQCF_UPDATED))
		update_rq_clock(rq);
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

/*
 * Fine per-CPU UX timeline and IM_FLAG consumer accounting.
 * Stored per-CPU outside walt_task_struct / marble_p1_task_ext so we add
 * zero bytes to task_struct vendor/oem budgets.
 */
struct msa_ux_tl_cpu {
	u64 enqueues[MSA_TL_MAX];
	u64 dequeues[MSA_TL_MAX];
	u64 ticks[MSA_TL_MAX];
	u64 runtime_ns[MSA_TL_MAX];
	u64 vruntime_credit_ns[MSA_TL_MAX];
	u64 im_hits[MSA_IM_HIT_MAX];
};

static struct msa_ux_tl_cpu __percpu *msa_ux_tl;
static bool msa_ux_tl_en = true;

static int msa_ux_tl_class(struct task_struct *p, int mvp_prio)
{
	u32 ux;

	if (mvp_prio == WALT_DDL_MVP)
		return MSA_TL_DDL;
	if (!walt_mvp_is_sa_ux(mvp_prio))
		return -1;
	ux = marble_sa_effective_ux(p);
	if (ux & MSA_SWIFT)
		return MSA_TL_SWIFT;
	if (ux & MSA_ANIMATOR)
		return MSA_TL_ANIMATOR;
	if (ux & MSA_LISTPICK)
		return MSA_TL_LISTPICK;
	if (ux & MSA_HEAVY)
		return MSA_TL_HEAVY;
	return MSA_TL_LIGHT;
}

void marble_sa_im_hit(enum msa_im_hit_cat cat)
{
	struct msa_ux_tl_cpu __percpu *tl_pcpu;

	if (unlikely(!READ_ONCE(msa_ux_tl_en) || (unsigned int)cat >= MSA_IM_HIT_MAX))
		return;
	tl_pcpu = smp_load_acquire(&msa_ux_tl);
	if (unlikely(!tl_pcpu))
		return;
	this_cpu_inc(tl_pcpu->im_hits[cat]);
}
EXPORT_SYMBOL_GPL(marble_sa_im_hit);

void marble_p1_ux_tl_enqueue(struct rq *rq, struct task_struct *p, int mvp_prio)
{
	struct msa_ux_tl_cpu __percpu *tl_pcpu;
	struct msa_ux_tl_cpu *tl;
	int cls;

	if (unlikely(!READ_ONCE(msa_ux_tl_en)))
		return;
	tl_pcpu = smp_load_acquire(&msa_ux_tl);
	if (unlikely(!tl_pcpu))
		return;
	cls = msa_ux_tl_class(p, mvp_prio);
	if (cls < 0)
		return;
	tl = per_cpu_ptr(tl_pcpu, cpu_of(rq));
	WRITE_ONCE(tl->enqueues[cls], tl->enqueues[cls] + 1);
}

void marble_p1_ux_tl_dequeue(struct rq *rq, struct task_struct *p)
{
	struct walt_task_struct *wts = marble_sa_wts(p);
	struct msa_ux_tl_cpu __percpu *tl_pcpu;
	struct msa_ux_tl_cpu *tl;
	u64 start, now, delta;
	int cls;

	if (unlikely(!READ_ONCE(msa_ux_tl_en)))
		return;
	tl_pcpu = smp_load_acquire(&msa_ux_tl);
	if (unlikely(!tl_pcpu))
		return;
	cls = msa_ux_tl_class(p, wts->mvp_prio);
	if (cls < 0)
		return;
	tl = per_cpu_ptr(tl_pcpu, cpu_of(rq));
	WRITE_ONCE(tl->dequeues[cls], tl->dequeues[cls] + 1);
	start = wts->sum_exec_snapshot_for_total;
	now = p->se.sum_exec_runtime;
	if (start != U64_MAX && now > start) {
		delta = min_t(u64, now - start, 100ULL * NSEC_PER_MSEC);
		WRITE_ONCE(tl->runtime_ns[cls], tl->runtime_ns[cls] + delta);
		/* Track bounded vruntime credit granted to UX/animator/swift slices. */
		if (cls == MSA_TL_ANIMATOR || cls == MSA_TL_SWIFT || cls == MSA_TL_DDL)
			WRITE_ONCE(tl->vruntime_credit_ns[cls],
				   tl->vruntime_credit_ns[cls] + (delta >> 1));
		else if (cls == MSA_TL_LIGHT)
			WRITE_ONCE(tl->vruntime_credit_ns[cls],
				   tl->vruntime_credit_ns[cls] + (delta >> 2));
	}
}

void marble_p1_ux_tl_tick(struct rq *rq, struct task_struct *p)
{
	struct walt_task_struct *wts = marble_sa_wts(p);
	struct msa_ux_tl_cpu __percpu *tl_pcpu;
	struct msa_ux_tl_cpu *tl;
	int cls;

	if (unlikely(!READ_ONCE(msa_ux_tl_en)))
		return;
	tl_pcpu = smp_load_acquire(&msa_ux_tl);
	if (unlikely(!tl_pcpu))
		return;
	cls = msa_ux_tl_class(p, wts->mvp_prio);
	if (cls < 0)
		return;
	tl = per_cpu_ptr(tl_pcpu, cpu_of(rq));
	WRITE_ONCE(tl->ticks[cls], tl->ticks[cls] + 1);
}

void marble_sa_read_ux_tl(struct marble_ux_tl_snap *out)
{
	struct msa_ux_tl_cpu __percpu *tl_pcpu;
	int cpu, i;

	if (!out)
		return;
	memset(out, 0, sizeof(*out));
	out->enabled = READ_ONCE(msa_ux_tl_en);
	tl_pcpu = smp_load_acquire(&msa_ux_tl);
	if (unlikely(!tl_pcpu))
		return;
	for_each_possible_cpu(cpu) {
		const struct msa_ux_tl_cpu *tl = per_cpu_ptr(tl_pcpu, cpu);

		for (i = 0; i < MSA_TL_MAX; i++) {
			out->enqueues[i] += READ_ONCE(tl->enqueues[i]);
			out->dequeues[i] += READ_ONCE(tl->dequeues[i]);
			out->ticks[i] += READ_ONCE(tl->ticks[i]);
			out->runtime_ns[i] += READ_ONCE(tl->runtime_ns[i]);
			out->vruntime_credit_ns[i] += READ_ONCE(tl->vruntime_credit_ns[i]);
		}
		for (i = 0; i < MSA_IM_HIT_MAX; i++)
			out->im_hits[i] += READ_ONCE(tl->im_hits[i]);
	}
}
EXPORT_SYMBOL_GPL(marble_sa_read_ux_tl);

void marble_sa_reset_ux_tl(void)
{
	struct msa_ux_tl_cpu __percpu *tl_pcpu;
	int cpu, i;

	tl_pcpu = smp_load_acquire(&msa_ux_tl);
	if (unlikely(!tl_pcpu))
		return;
	for_each_possible_cpu(cpu) {
		struct msa_ux_tl_cpu *tl = per_cpu_ptr(tl_pcpu, cpu);

		for (i = 0; i < MSA_TL_MAX; i++) {
			WRITE_ONCE(tl->enqueues[i], 0);
			WRITE_ONCE(tl->dequeues[i], 0);
			WRITE_ONCE(tl->ticks[i], 0);
			WRITE_ONCE(tl->runtime_ns[i], 0);
			WRITE_ONCE(tl->vruntime_credit_ns[i], 0);
		}
		for (i = 0; i < MSA_IM_HIT_MAX; i++)
			WRITE_ONCE(tl->im_hits[i], 0);
	}
}
EXPORT_SYMBOL_GPL(marble_sa_reset_ux_tl);

void marble_sa_set_ux_tl_enabled(bool en)
{
	WRITE_ONCE(msa_ux_tl_en, en);
}
EXPORT_SYMBOL_GPL(marble_sa_set_ux_tl_enabled);

bool marble_sa_ux_tl_enabled(void)
{
	return READ_ONCE(msa_ux_tl_en);
}
EXPORT_SYMBOL_GPL(marble_sa_ux_tl_enabled);

void marble_p1_walt_init(void)
{
	struct msa_ux_tl_cpu __percpu *ux_tl;
	struct msa_refresh_cpu __percpu *rq_buf;
	int cpu;

	ux_tl = alloc_percpu(struct msa_ux_tl_cpu);
	if (ux_tl)
		smp_store_release(&msa_ux_tl, ux_tl);
	else
		pr_err("marble_p1_walt: failed to allocate msa_ux_tl\n");

	rq_buf = alloc_percpu(struct msa_refresh_cpu);
	for_each_possible_cpu(cpu) {
		if (rq_buf) {
			struct msa_refresh_cpu *q = per_cpu_ptr(rq_buf, cpu);

			raw_spin_lock_init(&q->lock);
			init_irq_work(&q->work, msa_refresh_irq_fn);
		}
		INIT_LIST_HEAD(&per_cpu(msa_ddl_rq, cpu));
	}
	if (rq_buf) {
		smp_store_release(&msa_refresh_q, rq_buf);
		cpuhp_setup_state(CPUHP_AP_ONLINE_DYN,
				  "sched/marble_p1_walt:online",
				  msa_refresh_cpu_online, msa_refresh_cpu_offline);
	} else {
		pr_err("marble_p1_walt: failed to allocate msa_refresh_q\n");
	}
}
