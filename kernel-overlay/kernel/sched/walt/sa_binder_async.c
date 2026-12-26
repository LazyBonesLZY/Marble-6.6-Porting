// SPDX-License-Identifier: GPL-2.0-only
/*
 * Marble P1 Binder sync & async UX inheritance and async priority queuing.
 *
 * CRITICAL 6.6 INVARIANT: drivers/android/binder.c already uses bit 0 of
 * binder_transaction::android_oem_data1 (BINDER_TXN_OEM_UI_INHERIT_RT).
 * All async UX metadata is bit-packed strictly in bits 1..15, never overwriting bit 0.
 */
#include <linux/atomic.h>
#include <linux/hash.h>
#include <linux/marble_sa.h>
#include <linux/pid.h>
#include <linux/proc_fs.h>
#include <linux/sched/task.h>
#include <linux/seq_file.h>
#include <linux/spinlock.h>
#include <linux/timekeeping.h>
#include <linux/uaccess.h>
#include <uapi/linux/android/binder.h>
#include <trace/hooks/binder.h>
#include "../../../drivers/android/binder_internal.h"
#include "sa_internal.h"

/* Bit 0 is reserved by Marble binder.c (BINDER_TXN_OEM_UI_INHERIT_RT). */
#define MBUX_ASYNC_ENABLE	BIT_ULL(1)
#define MBUX_INSERT_HEAD	BIT_ULL(2)
#define MBUX_SYNC_INHERITED	BIT_ULL(3)
#define MBUX_ASYNC_INHERITED	BIT_ULL(4)
#define MBUX_MULTI_LEVEL	BIT_ULL(5)
#define MBUX_PRIO_SHIFT		8U
#define MBUX_PRIO_MASK		GENMASK_ULL(11, 8)
#define MBUX_DEPTH_SHIFT	12U
#define MBUX_DEPTH_MASK		GENMASK_ULL(15, 12)

static u32 async_ux_enable = 1;
static u32 sync_ux_enable = 1;
static atomic64_t stat_async_tagged;
static atomic64_t stat_async_head_insert;
static atomic64_t stat_async_inherited;
static atomic64_t stat_sync_inherited;

static struct proc_dir_entry *binder_dir;

/*
 * Track sa_binder_async's own MSA_INH_BINDER_ASYNC grants so we never
 * double-decrement grants owned by oplus_bsp_binder_strategy (binder_sched.c).
 */
#define SB_ASYNC_BITS	5
#define SB_ASYNC_WAYS	4

struct sb_async_slot {
	struct pid *pid;
	u64 start_time;
	u64 grant_ns;
	u8 count;
	bool used;
	bool multi_relay;
};

static DEFINE_RAW_SPINLOCK(sb_async_lock);
static struct sb_async_slot sb_async_tbl[1U << SB_ASYNC_BITS][SB_ASYNC_WAYS];
static atomic_t sb_async_active = ATOMIC_INIT(0);

static void sb_async_unset_pid(struct pid *pid, u64 start_time, u8 cnt)
{
	struct task_struct *t;

	if (!pid)
		return;
	if (cnt) {
		rcu_read_lock();
		t = pid_task(pid, PIDTYPE_PID);
		if (t && t->start_time == start_time) {
			while (cnt-- > 0)
				marble_sa_unset_inherit_ux(t, MSA_INH_BINDER_ASYNC);
			marble_sa_set_binder_multi_relay(t, false);
		}
		rcu_read_unlock();
	}
	put_pid(pid);
}

