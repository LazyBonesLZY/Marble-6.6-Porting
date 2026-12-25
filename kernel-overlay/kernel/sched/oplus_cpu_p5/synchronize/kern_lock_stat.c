// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2020-2022 Oplus. All rights reserved.
 * Marble 6.6 port: contention telemetry, fatal stack rings, top callsite hash,
 * and shared deadlock-free waiter table.
 *
 * Never acquires lock->wait_lock / sem->wait_lock / rq->__lock, never allocates
 * with GFP_ATOMIC inside lock slowpaths, never dereferences saved task_struct
 * pointers, and never touches task_struct / mutex / rw_semaphore android_oem_data1.
 *
 * Proc nodes added under sched-walt's existing /proc/oplus_locking tree
 * (does NOT recreate lock_stats/kern_lock_stats, mutex, rwsem_read, rwsem_write,
 * or spin_stats):
 *  - /proc/oplus_locking/kern_lock_stats
 *  - /proc/oplus_locking/kern_lock_stats_rclear
 *  - /proc/oplus_locking/fatal_lock_stats
 *  - /proc/oplus_locking/lock_thres_ctrl
 *  - /proc/oplus_locking/top_lock_stats
 *  - /proc/oplus_locking/lock_stats/osq_mutex
 *  - /proc/oplus_locking/lock_stats/osq_rwsem_read
 *  - /proc/oplus_locking/lock_stats/osq_rwsem_write
 *  - /proc/oplus_locking/lock_stats/futex_art
 *  - /proc/oplus_locking/lock_stats/futex_gc_cond
 *  - /proc/oplus_locking/lock_stats/futex_stats
 *  - /proc/oplus_locking/lock_stats/rwsem_trylock
 */

#include <linux/atomic.h>
#include <linux/hash.h>
#include <linux/irq_work.h>
#include <linux/workqueue.h>
#include <linux/kernel.h>
#include <linux/ktime.h>
#include <linux/marble_sa.h>
#include <linux/mm.h>
#include <linux/proc_fs.h>
#include <linux/sched/clock.h>
#include <linux/sched/rt.h>
#include <linux/seq_file.h>
#include <linux/slab.h>
#include <linux/sort.h>
#include <linux/spinlock.h>
#include <linux/stacktrace.h>
#include <linux/string.h>
#include <linux/tracepoint.h>
#include <linux/uaccess.h>
#include <trace/hooks/dtask.h>

#include "kern_lock_stat.h"
#include "locking_main.h"

#define LK_WAIT_BITS		8
#define LK_WAIT_BUCKETS		(1U << LK_WAIT_BITS)
#define LK_WAIT_SLOTS		8
#define LK_WAIT_STALE_NS	(10ULL * NSEC_PER_SEC)

#define LK_FATAL_MAX		5
#define LK_FATAL_DEPTH		6

#define LK_TOP_SHOW_NUM		20
#define LK_TOP_BUCKETS		256
#define LK_TOP_PER_GRP		100
#define LK_TOP_POOL_SIZE	(LK_GRP_TYPES * LK_TOP_PER_GRP)
#define LK_TOP_DEPTH		6

#define LK_THRES_MAX_US		(4000000U)

static const char * const group_str[LK_GRP_TYPES] = {
	"GRP_UX", "GRP_RT", "GRP_OT",
};

static const char * const lock_str[LK_STAT_LOCK_TYPES] = {
	"mutex", "rwsem_read", "rwsem_write",
	"osq_mutex", "osq_rwsem_read", "osq_rwsem_write",
	"futex_art", "futex_gc_cond",
};

struct lk_wait_slot {
	const void *lock;
	struct task_struct *task;
	u64 birth;
	u64 start_ns;
	u8 group;
	u8 type;
	bool ux_or_rt;
};

struct lk_wait_bucket {
	raw_spinlock_t guard;
	struct lk_wait_slot slots[LK_WAIT_SLOTS];
};

static struct lk_wait_bucket lk_wait_table[LK_WAIT_BUCKETS];
static atomic_t lk_wait_active_slots = ATOMIC_INIT(0);
static atomic64_t lk_wait_dropped;

struct lk_track_stat {
	atomic_t level[LK_MAX_THRES];
	atomic_t total_nr;
	atomic64_t total_time;
	atomic64_t exp_total_time;
};

static struct lk_track_stat stats_info[LK_GRP_TYPES][LK_STAT_LOCK_TYPES];

struct lk_stats_snap {
	u32 level[LK_GRP_TYPES][LK_STAT_LOCK_TYPES][LK_MAX_THRES];
	u32 total_nr[LK_GRP_TYPES][LK_STAT_LOCK_TYPES];
	u64 total_time[LK_GRP_TYPES][LK_STAT_LOCK_TYPES];
	u64 exp_total_time[LK_GRP_TYPES][LK_STAT_LOCK_TYPES];
};

