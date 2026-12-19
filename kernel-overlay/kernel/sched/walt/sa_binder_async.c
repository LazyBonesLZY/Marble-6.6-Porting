// SPDX-License-Identifier: GPL-2.0-only
/*
 * Marble P1 Binder sync & async UX inheritance and async priority queuing.
 *
 * CRITICAL 6.6 INVARIANT: drivers/android/binder.c already uses bit 0 of
 * binder_transaction::android_oem_data1 (BINDER_TXN_OEM_UI_INHERIT_RT).
 * All async UX metadata is bit-packed strictly in bits 1..15, never overwriting bit 0.
 */
#include <linux/atomic.h>
#include <linux/marble_sa.h>
#include <linux/proc_fs.h>
#include <linux/seq_file.h>
#include <linux/uaccess.h>
#include <uapi/linux/android/binder.h>
#include <trace/hooks/binder.h>
#include "../../../drivers/android/binder_internal.h"
#include "sa_internal.h"

/* Bit 0 is reserved by Marble binder.c (BINDER_TXN_OEM_UI_INHERIT_RT). */
#define MBUX_ASYNC_ENABLE	BIT_ULL(1)
#define MBUX_INSERT_HEAD	BIT_ULL(2)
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
	u8 depth;
	u64 tag;

	if (!tr || !t || !READ_ONCE(marble_sa.enabled) || !READ_ONCE(async_ux_enable))
		return;
	if (!(tr->flags & TF_ONE_WAY))
		return;
	prio = marble_sa_ux_prio(current);
	if (prio < 0)
		return;
	depth = marble_sa_inherit_depth(current);
	if (depth >= MSA_INH_DEPTH_MAX)
		return;

	tag = MBUX_ASYNC_ENABLE | MBUX_INSERT_HEAD |
	      (((u64)min_t(unsigned int, prio, MSA_PRIO_MAX)) << MBUX_PRIO_SHIFT) |
	      (((u64)depth) << MBUX_DEPTH_SHIFT);
	t->android_oem_data1 |= tag;
	atomic64_inc(&stat_async_tagged);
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
	oem = t->android_oem_data1;
	if (!(oem & MBUX_INSERT_HEAD))
		return;
	if (!list_empty(&w->entry))
		return;

	/* Insert ahead of non-UX async work, preserving FIFO among UX async items. */
	list_for_each_entry(pos, head, entry) {
		if (pos->type == BINDER_WORK_TRANSACTION) {
			struct binder_transaction *pt =
				container_of(pos, struct binder_transaction, work);
			if ((pt->android_oem_data1 & MBUX_INSERT_HEAD) &&
			    mbux_prio(pt->android_oem_data1) >= mbux_prio(oem))
				continue;
		}
		list_add_tail(&w->entry, &pos->entry);
		*enqueue_task = false;
		atomic64_inc(&stat_async_head_insert);
		return;
	}
}

static void sb_binder_proc_txn_finish(void *unused, struct binder_proc *proc,
				      struct binder_transaction *t,
				      struct task_struct *binder_th_task,
				      bool pending_async, bool sync)
{
	u64 oem;

	if (sync || pending_async || !t || !binder_th_task ||
	    !READ_ONCE(marble_sa.enabled) || !READ_ONCE(async_ux_enable))
		return;
	oem = t->android_oem_data1;
	if (!(oem & MBUX_ASYNC_ENABLE))
		return;
	marble_sa_set_inherit_ux(binder_th_task, MSA_INH_BINDER_ASYNC,
				 mbux_prio(oem), mbux_depth(oem));
	atomic64_inc(&stat_async_inherited);
}

static void sb_binder_set_priority(void *unused, struct binder_transaction *t,
				   struct task_struct *task)
{
	struct task_struct *from;
	int prio;
	u8 depth;

	if (!t || !task || !READ_ONCE(marble_sa.enabled) || !READ_ONCE(sync_ux_enable))
		return;
	if (t->flags & TF_ONE_WAY)
		return;
	if (!t->from || !t->from->task)
		return;
	from = t->from->task;
	prio = marble_sa_ux_prio(from);
	if (prio < 0)
		return;
	depth = marble_sa_inherit_depth(from);
	if (depth >= MSA_INH_DEPTH_MAX)
		return;
	marble_sa_set_inherit_ux(task, MSA_INH_BINDER, (u8)prio, depth);
	atomic64_inc(&stat_sync_inherited);
}

static void sb_binder_restore_priority(void *unused, struct binder_transaction *t,
				       struct task_struct *task)
{
	if (!task)
		return;
	if (marble_sa_is_inherited(task))
		marble_sa_unset_inherit_ux(task, MSA_INH_BINDER);
}

static void sb_binder_txn_received(void *unused, struct binder_transaction *t,
				   struct binder_proc *proc, struct binder_thread *thread,
				   uint32_t cmd)
{
	u64 oem;

	if (!t || !(t->flags & TF_ONE_WAY) || !READ_ONCE(marble_sa.enabled) ||
	    !READ_ONCE(async_ux_enable))
		return;
	oem = t->android_oem_data1;
	if (!(oem & MBUX_ASYNC_ENABLE))
		return;
	marble_sa_set_inherit_ux(current, MSA_INH_BINDER_ASYNC,
				 mbux_prio(oem), mbux_depth(oem));
}

static void sb_binder_buffer_release(void *unused, struct binder_proc *proc,
				     struct binder_thread *thread,
				     struct binder_buffer *buffer, bool has_transaction)
{
	if (!buffer || !buffer->async_transaction)
		return;
	if (marble_sa_is_inherited(current))
		marble_sa_unset_inherit_ux(current, MSA_INH_BINDER_ASYNC);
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
	ret = register_trace_android_vh_binder_proc_transaction_finish(sb_binder_proc_txn_finish, NULL);
	if (ret)
		goto err_fin;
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
	unregister_trace_android_vh_binder_proc_transaction_finish(sb_binder_proc_txn_finish, NULL);
err_fin:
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
	proc_remove(binder_dir);
	binder_dir = NULL;
	unregister_trace_android_vh_binder_buffer_release(sb_binder_buffer_release, NULL);
	unregister_trace_android_vh_binder_transaction_received(sb_binder_txn_received, NULL);
	unregister_trace_android_vh_binder_restore_priority(sb_binder_restore_priority, NULL);
	unregister_trace_android_vh_binder_set_priority(sb_binder_set_priority, NULL);
	unregister_trace_android_vh_binder_proc_transaction_finish(sb_binder_proc_txn_finish, NULL);
	unregister_trace_android_vh_binder_special_task(sb_binder_special_task, NULL);
	unregister_trace_android_vh_alloc_oem_binder_struct(sb_alloc_oem_binder_struct, NULL);
	tracepoint_synchronize_unregister();
}

struct proc_dir_entry *marble_sa_binder_proc_dir(void)
{
	return READ_ONCE(binder_dir);
}
EXPORT_SYMBOL_GPL(marble_sa_binder_proc_dir);