static bool sb_async_grant(struct task_struct *task, u8 prio, u8 depth, bool multi_relay)
{
	struct pid *tpid;
	struct sb_async_slot *bucket;
	struct sb_async_slot *slot = NULL;
	struct sb_async_slot *stale = NULL;
	struct pid *evict_pid = NULL;
	u64 evict_start = 0;
	u8 evict_cnt = 0;
	bool keep_ref = false;
	u64 now = ktime_get_mono_fast_ns();
	unsigned long flags;
	int i;

	tpid = get_task_pid(task, PIDTYPE_PID);
	if (!tpid)
		return false;
	bucket = sb_async_tbl[hash_ptr(tpid, SB_ASYNC_BITS)];

	raw_spin_lock_irqsave(&sb_async_lock, flags);
	for (i = 0; i < SB_ASYNC_WAYS; i++) {
		if (bucket[i].used && bucket[i].pid == tpid &&
		    bucket[i].start_time == task->start_time) {
			slot = &bucket[i];
			break;
		}
		if (!slot && !bucket[i].used)
			slot = &bucket[i];
		else if (bucket[i].used && now > bucket[i].grant_ns &&
			 now - bucket[i].grant_ns > 30ULL * NSEC_PER_SEC &&
			 (!stale || bucket[i].grant_ns < stale->grant_ns))
			stale = &bucket[i];
	}
	if (!slot && stale) {
		evict_pid = stale->pid;
		evict_start = stale->start_time;
		evict_cnt = stale->count;
		slot = stale;
		slot->pid = NULL;
		slot->count = 0;
		slot->used = false;
		slot->multi_relay = false;
		atomic_dec(&sb_async_active);
	}
	if (!slot || slot->count >= 15) {
		raw_spin_unlock_irqrestore(&sb_async_lock, flags);
		put_pid(tpid);
		return false;
	}
	if (!slot->used) {
		slot->pid = tpid;
		slot->used = true;
		slot->multi_relay = false;
		atomic_inc(&sb_async_active);
		keep_ref = true;
	}
	slot->start_time = task->start_time;
	slot->grant_ns = now;
	slot->count++;
	if (multi_relay)
		slot->multi_relay = true;
	if (evict_pid && evict_cnt) {
		struct task_struct *old_t;

		rcu_read_lock();
		old_t = pid_task(evict_pid, PIDTYPE_PID);
		if (old_t && old_t->start_time == evict_start) {
			while (evict_cnt-- > 0)
				marble_sa_unset_inherit_ux(old_t, MSA_INH_BINDER_ASYNC);
			marble_sa_set_binder_multi_relay(old_t, false);
		}
		rcu_read_unlock();
	}
	marble_sa_set_inherit_ux(task, MSA_INH_BINDER_ASYNC, prio, depth);
	if (multi_relay)
		marble_sa_set_binder_multi_relay(task, true);
	raw_spin_unlock_irqrestore(&sb_async_lock, flags);

	if (!keep_ref)
		put_pid(tpid);
	if (evict_pid)
		put_pid(evict_pid);
	return true;
}

static void sb_async_release(struct task_struct *task, bool drain_all)
{
	struct pid *tpid;
	struct sb_async_slot *bucket;
	struct pid *rel_pid = NULL;
	unsigned long flags;
	bool clear_relay = false;
	u8 to_unset = 0;
	int i;

	if (!atomic_read(&sb_async_active))
		return;

	rcu_read_lock();
	tpid = rcu_dereference(task->thread_pid);
	if (!tpid) {
		rcu_read_unlock();
		return;
	}
	bucket = sb_async_tbl[hash_ptr(tpid, SB_ASYNC_BITS)];

	raw_spin_lock_irqsave(&sb_async_lock, flags);
	for (i = 0; i < SB_ASYNC_WAYS; i++) {
		if (!bucket[i].used || bucket[i].pid != tpid ||
		    bucket[i].start_time != task->start_time)
			continue;
		if (drain_all) {
			to_unset = bucket[i].count;
			bucket[i].count = 0;
			bucket[i].used = false;
			clear_relay = bucket[i].multi_relay;
			bucket[i].multi_relay = false;
			rel_pid = bucket[i].pid;
			bucket[i].pid = NULL;
			atomic_dec(&sb_async_active);
		} else if (bucket[i].count > 0) {
			to_unset = 1;
			bucket[i].count--;
			if (bucket[i].count == 0) {
				bucket[i].used = false;
				clear_relay = bucket[i].multi_relay;
				bucket[i].multi_relay = false;
				rel_pid = bucket[i].pid;
				bucket[i].pid = NULL;
				atomic_dec(&sb_async_active);
			}
		}
		break;
	}
	while (to_unset-- > 0)
		marble_sa_unset_inherit_ux(task, MSA_INH_BINDER_ASYNC);
	if (clear_relay)
		marble_sa_set_binder_multi_relay(task, false);
	raw_spin_unlock_irqrestore(&sb_async_lock, flags);
	rcu_read_unlock();

	if (rel_pid)
		put_pid(rel_pid);
}