static u32 thres_ns[LK_GRP_TYPES][LK_STAT_LOCK_TYPES][LK_MAX_THRES] = {
	[LK_GRP_UX] = {
		[LK_STAT_MUTEX]		= { 8U * NSEC_PER_MSEC, 15U * NSEC_PER_MSEC, 30U * NSEC_PER_MSEC },
		[LK_STAT_RWSEM_READ]	= { 8U * NSEC_PER_MSEC, 15U * NSEC_PER_MSEC, 30U * NSEC_PER_MSEC },
		[LK_STAT_RWSEM_WRITE]	= { 8U * NSEC_PER_MSEC, 15U * NSEC_PER_MSEC, 30U * NSEC_PER_MSEC },
		[LK_STAT_OSQ_MUTEX]	= { 1U * NSEC_PER_MSEC, 4U * NSEC_PER_MSEC, 20U * NSEC_PER_MSEC },
		[LK_STAT_OSQ_RWSEM_READ]  = { 0, 0, 0 },
		[LK_STAT_OSQ_RWSEM_WRITE] = { 1U * NSEC_PER_MSEC, 3U * NSEC_PER_MSEC, 15U * NSEC_PER_MSEC },
		[LK_STAT_FUTEX_ART]	= { 30U * NSEC_PER_MSEC, 50U * NSEC_PER_MSEC, 100U * NSEC_PER_MSEC },
		[LK_STAT_FUTEX_GC_COND]	= { 100U * NSEC_PER_MSEC, 150U * NSEC_PER_MSEC, 200U * NSEC_PER_MSEC },
	},
	[LK_GRP_RT] = {
		[LK_STAT_MUTEX]		= { 2U * NSEC_PER_MSEC, 5U * NSEC_PER_MSEC, 20U * NSEC_PER_MSEC },
		[LK_STAT_RWSEM_READ]	= { 2U * NSEC_PER_MSEC, 5U * NSEC_PER_MSEC, 20U * NSEC_PER_MSEC },
		[LK_STAT_RWSEM_WRITE]	= { 2U * NSEC_PER_MSEC, 5U * NSEC_PER_MSEC, 20U * NSEC_PER_MSEC },
		[LK_STAT_OSQ_MUTEX]	= { 300U * NSEC_PER_USEC, 1U * NSEC_PER_MSEC, 5U * NSEC_PER_MSEC },
		[LK_STAT_OSQ_RWSEM_READ]  = { 0, 0, 0 },
		[LK_STAT_OSQ_RWSEM_WRITE] = { 300U * NSEC_PER_USEC, 1U * NSEC_PER_MSEC, 5U * NSEC_PER_MSEC },
		[LK_STAT_FUTEX_ART]	= { 2U * NSEC_PER_MSEC, 5U * NSEC_PER_MSEC, 20U * NSEC_PER_MSEC },
		[LK_STAT_FUTEX_GC_COND]	= { 100U * NSEC_PER_MSEC, 150U * NSEC_PER_MSEC, 200U * NSEC_PER_MSEC },
	},
	[LK_GRP_OT] = {
		[LK_STAT_MUTEX]		= { 12U * NSEC_PER_MSEC, 25U * NSEC_PER_MSEC, 40U * NSEC_PER_MSEC },
		[LK_STAT_RWSEM_READ]	= { 12U * NSEC_PER_MSEC, 25U * NSEC_PER_MSEC, 50U * NSEC_PER_MSEC },
		[LK_STAT_RWSEM_WRITE]	= { 12U * NSEC_PER_MSEC, 25U * NSEC_PER_MSEC, 50U * NSEC_PER_MSEC },
		[LK_STAT_OSQ_MUTEX]	= { 5U * NSEC_PER_MSEC, 8U * NSEC_PER_MSEC, 30U * NSEC_PER_MSEC },
		[LK_STAT_OSQ_RWSEM_READ]  = { 0, 0, 0 },
		[LK_STAT_OSQ_RWSEM_WRITE] = { 5U * NSEC_PER_MSEC, 8U * NSEC_PER_MSEC, 30U * NSEC_PER_MSEC },
		[LK_STAT_FUTEX_ART]	= { 80U * NSEC_PER_MSEC, 160U * NSEC_PER_MSEC, 300U * NSEC_PER_MSEC },
		[LK_STAT_FUTEX_GC_COND]	= { 200U * NSEC_PER_MSEC, 350U * NSEC_PER_MSEC, 500U * NSEC_PER_MSEC },
	},
};

struct lk_fatal_entry {
	bool valid;
	u64 timestamp;
	u64 wait_time;
	u32 wait_type;
	pid_t waiter_tid;
	pid_t waiter_tgid;
	u8 grp_type;
	u8 naddrs;
	char comm[TASK_COMM_LEN];
	unsigned long addr[LK_FATAL_DEPTH];
};

struct lk_fatal_ring {
	raw_spinlock_t lock;
	unsigned int head;
	struct lk_fatal_entry entries[LK_FATAL_MAX];
};

static struct lk_fatal_ring fatal_rings[LK_STAT_LOCK_TYPES];

struct lk_top_node {
	struct hlist_node node;
	unsigned long addr[LK_TOP_DEPTH];
	u64 cnt;
	u8 naddrs;
	u8 type;
	u8 grp_idx;
};

static DEFINE_RAW_SPINLOCK(top_lock);
static struct hlist_head top_buckets[LK_TOP_BUCKETS];
static struct lk_top_node *top_pool;
static unsigned int top_pool_used;
static unsigned int top_grp_cnt[LK_GRP_TYPES];

static inline int lk_task_group(struct task_struct *p)
{
	if (rt_task(p))
		return LK_GRP_RT;
	if (marble_sa_task_ux(p))
		return LK_GRP_UX;
	return LK_GRP_OT;
}

bool lk_has_ux_waiter(const void *lock)
{
	struct lk_wait_bucket *b = &lk_wait_table[hash_ptr(lock, LK_WAIT_BITS)];
	u64 now = ktime_get_mono_fast_ns();
	unsigned long flags;
	bool found = false;
	int i;

	raw_spin_lock_irqsave(&b->guard, flags);
	for (i = 0; i < LK_WAIT_SLOTS; i++) {
		struct lk_wait_slot *s = &b->slots[i];

		if (s->lock != lock)
			continue;
		if (s->start_ns && now > s->start_ns &&
		    now - s->start_ns > LK_WAIT_STALE_NS) {
			if (s->task)
				atomic_dec(&lk_wait_active_slots);
			s->lock = NULL;
			s->task = NULL;
			s->start_ns = 0;
			s->ux_or_rt = false;
			continue;
		}
		if (s->ux_or_rt) {
			found = true;
			break;
		}
	}
	raw_spin_unlock_irqrestore(&b->guard, flags);
	return found;
}

