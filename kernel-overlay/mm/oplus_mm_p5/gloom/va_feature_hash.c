// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2018-2020 Oplus. All rights reserved.
 */

#include <linux/mm.h>
#include <linux/export.h>
#include <linux/slab.h>
#include <linux/init.h>
#include <linux/rculist.h>
#include <linux/rcupdate.h>
#include <linux/hash.h>
#include <linux/types.h>
#include <linux/cache.h>
#include <linux/spinlock_types.h>
#include <linux/pid_namespace.h>
#include <linux/init_task.h>
#include <linux/syscalls.h>
#include <linux/proc_ns.h>
#include <linux/proc_fs.h>
#include <linux/anon_inodes.h>
#include <linux/sched/signal.h>
#include <linux/sched/task.h>

#include "va_feature_hash.h"
#include "reserve_area.h"

#define HASH_TABLE_SHIFT 5
#define pid_va_feature_hashfn(nr, ns)	\
	hash_long((unsigned long)nr + (unsigned long)ns, HASH_TABLE_SHIFT)

static struct hlist_head *pid_va_feature_hash;
static __cacheline_aligned_in_smp DEFINE_SPINLOCK(pidhash_lock);
static atomic_t gloom_entry_count = ATOMIC_INIT(0);

int pid_va_feature_hash_init(void)
{
	size_t size = sizeof(*pid_va_feature_hash) * (1U << HASH_TABLE_SHIFT);
	struct hlist_head *tbl;

	tbl = kzalloc(size, GFP_KERNEL);
	if (!tbl) {
		pr_err("gloom [kzalloc_debug] %s alloc failed!\n", __func__);
		return -ENOMEM;
	}

	WRITE_ONCE(pid_va_feature_hash, tbl);
	pr_info("gloom pid_va_feature_hash_init succeed!\n");

	return 0;
}

void pid_va_feature_hash_deinit(void)
{
	int i;
	unsigned long flags;
	struct hlist_head *tbl;
	struct va_metadata *data;
	struct hlist_node *tmp;

	spin_lock_irqsave(&pidhash_lock, flags);
	tbl = pid_va_feature_hash;
	WRITE_ONCE(pid_va_feature_hash, NULL);
	atomic_set(&gloom_entry_count, 0);
	if (tbl) {
		for (i = 0; i < (1 << HASH_TABLE_SHIFT); i++) {
			hlist_for_each_entry_safe(data, tmp, &tbl[i],
						  pid_chain) {
				hlist_del_rcu(&data->pid_chain);
				kfree_rcu(data, rcu);
			}
		}
	}
	spin_unlock_irqrestore(&pidhash_lock, flags);
	if (!tbl)
		return;
	synchronize_rcu();
	rcu_barrier();
	kfree(tbl);
	pr_info("gloom pid_va_feature_hash_deinit succeed!\n");
}

void oplus_gloom_va_feature_add_hash(pid_t pid, struct va_metadata *data)
{
	struct hlist_head *tbl;
	struct hlist_head *head;
	struct va_metadata *cur;
	unsigned long flags;

	spin_lock_irqsave(&pidhash_lock, flags);
	tbl = pid_va_feature_hash;
	if (unlikely(!tbl)) {
		spin_unlock_irqrestore(&pidhash_lock, flags);
		kfree(data);
		return;
	}
	head = &tbl[pid_va_feature_hashfn(pid, task_active_pid_ns(current))];
	hlist_for_each_entry(cur, head, pid_chain) {
		if (cur->nr == pid) {
			hlist_replace_rcu(&cur->pid_chain, &data->pid_chain);
			spin_unlock_irqrestore(&pidhash_lock, flags);
			kfree_rcu(cur, rcu);
			return;
		}
	}
	hlist_add_head_rcu(&data->pid_chain, head);
	atomic_inc(&gloom_entry_count);
	spin_unlock_irqrestore(&pidhash_lock, flags);
}

struct va_metadata *oplus_gloom_va_feature_search_hash(pid_t pid)
{
	struct hlist_head *tbl;
	struct va_metadata *data;

	if (likely(!atomic_read(&gloom_entry_count)))
		return NULL;
	tbl = READ_ONCE(pid_va_feature_hash);
	if (unlikely(!tbl))
		return NULL;
	hlist_for_each_entry_rcu(data,
			&tbl[pid_va_feature_hashfn(pid, task_active_pid_ns(current))],
			pid_chain)
		if (data->nr == pid)
			return data;

	return NULL;
}

void oplus_gloom_va_feature_delete_hash_and_trigger_event(pid_t pid, struct mm_struct *mm)
{
	struct hlist_head *tbl;
	struct va_metadata *data, *first_match = NULL;
	struct hlist_node *tmp;
	unsigned long flags;

	if (likely(!atomic_read(&gloom_entry_count)))
		return;
	spin_lock_irqsave(&pidhash_lock, flags);
	tbl = pid_va_feature_hash;
	if (unlikely(!tbl)) {
		spin_unlock_irqrestore(&pidhash_lock, flags);
		return;
	}
	hlist_for_each_entry_safe(data, tmp,
			&tbl[pid_va_feature_hashfn(pid, task_active_pid_ns(current))],
			pid_chain) {
		if (data->nr != pid)
			continue;

		hlist_del_rcu(&data->pid_chain);
		atomic_dec_if_positive(&gloom_entry_count);
		if (!first_match)
			first_match = data;
		else
			kfree_rcu(data, rcu);
	}
	spin_unlock_irqrestore(&pidhash_lock, flags);

	if (first_match) {
		trigger_svm_oom_event(first_match, mm, false, false);
		kfree_rcu(first_match, rcu);
	}
}