static inline u8 mbux_prio(u64 oem)
{
	return (u8)((oem & MBUX_PRIO_MASK) >> MBUX_PRIO_SHIFT);
}

static inline u8 mbux_depth(u64 oem)
{
	return (u8)((oem & MBUX_DEPTH_MASK) >> MBUX_DEPTH_SHIFT);
}

static void sb_alloc_oem_binder_struct(void *unused, struct binder_transaction_data *tr,
				       struct binder_transaction *t, struct binder_proc *proc)
{
	int prio;
	u8 depth, bflag;
	bool relay;
	u64 tag;

	if (!tr || !t || !READ_ONCE(marble_sa.enabled) || !READ_ONCE(async_ux_enable))
		return;
	if (!(tr->flags & TF_ONE_WAY))
		return;
	prio = marble_sa_ux_prio(current);
	bflag = marble_sa_binder_ux_flag(current);
	relay = marble_sa_binder_multi_relay(current) &&
		(marble_sa_inherit_word(current) & MSA_INH_MASK(MSA_INH_BINDER_ASYNC)) != 0;
	if (prio < 0 && !bflag && !relay)
		return;
	depth = marble_sa_inherit_depth(current);
	if (depth >= MSA_INH_DEPTH_MAX)
		return;

	/*
	 * ColorOS ASYNC_UX_ENABLE_ENQUEUE=1, INSERT_QUEUE=2, MULTI_LEVEL=3.
	 * Only mode 2 head-inserts; mode 3 enqueues normally and relays async
	 * UX to 2nd-hop receivers within MSA_INH_DEPTH_MAX.
	 */
	tag = MBUX_ASYNC_ENABLE;
	if (prio >= 0 || bflag == 2U)
		tag |= MBUX_INSERT_HEAD;
	if (bflag == 3U || relay) {
		tag |= MBUX_MULTI_LEVEL;
		if (bflag != 2U &&
		    !(marble_sa_system_ux(marble_sa_wts(current)) & (MSA_TYPES | MSA_SWIFT)))
			tag &= ~MBUX_INSERT_HEAD;
	}
	if (prio < 0)
		prio = 2; /* Match donor SA_TYPE_HEAVY default. */
	tag |= (((u64)min_t(unsigned int, prio, MSA_PRIO_MAX)) << MBUX_PRIO_SHIFT) |
	       (((u64)depth) << MBUX_DEPTH_SHIFT);
	{
		u64 old = READ_ONCE(t->android_oem_data1);

		while (!try_cmpxchg64(&t->android_oem_data1, &old, old | tag))
			;
	}
	atomic64_inc(&stat_async_tagged);
}

static inline bool mbux_oem_test_and_set(struct binder_transaction *t, u64 bit)
{
	u64 old = READ_ONCE(t->android_oem_data1);

	do {
		if (old & bit)
			return false;
	} while (!try_cmpxchg64(&t->android_oem_data1, &old, old | bit));
	return true;
}