static void lk_record_fatal(int type, int grp_idx, u64 time_ns,
			    const unsigned long *addr, int naddrs)
{
	struct lk_fatal_ring *r = &fatal_rings[type];
	struct lk_fatal_entry *e;
	unsigned long flags;
	int i;

	raw_spin_lock_irqsave(&r->lock, flags);
	e = &r->entries[r->head];
	e->valid = true;
	e->timestamp = sched_clock();
	e->wait_time = time_ns;
	e->wait_type = (u32)type;
	e->waiter_tid = current->pid;
	e->waiter_tgid = current->tgid;
	e->grp_type = (u8)grp_idx;
	e->naddrs = (u8)clamp_t(int, naddrs, 0, LK_FATAL_DEPTH);
	data_race(memcpy(e->comm, current->comm, TASK_COMM_LEN));
	e->comm[TASK_COMM_LEN - 1] = '\0';
	for (i = 0; i < e->naddrs; i++)
		e->addr[i] = addr[i];
	r->head = (r->head + 1U) % LK_FATAL_MAX;
	raw_spin_unlock_irqrestore(&r->lock, flags);
}

static unsigned int lk_top_hash(const unsigned long *addr, int naddrs)
{
	unsigned long sum = 0;
	int i;

	for (i = 0; i < naddrs; i++)
		sum = sum * 31UL + addr[i];
	return hash_64(sum, ilog2(LK_TOP_BUCKETS));
}

static void lk_record_top(int type, int grp_idx,
			  const unsigned long *addr, int naddrs)
{
	struct lk_top_node *pos, *slot;
	unsigned long flags;
	unsigned int key;
	int i;

	if (!naddrs || !READ_ONCE(top_pool))
		return;

	key = lk_top_hash(addr, naddrs);
	raw_spin_lock_irqsave(&top_lock, flags);
	if (!top_pool)
		goto out;
	hlist_for_each_entry(pos, &top_buckets[key], node) {
		if (pos->type != type || pos->grp_idx != grp_idx ||
		    pos->naddrs != naddrs)
			continue;
		for (i = 0; i < naddrs; i++) {
			if (pos->addr[i] != addr[i])
				break;
		}
		if (i == naddrs) {
			pos->cnt++;
			goto out;
		}
	}
	if (top_grp_cnt[grp_idx] >= LK_TOP_PER_GRP ||
	    top_pool_used >= LK_TOP_POOL_SIZE)
		goto out;

	slot = &top_pool[top_pool_used++];
	slot->type = (u8)type;
	slot->grp_idx = (u8)grp_idx;
	slot->naddrs = (u8)naddrs;
	slot->cnt = 1;
	for (i = 0; i < naddrs; i++)
		slot->addr[i] = addr[i];
	hlist_add_head(&slot->node, &top_buckets[key]);
	top_grp_cnt[grp_idx]++;
out:
	raw_spin_unlock_irqrestore(&top_lock, flags);
}

static int lk_exceed_level(int grp_idx, int type, u64 time_ns)
{
	u32 fatal_t = READ_ONCE(thres_ns[grp_idx][type][LK_FATAL_THRES]);
	u32 high_t = READ_ONCE(thres_ns[grp_idx][type][LK_HIGH_THRES]);
	u32 low_t = READ_ONCE(thres_ns[grp_idx][type][LK_LOW_THRES]);

	if (fatal_t && time_ns > fatal_t)
		return LK_FATAL_THRES;
	if (high_t && time_ns > high_t)
		return LK_HIGH_THRES;
	if (low_t && time_ns > low_t)
		return LK_LOW_THRES;
	return -1;
}

#define LK_DBG_RING_SIZE	64U

struct lk_dbg_msg {
	u8 grp_idx;
	u8 type;
	u64 time_ns;
};

static DEFINE_RAW_SPINLOCK(lk_dbg_lock);
static struct lk_dbg_msg lk_dbg_ring[LK_DBG_RING_SIZE];
static unsigned int lk_dbg_head;
static unsigned int lk_dbg_tail;

static void lk_dbg_work_fn(struct work_struct *work)
{
	struct lk_dbg_msg msg;
	unsigned long flags;

	for (;;) {
		raw_spin_lock_irqsave(&lk_dbg_lock, flags);
		if (lk_dbg_tail == lk_dbg_head) {
			raw_spin_unlock_irqrestore(&lk_dbg_lock, flags);
			break;
		}
		msg = lk_dbg_ring[lk_dbg_tail % LK_DBG_RING_SIZE];
		lk_dbg_tail++;
		raw_spin_unlock_irqrestore(&lk_dbg_lock, flags);

		if (msg.grp_idx < LK_GRP_TYPES && msg.type < LK_STAT_LOCK_TYPES)
			pr_info_ratelimited("[oplus_locking] grp=%s lock=%s wait=%lluns\n",
					    group_str[msg.grp_idx], lock_str[msg.type],
					    msg.time_ns);
	}
}

static DECLARE_WORK(lk_dbg_work, lk_dbg_work_fn);

static void lk_dbg_irq_fn(struct irq_work *work)
{
	schedule_work(&lk_dbg_work);
}

static DEFINE_IRQ_WORK(lk_dbg_irq_work, lk_dbg_irq_fn);