static inline bool mbux_oem_test_and_clear(struct binder_transaction *t, u64 bit)
{
	u64 old = READ_ONCE(t->android_oem_data1);

	do {
		if (!(old & bit))
			return false;
	} while (!try_cmpxchg64(&t->android_oem_data1, &old, old & ~bit));
	return true;
}

static void sb_binder_special_task(void *unused, struct binder_transaction *t,
				   struct binder_proc *proc, struct binder_thread *thread,
				   struct binder_work *w, struct list_head *head,
				   bool sync, bool *enqueue_task)
{
	struct binder_work *pos;
	u64 oem;

	if (sync || !w || !head || !enqueue_task || !*enqueue_task ||
	    !READ_ONCE(marble_sa.enabled) || !READ_ONCE(async_ux_enable))
		return;
	/* At binder.c:4391, t may be NULL when dequeuing from node->async_todo. */
	if (!t) {
		if (w->type != BINDER_WORK_TRANSACTION)
			return;
		t = container_of(w, struct binder_transaction, work);
	}
	oem = READ_ONCE(t->android_oem_data1);
	if (!(oem & MBUX_INSERT_HEAD))
		return;
	if (!list_empty(&w->entry))
		return;

	/* Insert ahead of non-UX async work, preserving FIFO among UX async items. */
	list_for_each_entry(pos, head, entry) {
		if (pos->type == BINDER_WORK_TRANSACTION) {
			struct binder_transaction *pt =
				container_of(pos, struct binder_transaction, work);
			u64 pt_oem = READ_ONCE(pt->android_oem_data1);

			if ((pt_oem & MBUX_INSERT_HEAD) &&
			    mbux_prio(pt_oem) >= mbux_prio(oem))
				continue;
		}
		list_add_tail(&w->entry, &pos->entry);
		*enqueue_task = false;
		atomic64_inc(&stat_async_head_insert);
		return;
	}
}

static void sb_binder_set_priority(void *unused, struct binder_transaction *t,
				   struct task_struct *task)
{
	int prio = -1;
	u8 depth = MSA_INH_DEPTH_MAX;

	if (!t || !task || !READ_ONCE(marble_sa.enabled) || !READ_ONCE(sync_ux_enable))
		return;
	if ((t->flags & TF_ONE_WAY) || (READ_ONCE(t->android_oem_data1) & MBUX_SYNC_INHERITED))
		return;
	spin_lock(&t->lock);
	if (t->from && t->from->task) {
		prio = marble_sa_ux_prio(t->from->task);
		depth = marble_sa_inherit_depth(t->from->task);
	}
	spin_unlock(&t->lock);
	if (prio < 0 || depth >= MSA_INH_DEPTH_MAX)
		return;
	if (!mbux_oem_test_and_set(t, MBUX_SYNC_INHERITED))
		return;
	marble_sa_set_inherit_ux(task, MSA_INH_BINDER, (u8)prio, depth);
	atomic64_inc(&stat_sync_inherited);
}

static void sb_binder_restore_priority(void *unused, struct binder_transaction *t,
				       struct task_struct *task)
{
	u64 inh;

	if (!task)
		return;
	if (t) {
		if (mbux_oem_test_and_clear(t, MBUX_SYNC_INHERITED))
			marble_sa_unset_inherit_ux(task, MSA_INH_BINDER);
		return;
	}
	/* Idle return (binder.c:5058): drain any leftover sync binder UX grants. */
	inh = marble_sa_inherit_word(task);
	if (inh & MSA_INH_MASK(MSA_INH_BINDER)) {
		u32 cnt = (u32)((inh & MSA_INH_MASK(MSA_INH_BINDER)) >>
				MSA_INH_SHIFT(MSA_INH_BINDER));

		while (cnt-- > 0)
			marble_sa_unset_inherit_ux(task, MSA_INH_BINDER);
	}
	sb_async_release(task, true);
}

static void sb_binder_txn_received(void *unused, struct binder_transaction *t,
				   struct binder_proc *proc, struct binder_thread *thread,
				   uint32_t cmd)
{
	u64 oem;

	if (!t || !(t->flags & TF_ONE_WAY) || !READ_ONCE(marble_sa.enabled) ||
	    !READ_ONCE(async_ux_enable))
		return;
	oem = READ_ONCE(t->android_oem_data1);
	if (!(oem & MBUX_ASYNC_ENABLE) || (oem & MBUX_ASYNC_INHERITED))
		return;
	if (mbux_oem_test_and_set(t, MBUX_ASYNC_INHERITED)) {
		struct task_struct *dst = (thread && thread->task) ? thread->task : current;

		if (sb_async_grant(dst, mbux_prio(oem), mbux_depth(oem),
				   (oem & MBUX_MULTI_LEVEL) != 0))
			atomic64_inc(&stat_async_inherited);
		else
			mbux_oem_test_and_clear(t, MBUX_ASYNC_INHERITED);
	}
}

static void sb_binder_buffer_release(void *unused, struct binder_proc *proc,
				     struct binder_thread *thread,
				     struct binder_buffer *buffer, bool has_transaction)
{
	if (!buffer || !buffer->async_transaction)
		return;
	sb_async_release((thread && thread->task) ? thread->task : current, false);
}

enum sb_node { SB_ASYNC_EN, SB_SYNC_EN, SB_STS };

static int sb_show(struct seq_file *m, void *unused)
{
	enum sb_node node = (unsigned long)m->private;

	if (!msa_privileged())
		return -EPERM;
	switch (node) {
	case SB_ASYNC_EN:
		seq_printf(m, "%u\n", READ_ONCE(async_ux_enable));
		break;
	case SB_SYNC_EN:
		seq_printf(m, "%u\n", READ_ONCE(sync_ux_enable));
		break;
	case SB_STS:
		seq_printf(m, "async_tagged=%lld async_head_insert=%lld async_inherited=%lld sync_inherited=%lld\n",
			   atomic64_read(&stat_async_tagged),
			   atomic64_read(&stat_async_head_insert),
			   atomic64_read(&stat_async_inherited),
			   atomic64_read(&stat_sync_inherited));
		break;
	}
	return 0;
}

static int sb_open(struct inode *inode, struct file *file)
{
	return single_open(file, sb_show, pde_data(inode));
}

static ssize_t sb_write(struct file *file, const char __user *buf, size_t count, loff_t *pos)
{
	enum sb_node node = (unsigned long)pde_data(file_inode(file));
	char text[16];
	u32 val;

	if (!msa_privileged() || node == SB_STS)
		return -EPERM;
	if (!count || count >= sizeof(text))
		return -EINVAL;
	if (copy_from_user(text, buf, count))
		return -EFAULT;
	if (memchr(text, '\0', count))
		return -EINVAL;
	text[count] = '\0';
	if (kstrtou32(strim(text), 10, &val) || val > 1)
		return -EINVAL;
	if (node == SB_ASYNC_EN)
		WRITE_ONCE(async_ux_enable, val);
	else
		WRITE_ONCE(sync_ux_enable, val);
	return count;
}

static const struct proc_ops sb_ops = {
	.proc_open = sb_open,
	.proc_read = seq_read,
	.proc_write = sb_write,
	.proc_lseek = seq_lseek,
	.proc_release = single_release,
};