static void lk_defer_debug_log(int grp_idx, int type, u64 time_ns)
{
	unsigned long flags;
	bool kick = false;

	raw_spin_lock_irqsave(&lk_dbg_lock, flags);
	if (lk_dbg_head - lk_dbg_tail < LK_DBG_RING_SIZE) {
		lk_dbg_ring[lk_dbg_head % LK_DBG_RING_SIZE] = (struct lk_dbg_msg){
			.grp_idx = (u8)grp_idx,
			.type = (u8)type,
			.time_ns = time_ns,
		};
		lk_dbg_head++;
		kick = true;
	}
	raw_spin_unlock_irqrestore(&lk_dbg_lock, flags);

	if (kick)
		irq_work_queue(&lk_dbg_irq_work);
}

void handle_wait_stats(int type, u64 time_ns)
{
	struct lk_track_stat *ts;
	unsigned long addr[LK_TOP_DEPTH] = {};
	int grp_idx, lvl, naddrs;

	if (type < 0 || type >= LK_STAT_LOCK_TYPES)
		return;

	grp_idx = lk_task_group(current);
	ts = &stats_info[grp_idx][type];
	atomic_inc(&ts->total_nr);
	atomic64_add((s64)time_ns, &ts->total_time);

	lvl = lk_exceed_level(grp_idx, type, time_ns);
	if (lvl < 0)
		return;

	atomic_inc(&ts->level[lvl]);
	atomic64_add((s64)time_ns, &ts->exp_total_time);

	if (locking_opt_debug(LK_DEBUG_PRINTK) && lvl >= LK_HIGH_THRES)
		lk_defer_debug_log(grp_idx, type, time_ns);

	naddrs = stack_trace_save(addr, ARRAY_SIZE(addr), 2);
	if (naddrs > 0) {
		lk_record_top(type, grp_idx, addr, naddrs);
		if (lvl == LK_FATAL_THRES && grp_idx <= LK_GRP_RT)
			lk_record_fatal(type, grp_idx, time_ns, addr, naddrs);
	}
}

static void lk_wait_event(const void *lock, int stat_type, int rel_type,
			  bool start)
{
	struct lk_wait_bucket *b;
	unsigned long flags;
	u32 active = 0;
	u64 now, delta = 0;
	int i, empty = -1, stale = -1, other = -1, grp = LK_GRP_OT;
	u64 oldest_other = U64_MAX;
	bool need_stat, need_rel, need_osq;

	if (!lock || !locking_opt_ready())
		return;

	need_stat = locking_opt_enable(LK_MONITOR_ENABLE);
	need_rel = krn_reliab_enabled();
	need_osq = locking_opt_enable(LK_OSQ_ENABLE);
	if (start && !need_stat && !need_rel && !need_osq)
		return;
	if (!start && !need_stat && !need_rel && !need_osq &&
	    !atomic_read(&lk_wait_active_slots))
		return;

	b = &lk_wait_table[hash_ptr(lock, LK_WAIT_BITS)];
	now = ktime_get_mono_fast_ns();

	raw_spin_lock_irqsave(&b->guard, flags);
	if (start) {
		grp = lk_task_group(current);
		for (i = 0; i < LK_WAIT_SLOTS; i++) {
			struct lk_wait_slot *s = &b->slots[i];

			if (!s->task) {
				if (empty < 0)
					empty = i;
				continue;
			}
			if (s->lock == lock)
				active++;
			if (stale < 0 && now >= s->start_ns &&
			    now - s->start_ns > LK_WAIT_STALE_NS)
				stale = i;
			if (grp != LK_GRP_OT && !s->ux_or_rt &&
			    s->start_ns < oldest_other) {
				oldest_other = s->start_ns;
				other = i;
			}
		}
		if (empty < 0)
			empty = stale >= 0 ? stale : other;
		if (empty >= 0) {
			struct lk_wait_slot *s = &b->slots[empty];
			bool was_empty = !s->task;

			if (s->task && s->lock == lock)
				active--;
			s->lock = lock;
			s->task = current;
			s->birth = current->start_boottime;
			s->start_ns = now;
			s->group = (u8)grp;
			s->type = (u8)stat_type;
			s->ux_or_rt = (grp != LK_GRP_OT);
			if (was_empty)
				atomic_inc(&lk_wait_active_slots);
			active++;
		} else {
			atomic64_inc(&lk_wait_dropped);
		}
	} else {
		for (i = 0; i < LK_WAIT_SLOTS; i++) {
			struct lk_wait_slot *s = &b->slots[i];

			if (s->task == current &&
			    s->birth == current->start_boottime &&
			    s->lock == lock && s->type == stat_type) {
				if (now >= s->start_ns)
					delta = now - s->start_ns;
				grp = s->group;
				s->task = NULL;
				s->lock = NULL;
				s->ux_or_rt = false;
				atomic_dec(&lk_wait_active_slots);
				break;
			}
		}
	}
	raw_spin_unlock_irqrestore(&b->guard, flags);

	if (start) {
		if (need_rel)
			krn_reliab_record_wait(rel_type, active);
		return;
	}

	if (need_stat && delta)
		handle_wait_stats(stat_type, delta);
}

static void lk_mutex_wait_start(void *unused, struct mutex *lock)
{
	lk_wait_event(lock, LK_STAT_MUTEX, LK_REL_MUTEX, true);
}

static void lk_mutex_wait_finish(void *unused, struct mutex *lock)
{
	lk_wait_event(lock, LK_STAT_MUTEX, LK_REL_MUTEX, false);
}

static void lk_rwsem_read_wait_start(void *unused, struct rw_semaphore *sem)
{
	lk_wait_event(sem, LK_STAT_RWSEM_READ, LK_REL_RWSEM, true);
}

static void lk_rwsem_read_wait_finish(void *unused, struct rw_semaphore *sem)
{
	lk_wait_event(sem, LK_STAT_RWSEM_READ, LK_REL_RWSEM, false);
}

static void lk_rwsem_write_wait_start(void *unused, struct rw_semaphore *sem)
{
	lk_wait_event(sem, LK_STAT_RWSEM_WRITE, LK_REL_RWSEM, true);
}

static void lk_rwsem_write_wait_finish(void *unused, struct rw_semaphore *sem)
{
	lk_wait_event(sem, LK_STAT_RWSEM_WRITE, LK_REL_RWSEM, false);
}

static void lk_snapshot_stats(struct lk_stats_snap *snap, bool clear)
{
	int g, t, l;

	for (g = 0; g < LK_GRP_TYPES; g++) {
		for (t = 0; t < LK_STAT_LOCK_TYPES; t++) {
			struct lk_track_stat *ts = &stats_info[g][t];

			for (l = 0; l < LK_MAX_THRES; l++) {
				int v = clear ? atomic_xchg(&ts->level[l], 0) :
						atomic_read(&ts->level[l]);
				snap->level[g][t][l] = (u32)max(v, 0);
			}
			snap->total_nr[g][t] = (u32)max(
				clear ? atomic_xchg(&ts->total_nr, 0) :
					atomic_read(&ts->total_nr),
				0);
			snap->total_time[g][t] = (u64)(clear ?
				atomic64_xchg(&ts->total_time, 0) :
				atomic64_read(&ts->total_time));
			snap->exp_total_time[g][t] = (u64)(clear ?
				atomic64_xchg(&ts->exp_total_time, 0) :
				atomic64_read(&ts->exp_total_time));
		}
	}
}

static void lk_seq_stats_snap(struct seq_file *m,
			      const struct lk_stats_snap *snap)
{
	int g, t;

	for (g = 0; g < LK_GRP_TYPES; g++) {
		seq_printf(m, "%s-{", group_str[g]);
		for (t = 0; t < LK_STAT_LOCK_TYPES; t++) {
			seq_printf(m, "%s%s:[%u,%u,%u,%u,%llu,%llu]",
				   t ? "," : "", lock_str[t],
				   snap->level[g][t][0],
				   snap->level[g][t][1],
				   snap->level[g][t][2],
				   snap->total_nr[g][t],
				   snap->total_time[g][t],
				   snap->exp_total_time[g][t]);
		}
		seq_puts(m, "}\n");
	}
}

static int lk_stats_show(struct seq_file *m, void *v)
{
	struct lk_stats_snap *snap;

	(void)v;

	snap = kzalloc(sizeof(*snap), GFP_KERNEL);
	if (!snap)
		return -ENOMEM;
	lk_snapshot_stats(snap, false);
	lk_seq_stats_snap(m, snap);
	kfree(snap);
	return 0;
}

static int lk_stats_rclear_show(struct seq_file *m, void *v)
{
	struct lk_stats_snap *snap = m->private;

	(void)v;

	if (!snap)
		return -EINVAL;
	lk_seq_stats_snap(m, snap);
	return 0;
}

static int lk_stats_rclear_open(struct inode *inode, struct file *file)
{
	struct lk_stats_snap *snap;
	struct seq_file *m;
	int ret;

	(void)inode;

	if (!locking_opt_ready() || !lk_proc_allowed())
		return -EACCES;
	snap = kzalloc(sizeof(*snap), GFP_KERNEL);
	if (!snap)
		return -ENOMEM;
	ret = single_open(file, lk_stats_rclear_show, snap);
	if (ret) {
		kfree(snap);
		return ret;
	}
	/* Consume exactly once per open, not on seq_file retries. */
	lk_snapshot_stats(snap, true);
	m = file->private_data;
	m->private = snap;
	return 0;
}

static int lk_stats_rclear_release(struct inode *inode, struct file *file)
{
	struct seq_file *m = file->private_data;

	kfree(m->private);
	return single_release(inode, file);
}

static int lk_per_lock_show(struct seq_file *m, void *v)
{
	int type = (int)(unsigned long)m->private;
	int g;

	(void)v;

	if (type < 0 || type >= LK_STAT_LOCK_TYPES)
		return -EINVAL;

	seq_printf(m, "%-12s%-12s%-12s%-12s%-12s%-16s%-16s\n",
		   " ", "low", "high", "fatal", "total_nr",
		   "total_time_ns", "exp_total_ns");
	for (g = 0; g < LK_GRP_TYPES; g++) {
		struct lk_track_stat *ts = &stats_info[g][type];

		seq_printf(m, "%-12s%-12d%-12d%-12d%-12d%-16lld%-16lld\n",
			   group_str[g],
			   atomic_read(&ts->level[LK_LOW_THRES]),
			   atomic_read(&ts->level[LK_HIGH_THRES]),
			   atomic_read(&ts->level[LK_FATAL_THRES]),
			   atomic_read(&ts->total_nr),
			   atomic64_read(&ts->total_time),
			   atomic64_read(&ts->exp_total_time));
	}
	if (type == LK_STAT_FUTEX_ART || type == LK_STAT_FUTEX_GC_COND ||
	    type == LK_STAT_OSQ_RWSEM_READ)
		seq_puts(m, "# sleep/rspin duration hooks not exported in P4 symvers\n");
	return 0;
}