int sa_binder_async_init(void)
{
	struct proc_dir_entry *e;
	int ret = -ENOMEM;

	binder_dir = proc_mkdir("oplus_binder", NULL);
	if (!binder_dir)
		return -ENOMEM;

	e = proc_create_data("async_ux_enable", 0660, binder_dir, &sb_ops, (void *)SB_ASYNC_EN);
	if (!e)
		goto err_proc;
	proc_set_user(e, GLOBAL_ROOT_UID, KGIDT_INIT(1000));

	e = proc_create_data("sync_ux_enable", 0660, binder_dir, &sb_ops, (void *)SB_SYNC_EN);
	if (!e)
		goto err_proc;
	proc_set_user(e, GLOBAL_ROOT_UID, KGIDT_INIT(1000));

	e = proc_create_data("async_ux_sts", 0440, binder_dir, &sb_ops, (void *)SB_STS);
	if (!e)
		goto err_proc;
	proc_set_user(e, GLOBAL_ROOT_UID, KGIDT_INIT(1000));

	ret = register_trace_android_vh_alloc_oem_binder_struct(sb_alloc_oem_binder_struct, NULL);
	if (ret)
		goto err_proc;
	ret = register_trace_android_vh_binder_special_task(sb_binder_special_task, NULL);
	if (ret)
		goto err_spec;
	ret = register_trace_android_vh_binder_set_priority(sb_binder_set_priority, NULL);
	if (ret)
		goto err_setp;
	ret = register_trace_android_vh_binder_restore_priority(sb_binder_restore_priority, NULL);
	if (ret)
		goto err_rest;
	ret = register_trace_android_vh_binder_transaction_received(sb_binder_txn_received, NULL);
	if (ret)
		goto err_recv;
	ret = register_trace_android_vh_binder_buffer_release(sb_binder_buffer_release, NULL);
	if (ret)
		goto err_rel;
	return 0;

err_rel:
	unregister_trace_android_vh_binder_transaction_received(sb_binder_txn_received, NULL);
err_recv:
	unregister_trace_android_vh_binder_restore_priority(sb_binder_restore_priority, NULL);
err_rest:
	unregister_trace_android_vh_binder_set_priority(sb_binder_set_priority, NULL);
err_setp:
	unregister_trace_android_vh_binder_special_task(sb_binder_special_task, NULL);
err_spec:
	unregister_trace_android_vh_alloc_oem_binder_struct(sb_alloc_oem_binder_struct, NULL);
	tracepoint_synchronize_unregister();
err_proc:
	proc_remove(binder_dir);
	binder_dir = NULL;
	return ret ?: -ENOMEM;
}

void sa_binder_async_exit(void)
{
	struct sb_async_slot batch[SB_ASYNC_WAYS];
	unsigned int b, w, n;
	unsigned long flags;

	proc_remove(binder_dir);
	binder_dir = NULL;
	unregister_trace_android_vh_binder_buffer_release(sb_binder_buffer_release, NULL);
	unregister_trace_android_vh_binder_transaction_received(sb_binder_txn_received, NULL);
	unregister_trace_android_vh_binder_restore_priority(sb_binder_restore_priority, NULL);
	unregister_trace_android_vh_binder_set_priority(sb_binder_set_priority, NULL);
	unregister_trace_android_vh_binder_special_task(sb_binder_special_task, NULL);
	unregister_trace_android_vh_alloc_oem_binder_struct(sb_alloc_oem_binder_struct, NULL);
	tracepoint_synchronize_unregister();

	for (b = 0; b < (1U << SB_ASYNC_BITS); b++) {
		n = 0;
		raw_spin_lock_irqsave(&sb_async_lock, flags);
		for (w = 0; w < SB_ASYNC_WAYS; w++) {
			if (sb_async_tbl[b][w].used && sb_async_tbl[b][w].pid)
				batch[n++] = sb_async_tbl[b][w];
			memset(&sb_async_tbl[b][w], 0, sizeof(sb_async_tbl[b][w]));
		}
		raw_spin_unlock_irqrestore(&sb_async_lock, flags);

		while (n-- > 0)
			sb_async_unset_pid(batch[n].pid, batch[n].start_time, batch[n].count);
	}
	atomic_set(&sb_async_active, 0);
}

struct proc_dir_entry *marble_sa_binder_proc_dir(void)
{
	return READ_ONCE(binder_dir);
}
EXPORT_SYMBOL_GPL(marble_sa_binder_proc_dir);