static int lk_fatal_show(struct seq_file *m, void *v)
{
	struct lk_fatal_entry *copy;
	unsigned long flags;
	int t, i, k;

	(void)v;

	copy = kmalloc_array(LK_FATAL_MAX, sizeof(*copy), GFP_KERNEL);
	if (!copy)
		return -ENOMEM;

	for (t = 0; t < LK_STAT_LOCK_TYPES; t++) {
		struct lk_fatal_ring *r = &fatal_rings[t];

		raw_spin_lock_irqsave(&r->lock, flags);
		memcpy(copy, r->entries, LK_FATAL_MAX * sizeof(*copy));
		raw_spin_unlock_irqrestore(&r->lock, flags);

		seq_printf(m, "%s-{", lock_str[t]);
		for (i = 0; i < LK_FATAL_MAX; i++) {
			struct lk_fatal_entry *e = &copy[i];

			if (!e->valid)
				continue;
			seq_printf(m,
				   "[stamp:%llu,wait_time:%llu,wait_type:%u,"
				   "waiter_tid:%d,waiter_pid:%d,grp_type:%s,"
				   "waiter_comm:%s,msg:",
				   e->timestamp, e->wait_time, e->wait_type,
				   e->waiter_tid, e->waiter_tgid,
				   group_str[min_t(unsigned int, e->grp_type,
						   LK_GRP_TYPES - 1)],
				   e->comm);
			for (k = 0; k < e->naddrs; k++) {
				seq_printf(m, "%ps%s", (void *)e->addr[k],
					   (k + 1 < e->naddrs) ? " <- " : "],");
			}
			if (!e->naddrs)
				seq_puts(m, "],");
		}
		seq_puts(m, "}\n");
	}
	kfree(copy);
	return 0;
}

struct lk_top_snap {
	u64 cnt;
	u8 naddrs;
	u8 type;
	u8 grp_idx;
	unsigned long addr[LK_TOP_DEPTH];
};

static int lk_top_cmp(const void *a, const void *b)
{
	const struct lk_top_snap *x = a;
	const struct lk_top_snap *y = b;

	if (y->cnt > x->cnt)
		return 1;
	if (y->cnt < x->cnt)
		return -1;
	return 0;
}

static int lk_top_show(struct seq_file *m, void *v)
{
	struct lk_top_snap *snaps;
	unsigned int cnt[LK_GRP_TYPES] = {};
	unsigned long flags;
	unsigned int i, n;
	int g, k;

	(void)v;

	snaps = kvcalloc(LK_TOP_POOL_SIZE, sizeof(*snaps), GFP_KERNEL);
	if (!snaps)
		return -ENOMEM;

	raw_spin_lock_irqsave(&top_lock, flags);
	n = top_pool_used;
	for (i = 0; i < n && top_pool; i++) {
		struct lk_top_node *p = &top_pool[i];
		int grp = p->grp_idx;
		unsigned int idx;

		if (grp >= LK_GRP_TYPES || cnt[grp] >= LK_TOP_PER_GRP)
			continue;
		idx = (unsigned int)grp * LK_TOP_PER_GRP + cnt[grp]++;
		snaps[idx].cnt = p->cnt;
		snaps[idx].naddrs = p->naddrs;
		snaps[idx].type = p->type;
		snaps[idx].grp_idx = p->grp_idx;
		memcpy(snaps[idx].addr, p->addr, sizeof(snaps[idx].addr));
	}
	raw_spin_unlock_irqrestore(&top_lock, flags);

	seq_printf(m, "%-10s%-18s%-10s%s\n",
		   "group", "locktype", "counts", "trace_function");
	for (g = 0; g < LK_GRP_TYPES; g++) {
		struct lk_top_snap *base = &snaps[g * LK_TOP_PER_GRP];

		sort(base, cnt[g], sizeof(*base), lk_top_cmp, NULL);
		for (i = 0; i < LK_TOP_SHOW_NUM && i < cnt[g]; i++) {
			struct lk_top_snap *s = &base[i];

			seq_printf(m, "%-10s%-18s%-10llu",
				   group_str[s->grp_idx],
				   lock_str[min_t(unsigned int, s->type,
						  LK_STAT_LOCK_TYPES - 1)],
				   s->cnt);
			for (k = 0; k < s->naddrs; k++) {
				seq_printf(m, "%ps%s", (void *)s->addr[k],
					   (k + 1 < s->naddrs) ? " <- " : "\n");
			}
			if (!s->naddrs)
				seq_putc(m, '\n');
		}
		seq_putc(m, '\n');
	}
	seq_printf(m, "total_hash_nodes %u %u %u dropped_waits %lld\n",
		   cnt[0], cnt[1], cnt[2], atomic64_read(&lk_wait_dropped));
	kvfree(snaps);
	return 0;
}

static int lk_thres_show(struct seq_file *m, void *v)
{
	int g, t;

	(void)v;

	seq_puts(m, "Usage: echo <group> <lock_type> <low|high|fatal> <us> > lock_thres_ctrl\n");
	seq_printf(m, "%-20s%-15s%-15s%-15s\n",
		   "lock-type", "low(us)", "high(us)", "fatal(us)");
	for (g = 0; g < LK_GRP_TYPES; g++) {
		seq_printf(m, "\n%s:\n", group_str[g]);
		for (t = 0; t < LK_STAT_LOCK_TYPES; t++) {
			seq_printf(m, "%-20s%-15u%-15u%-15u\n",
				   lock_str[t],
				   (unsigned int)(READ_ONCE(thres_ns[g][t][LK_LOW_THRES]) / NSEC_PER_USEC),
				   (unsigned int)(READ_ONCE(thres_ns[g][t][LK_HIGH_THRES]) / NSEC_PER_USEC),
				   (unsigned int)(READ_ONCE(thres_ns[g][t][LK_FATAL_THRES]) / NSEC_PER_USEC));
		}
	}
	return 0;
}

static ssize_t lk_thres_write(struct file *file, const char __user *ubuf,
			      size_t count, loff_t *ppos)
{
	static const char * const lvl_str[LK_MAX_THRES] = {
		"low", "high", "fatal",
	};
	char kbuf[64], grp[16], lock[24], level[16], extra[2];
	unsigned int val_us;
	int i, j, k;

	(void)file;
	(void)ppos;

	if (!locking_opt_ready() || !lk_proc_allowed())
		return -EACCES;
	if (count < 1 || count >= sizeof(kbuf))
		return -EINVAL;
	if (copy_from_user(kbuf, ubuf, count))
		return -EFAULT;
	if (memchr(kbuf, '\0', count))
		return -EINVAL;
	kbuf[count] = '\0';

	if (sscanf(kbuf, "%15s %23s %15s %u %1s", grp, lock, level, &val_us, extra) != 4)
		return -EINVAL;
	if (val_us < 1U || val_us > LK_THRES_MAX_US)
		return -ERANGE;

	for (i = 0; i < LK_GRP_TYPES; i++) {
		if (!strcmp(grp, group_str[i]))
			break;
	}
	if (i == LK_GRP_TYPES)
		return -EINVAL;

	for (j = 0; j < LK_STAT_LOCK_TYPES; j++) {
		if (!strcmp(lock, lock_str[j]))
			break;
	}
	if (j == LK_STAT_LOCK_TYPES)
		return -EINVAL;

	for (k = 0; k < LK_MAX_THRES; k++) {
		if (!strcmp(level, lvl_str[k]))
			break;
	}
	if (k == LK_MAX_THRES)
		return -EINVAL;

	WRITE_ONCE(thres_ns[i][j][k], val_us * (unsigned int)NSEC_PER_USEC);
	return (ssize_t)count;
}

static int lk_futex_stats_show(struct seq_file *m, void *v)
{
	(void)v;
	futex_stats_show_seq(m);
	return 0;
}

static int lk_rwsem_trylock_show(struct seq_file *m, void *v)
{
	u64 u, r, o;

	(void)v;
	rwsem_get_trylock_fail_stats(&u, &r, &o);
	seq_printf(m, "rwsem_read_trylock_failed ux %llu rt %llu other %llu\n",
		   u, r, o);
	return 0;
}

static int lk_ro_open_common(struct inode *inode, struct file *file,
			     int (*show)(struct seq_file *, void *))
{
	if (!locking_opt_ready() || !lk_proc_allowed())
		return -EACCES;
	return single_open(file, show, pde_data(inode));
}

static ssize_t lk_seq_read_auth(struct file *file, char __user *buf,
				size_t count, loff_t *ppos)
{
	if (!lk_proc_allowed())
		return -EACCES;
	return seq_read(file, buf, count, ppos);
}

#define DEFINE_LK_RO_OPS(name, show_fn)					\
static int name##_open(struct inode *inode, struct file *file)		\
{									\
	return lk_ro_open_common(inode, file, show_fn);			\
}									\
static const struct proc_ops name##_ops = {				\
	.proc_open	= name##_open,					\
	.proc_read	= lk_seq_read_auth,				\
	.proc_lseek	= seq_lseek,					\
	.proc_release	= single_release,				\
}

DEFINE_LK_RO_OPS(lk_stats, lk_stats_show);
DEFINE_LK_RO_OPS(lk_per_lock, lk_per_lock_show);
DEFINE_LK_RO_OPS(lk_fatal, lk_fatal_show);
DEFINE_LK_RO_OPS(lk_top, lk_top_show);
DEFINE_LK_RO_OPS(lk_futex_stats, lk_futex_stats_show);
DEFINE_LK_RO_OPS(lk_rwsem_trylock, lk_rwsem_trylock_show);

static const struct proc_ops lk_stats_rclear_ops = {
	.proc_open	= lk_stats_rclear_open,
	.proc_read	= lk_seq_read_auth,
	.proc_lseek	= seq_lseek,
	.proc_release	= lk_stats_rclear_release,
};

static int lk_thres_open(struct inode *inode, struct file *file)
{
	return lk_ro_open_common(inode, file, lk_thres_show);
}

static const struct proc_ops lk_thres_ops = {
	.proc_open	= lk_thres_open,
	.proc_read	= lk_seq_read_auth,
	.proc_write	= lk_thres_write,
	.proc_lseek	= seq_lseek,
	.proc_release	= single_release,
};

#define LK_LSTAT_PROC_COUNT 12
static struct proc_dir_entry *lstat_procs[LK_LSTAT_PROC_COUNT];

int kern_lstat_init_state(void)
{
	unsigned int i;

	atomic_set(&lk_wait_active_slots, 0);
	for (i = 0; i < LK_WAIT_BUCKETS; i++)
		raw_spin_lock_init(&lk_wait_table[i].guard);
	for (i = 0; i < LK_STAT_LOCK_TYPES; i++)
		raw_spin_lock_init(&fatal_rings[i].lock);
	for (i = 0; i < LK_TOP_BUCKETS; i++)
		INIT_HLIST_HEAD(&top_buckets[i]);

	top_pool = kvcalloc(LK_TOP_POOL_SIZE, sizeof(*top_pool), GFP_KERNEL);
	if (!top_pool)
		return -ENOMEM;
	top_pool_used = 0;
	memset(top_grp_cnt, 0, sizeof(top_grp_cnt));
	return 0;
}

void kern_lstat_free(void)
{
	struct lk_top_node *pool;
	unsigned long flags;
	unsigned int i;

	irq_work_sync(&lk_dbg_irq_work);
	cancel_work_sync(&lk_dbg_work);

	raw_spin_lock_irqsave(&top_lock, flags);
	pool = top_pool;
	top_pool = NULL;
	top_pool_used = 0;
	memset(top_grp_cnt, 0, sizeof(top_grp_cnt));
	for (i = 0; i < LK_TOP_BUCKETS; i++)
		INIT_HLIST_HEAD(&top_buckets[i]);
	raw_spin_unlock_irqrestore(&top_lock, flags);

	kvfree(pool);
}

int kern_lstat_register_hooks(void)
{
	int ret;

	ret = register_trace_android_vh_mutex_wait_start(
		lk_mutex_wait_start, NULL);
	if (ret)
		return ret;
	ret = register_trace_android_vh_mutex_wait_finish(
		lk_mutex_wait_finish, NULL);
	if (ret)
		goto err_m_start;
	ret = register_trace_android_vh_rwsem_read_wait_start(
		lk_rwsem_read_wait_start, NULL);
	if (ret)
		goto err_m_fin;
	ret = register_trace_android_vh_rwsem_read_wait_finish(
		lk_rwsem_read_wait_finish, NULL);
	if (ret)
		goto err_r_start;
	ret = register_trace_android_vh_rwsem_write_wait_start(
		lk_rwsem_write_wait_start, NULL);
	if (ret)
		goto err_r_fin;
	ret = register_trace_android_vh_rwsem_write_wait_finish(
		lk_rwsem_write_wait_finish, NULL);
	if (ret)
		goto err_w_start;

	return 0;

err_w_start:
	unregister_trace_android_vh_rwsem_write_wait_start(
		lk_rwsem_write_wait_start, NULL);
err_r_fin:
	unregister_trace_android_vh_rwsem_read_wait_finish(
		lk_rwsem_read_wait_finish, NULL);
err_r_start:
	unregister_trace_android_vh_rwsem_read_wait_start(
		lk_rwsem_read_wait_start, NULL);
err_m_fin:
	unregister_trace_android_vh_mutex_wait_finish(
		lk_mutex_wait_finish, NULL);
err_m_start:
	unregister_trace_android_vh_mutex_wait_start(
		lk_mutex_wait_start, NULL);
	tracepoint_synchronize_unregister();
	return ret;
}

void kern_lstat_unregister_hooks(void)
{
	unregister_trace_android_vh_rwsem_write_wait_finish(
		lk_rwsem_write_wait_finish, NULL);
	unregister_trace_android_vh_rwsem_write_wait_start(
		lk_rwsem_write_wait_start, NULL);
	unregister_trace_android_vh_rwsem_read_wait_finish(
		lk_rwsem_read_wait_finish, NULL);
	unregister_trace_android_vh_rwsem_read_wait_start(
		lk_rwsem_read_wait_start, NULL);
	unregister_trace_android_vh_mutex_wait_finish(
		lk_mutex_wait_finish, NULL);
	unregister_trace_android_vh_mutex_wait_start(
		lk_mutex_wait_start, NULL);
}

int kern_lstat_create_procs(void)
{
	static const struct {
		const char *path;
		umode_t mode;
		const struct proc_ops *ops;
		unsigned long data;
	} specs[LK_LSTAT_PROC_COUNT] = {
		{ "oplus_locking/kern_lock_stats", 0440, &lk_stats_ops, 0 },
		{ "oplus_locking/kern_lock_stats_rclear", 0440, &lk_stats_rclear_ops, 0 },
		{ "oplus_locking/fatal_lock_stats", 0440, &lk_fatal_ops, 0 },
		{ "oplus_locking/lock_thres_ctrl", 0660, &lk_thres_ops, 0 },
		{ "oplus_locking/top_lock_stats", 0440, &lk_top_ops, 0 },
		{ "oplus_locking/lock_stats/osq_mutex", 0440, &lk_per_lock_ops, LK_STAT_OSQ_MUTEX },
		{ "oplus_locking/lock_stats/osq_rwsem_read", 0440, &lk_per_lock_ops, LK_STAT_OSQ_RWSEM_READ },
		{ "oplus_locking/lock_stats/osq_rwsem_write", 0440, &lk_per_lock_ops, LK_STAT_OSQ_RWSEM_WRITE },
		{ "oplus_locking/lock_stats/futex_art", 0440, &lk_per_lock_ops, LK_STAT_FUTEX_ART },
		{ "oplus_locking/lock_stats/futex_gc_cond", 0440, &lk_per_lock_ops, LK_STAT_FUTEX_GC_COND },
		{ "oplus_locking/lock_stats/futex_stats", 0440, &lk_futex_stats_ops, 0 },
		{ "oplus_locking/lock_stats/rwsem_trylock", 0440, &lk_rwsem_trylock_ops, 0 },
	};
	int i;

	for (i = 0; i < LK_LSTAT_PROC_COUNT; i++) {
		lstat_procs[i] = lk_proc_create_file(
			specs[i].path, specs[i].mode, specs[i].ops,
			(void *)specs[i].data);
		if (!lstat_procs[i]) {
			kern_lstat_remove_procs();
			return -ENOENT;
		}
	}
	return 0;
}

void kern_lstat_remove_procs(void)
{
	int i;

	for (i = LK_LSTAT_PROC_COUNT - 1; i >= 0; i--) {
		proc_remove(lstat_procs[i]);
		lstat_procs[i] = NULL;
	}
}
