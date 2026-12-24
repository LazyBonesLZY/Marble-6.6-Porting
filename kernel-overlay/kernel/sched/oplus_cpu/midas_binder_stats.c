// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2020-2021 Oplus. All rights reserved.
 *
 * Marble Linux 6.6 port of OnePlusOSS midas/v2/binder_stats_dev.c (/dev/binder_stats).
 * Preserves the exact ColorOS userspace ioctl/mmap ABI while fixing Linux 6.6
 * APIs (1-arg class_create, struct binder_transaction * tracehook signature),
 * lockless idle fast path, VMA refcounting, bounded handle map, and clean teardown.
 */

#define pr_fmt(fmt) KBUILD_MODNAME " %s: " fmt, __func__

#include <linux/atomic.h>
#include <linux/cdev.h>
#include <linux/compat.h>
#include <linux/cred.h>
#include <linux/device.h>
#include <linux/errno.h>
#include <linux/fs.h>
#include <linux/hashtable.h>
#include <linux/kernel.h>
#include <linux/list.h>
#include <linux/mm.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/rcupdate.h>
#include <linux/sched.h>
#include <linux/slab.h>
#include <linux/spinlock.h>
#include <linux/string.h>
#include <linux/tracepoint.h>
#include <linux/uaccess.h>
#include <linux/user_namespace.h>
#include <linux/vmalloc.h>
#include <trace/hooks/binder.h>
#include "midas_internal.h"

#define BINDER_STATS_CTL_VERSION_CODE		1

#define BINDER_STATS_CTL_GET_VERSION		100
#define BINDER_STATS_CTL_ENABLE			101
#define BINDER_STATS_CTL_UPDATE			102
#define BINDER_STATS_CTL_CFG_CLEAR		110
#define BINDER_STATS_CTL_CFG_MAX_ITEM		111
#define BINDER_STATS_CTL_CFG_SVR_FILTER_NAME	112
#define BINDER_STATS_CTL_CFG_SVR_FILTER_PROC_COMM 113
#define BINDER_STATS_CTL_CFG_SVR_FILTER_UID	114
#define BINDER_STATS_CTL_CFG_ENABLE_BINDER_COMM	115
#define BINDER_STATS_CTL_SRVMGR_INT		120
#define BINDER_STATS_CTL_SRVMGR_SET_HANDLE_NAME	121

#define OPLUS_MAX_SERVICE_NAME_LEN		32
#define BINDER_STATS_MAX_COUNT_LIMIT		32768
#define BINDER_STATS_DEFAULT_MAX_COUNT		4096
#define BINDER_STATS_HASH_ORDER			9
#define BINDER_STATS_FILTER_LIMIT_MAX		128
#define BINDER_STATS_HANDLE_LIMIT_MAX		4096

struct binder_notify {
	struct task_struct *caller_task;
	struct task_struct *binder_task;
	char service_name[OPLUS_MAX_SERVICE_NAME_LEN];
	bool pending_async;
};

struct binder_stats_item {
	char caller_proc_comm[TASK_COMM_LEN];
	int caller_pid;
	int caller_tgid;
	int caller_uid;
	char caller_comm[TASK_COMM_LEN];
	char service_name[OPLUS_MAX_SERVICE_NAME_LEN];
	char binder_proc_comm[TASK_COMM_LEN];
	int binder_pid;
	int binder_tgid;
	int binder_uid;
	char binder_comm[TASK_COMM_LEN];
	unsigned int call_count;
};

struct binder_stats {
	unsigned int max_item_cnt;
	unsigned int valid_item_cnt;
	struct binder_stats_item items[];
};

struct binder_stats_item_ref {
	struct hlist_node hentry;
	struct binder_stats_item *item;
};

struct binder_stats_filter_srv_name {
	char service_name[OPLUS_MAX_SERVICE_NAME_LEN];
	bool interesting;
};

struct binder_stats_filter_proc_comm {
	char comm[TASK_COMM_LEN];
	bool interesting;
};

struct binder_stats_filter_uid {
	int uid;
	bool interesting;
};

struct binder_stats_handle_name {
	int handle;
	char service_name[OPLUS_MAX_SERVICE_NAME_LEN];
};

struct binder_stats_filter_srv_name_node {
	struct hlist_node hentry;
	char service_name[OPLUS_MAX_SERVICE_NAME_LEN];
	bool interesting;
};

struct binder_stats_filter_proc_comm_node {
	struct hlist_node hentry;
	char comm[TASK_COMM_LEN];
	bool interesting;
};

struct binder_stats_filter_uid_node {
	struct hlist_node hentry;
	int uid;
	bool interesting;
};

struct binder_stats_handle_name_node {
	struct hlist_node hentry_handle;
	struct hlist_node hentry_debug_id;
	int handle;
	int node_debug_id;
	bool in_debug_id_hash;
	char service_name[OPLUS_MAX_SERVICE_NAME_LEN];
};

struct binder_stats_user_context {
	struct list_head list_node;
	int enable;
	int max_item_cnt;
	unsigned int alloc_item_cnt;
	size_t buf_size;
	struct binder_stats *binder_stats_buf_0;
	struct binder_stats *binder_stats_buf_1;
	struct binder_stats_item_ref *kernel_binder_stats_refs;
	DECLARE_HASHTABLE(kernel_binder_stats_hash, BINDER_STATS_HASH_ORDER);
	struct binder_stats *kernel_binder_stats;
	struct binder_stats *user_binder_stats;
	int user_mmap_count;
	spinlock_t buf_lock;

	int enable_binder_comm;
	DECLARE_HASHTABLE(intre_srv_name_hash, BINDER_STATS_HASH_ORDER);
	bool has_intr_srv_name;
	bool has_unintr_srv_name;
	DECLARE_HASHTABLE(intre_proc_comm_hash, BINDER_STATS_HASH_ORDER);
	bool has_intr_proc_comm;
	bool has_unintr_proc_comm;
	DECLARE_HASHTABLE(intre_uid_hash, BINDER_STATS_HASH_ORDER);
	bool has_intr_uid;
	bool has_unintr_uid;
};

struct binder_stats_driver {
	dev_t dev;
	struct cdev cdev;
	struct class *dev_class;
	struct device *device;
	struct mutex lock;
	int version_code;
	bool cdev_added;
	bool hooks_registered;
	bool initialized;

	struct list_head user_list_head;
	atomic_t active_users;
	spinlock_t user_list_lock;

	DECLARE_HASHTABLE(handle_name_hash, BINDER_STATS_HASH_ORDER);
	DECLARE_HASHTABLE(debug_id_name_hash, BINDER_STATS_HASH_ORDER);
	unsigned int handle_cnt;
	int srvmgr_tgid;
	spinlock_t srv_name_lock;
};

static struct binder_stats_driver g_binder_stats_driver;

static inline u32 bs_hash_bytes(u32 h, const char *s, size_t max_len)
{
	size_t i;

	for (i = 0; i < max_len && s[i] != '\0'; i++) {
		h ^= (u8)s[i];
		h *= 16777619U;
	}
	return h;
}

static inline u32 bs_hash_str(const char *s, size_t max_len)
{
	return bs_hash_bytes(2166136261U, s, max_len);
}

static inline u32 bs_hash_notify(const struct binder_notify *bn, int enable_binder_comm)
{
	u32 h = 2166136261U;

	h = bs_hash_bytes(h, bn->caller_task->comm, TASK_COMM_LEN);
	if (enable_binder_comm == 1)
		h = bs_hash_bytes(h, bn->binder_task->comm, TASK_COMM_LEN);
	h = bs_hash_bytes(h, bn->service_name, OPLUS_MAX_SERVICE_NAME_LEN);
	return h;
}

static inline bool bs_hash_match(const struct binder_notify *bn,
				 const struct binder_stats_item *item,
				 int enable_binder_comm)
{
	struct task_struct *caller_proc = bn->caller_task->group_leader ?: bn->caller_task;
	struct task_struct *binder_proc = bn->binder_task->group_leader ?: bn->binder_task;

	if (strncmp(item->caller_comm, bn->caller_task->comm, TASK_COMM_LEN) ||
	    strncmp(item->caller_proc_comm, caller_proc->comm, TASK_COMM_LEN) ||
	    strncmp(item->service_name, bn->service_name, OPLUS_MAX_SERVICE_NAME_LEN) ||
	    strncmp(item->binder_proc_comm, binder_proc->comm, TASK_COMM_LEN))
		return false;

	if (enable_binder_comm == 1 &&
	    strncmp(item->binder_comm, bn->binder_task->comm, TASK_COMM_LEN))
		return false;

	return true;
}

static inline int bs_task_uid(struct task_struct *tsk)
{
	int uid;

	rcu_read_lock();
	uid = from_kuid_munged(&init_user_ns, task_uid(tsk));
	rcu_read_unlock();
	return uid;
}

static bool bs_interesting_filter(struct binder_stats_user_context *ctx,
				  const struct binder_notify *bn)
{
	bool interesting;
	struct task_struct *binder_proc;
	int binder_uid;
	struct binder_stats_filter_srv_name_node *srv_node;
	struct binder_stats_filter_proc_comm_node *comm_node;
	struct binder_stats_filter_uid_node *uid_node;

	binder_proc = bn->binder_task->group_leader ?: bn->binder_task;
	binder_uid = bs_task_uid(bn->binder_task);

	interesting = (!ctx->has_intr_srv_name &&
		       !ctx->has_intr_proc_comm &&
		       !ctx->has_intr_uid);

	hash_for_each_possible(ctx->intre_srv_name_hash, srv_node, hentry,
			       bs_hash_str(bn->service_name, OPLUS_MAX_SERVICE_NAME_LEN)) {
		if (!strncmp(srv_node->service_name, bn->service_name,
			     OPLUS_MAX_SERVICE_NAME_LEN)) {
			if (srv_node->interesting)
				interesting = true;
			else
				return false;
		}
	}

	hash_for_each_possible(ctx->intre_proc_comm_hash, comm_node, hentry,
			       bs_hash_str(binder_proc->comm, TASK_COMM_LEN)) {
		if (!strncmp(comm_node->comm, binder_proc->comm, TASK_COMM_LEN)) {
			if (comm_node->interesting)
				interesting = true;
			else
				return false;
		}
	}

	hash_for_each_possible(ctx->intre_uid_hash, uid_node, hentry,
			       (u32)binder_uid) {
		if (uid_node->uid == binder_uid)
			return uid_node->interesting;
	}

	return interesting;
}

static void store_binder_stats_to_kernel(const struct binder_notify *data)
{
	struct binder_stats_item *find_item;
	unsigned long flags, ctx_flags;
	struct binder_stats *kstats;
	struct binder_stats_item_ref *ref_node;
	struct binder_stats_user_context *ctx;
	struct task_struct *caller_task, *binder_task;
	struct task_struct *caller_proc, *binder_proc;
	u32 key;

	if (!data || !data->caller_task || !data->binder_task)
		return;

	caller_task = data->caller_task;
	binder_task = data->binder_task;
	caller_proc = caller_task->group_leader ?: caller_task;
	binder_proc = binder_task->group_leader ?: binder_task;

	spin_lock_irqsave(&g_binder_stats_driver.user_list_lock, flags);

	list_for_each_entry(ctx, &g_binder_stats_driver.user_list_head, list_node) {
		if (!ctx->kernel_binder_stats || !ctx->kernel_binder_stats_refs)
			continue;

		if (!bs_interesting_filter(ctx, data))
			continue;

		spin_lock_irqsave(&ctx->buf_lock, ctx_flags);

		kstats = ctx->kernel_binder_stats;
		key = bs_hash_notify(data, ctx->enable_binder_comm);
		find_item = NULL;

		hash_for_each_possible(ctx->kernel_binder_stats_hash, ref_node, hentry, key) {
			if (bs_hash_match(data, ref_node->item, ctx->enable_binder_comm)) {
				find_item = ref_node->item;
				break;
			}
		}

		if (find_item) {
			find_item->call_count++;
		} else if (kstats->valid_item_cnt < ctx->alloc_item_cnt) {
			unsigned int idx = kstats->valid_item_cnt;

			find_item = &kstats->items[idx];
			strscpy(find_item->caller_proc_comm, caller_proc->comm,
				sizeof(find_item->caller_proc_comm));
			find_item->caller_pid = task_pid_nr(caller_task);
			find_item->caller_tgid = task_tgid_nr(caller_task);
			find_item->caller_uid = bs_task_uid(caller_task);
			strscpy(find_item->caller_comm, caller_task->comm,
				sizeof(find_item->caller_comm));
			strscpy(find_item->service_name, data->service_name,
				sizeof(find_item->service_name));
			strscpy(find_item->binder_proc_comm, binder_proc->comm,
				sizeof(find_item->binder_proc_comm));
			find_item->binder_tgid = task_tgid_nr(binder_task);
			find_item->binder_uid = bs_task_uid(binder_task);

			if (ctx->enable_binder_comm == 1) {
				find_item->binder_pid = task_pid_nr(binder_task);
				strscpy(find_item->binder_comm, binder_task->comm,
					sizeof(find_item->binder_comm));
			} else {
				find_item->binder_pid = find_item->binder_tgid;
				strscpy(find_item->binder_comm, "binderTh",
					sizeof(find_item->binder_comm));
			}

			find_item->call_count = 1;

			ref_node = &ctx->kernel_binder_stats_refs[idx];
			ref_node->item = find_item;
			hash_add(ctx->kernel_binder_stats_hash, &ref_node->hentry, key);
			kstats->valid_item_cnt++;
		}

		spin_unlock_irqrestore(&ctx->buf_lock, ctx_flags);
	}

	spin_unlock_irqrestore(&g_binder_stats_driver.user_list_lock, flags);
}

static void binder_stats_clear_user_context(struct binder_stats_user_context *ctx)
{
	unsigned long flags;
	struct binder_stats_item_ref *ref_node;
	struct hlist_node *tmp;
	int bkt;

	spin_lock_irqsave(&g_binder_stats_driver.user_list_lock, flags);
	if (!list_empty(&ctx->list_node)) {
		list_del_init(&ctx->list_node);
		atomic_dec(&g_binder_stats_driver.active_users);
	}
	spin_unlock_irqrestore(&g_binder_stats_driver.user_list_lock, flags);

	hash_for_each_safe(ctx->kernel_binder_stats_hash, bkt, tmp, ref_node, hentry)
		hash_del(&ref_node->hentry);

	vfree(ctx->binder_stats_buf_1);
	vfree(ctx->kernel_binder_stats_refs);
	vfree(ctx->binder_stats_buf_0);

	ctx->binder_stats_buf_0 = NULL;
	ctx->binder_stats_buf_1 = NULL;
	ctx->kernel_binder_stats_refs = NULL;
	ctx->kernel_binder_stats = NULL;
	ctx->user_binder_stats = NULL;
	ctx->buf_size = 0;
	ctx->alloc_item_cnt = 0;
	ctx->enable = 0;
}

static int user_enable_binder_stats(struct binder_stats_user_context *ctx, int enable)
{
	unsigned long flags;
	unsigned int max_item_cnt = BINDER_STATS_DEFAULT_MAX_COUNT;
	size_t buf_size;

	if (enable != 0 && enable != 1)
		return -EINVAL;
	if (ctx->enable == enable)
		return -EINVAL;
	if (ctx->user_mmap_count > 0)
		return -EBUSY;

	if (enable == 1) {
		if (ctx->binder_stats_buf_0 || ctx->binder_stats_buf_1 ||
		    ctx->kernel_binder_stats_refs)
			return -EBUSY;

		if (ctx->max_item_cnt > 0)
			max_item_cnt = ctx->max_item_cnt;

		buf_size = PAGE_ALIGN(struct_size(ctx->binder_stats_buf_0, items, max_item_cnt));

		ctx->binder_stats_buf_0 = vmalloc_user(buf_size);
		if (!ctx->binder_stats_buf_0)
			goto fail;
		ctx->binder_stats_buf_0->max_item_cnt = max_item_cnt;
		ctx->binder_stats_buf_0->valid_item_cnt = 0;
		ctx->kernel_binder_stats = ctx->binder_stats_buf_0;

		ctx->kernel_binder_stats_refs =
			vmalloc_user((size_t)max_item_cnt * sizeof(struct binder_stats_item_ref));
		if (!ctx->kernel_binder_stats_refs)
			goto fail;

		hash_init(ctx->kernel_binder_stats_hash);

		ctx->binder_stats_buf_1 = vmalloc_user(buf_size);
		if (!ctx->binder_stats_buf_1)
			goto fail;
		ctx->binder_stats_buf_1->max_item_cnt = max_item_cnt;
		ctx->binder_stats_buf_1->valid_item_cnt = 0;
		ctx->user_binder_stats = ctx->binder_stats_buf_1;
		ctx->buf_size = buf_size;
		ctx->alloc_item_cnt = max_item_cnt;

		spin_lock_irqsave(&g_binder_stats_driver.user_list_lock, flags);
		list_add(&ctx->list_node, &g_binder_stats_driver.user_list_head);
		atomic_inc(&g_binder_stats_driver.active_users);
		spin_unlock_irqrestore(&g_binder_stats_driver.user_list_lock, flags);

		ctx->enable = 1;
		return 0;

fail:
		vfree(ctx->binder_stats_buf_1);
		vfree(ctx->kernel_binder_stats_refs);
		vfree(ctx->binder_stats_buf_0);
		ctx->binder_stats_buf_0 = NULL;
		ctx->binder_stats_buf_1 = NULL;
		ctx->kernel_binder_stats_refs = NULL;
		ctx->kernel_binder_stats = NULL;
		ctx->user_binder_stats = NULL;
		ctx->buf_size = 0;
		ctx->alloc_item_cnt = 0;
		return -ENOMEM;
	}

	if (!ctx->user_binder_stats || !ctx->kernel_binder_stats ||
	    !ctx->kernel_binder_stats_refs)
		return -EINVAL;

	binder_stats_clear_user_context(ctx);
	return 0;
}

static int user_update_binder_stats(struct binder_stats_user_context *ctx)
{
	int ret = 0;
	unsigned long flags;
	struct binder_stats *swap_tmp;
	struct binder_stats_item_ref *ref_node;
	struct hlist_node *tmp;
	int bkt;

	if (ctx->enable == 0)
		return -EINVAL;
	if (ctx->user_mmap_count > 0)
		return -EBUSY;

	spin_lock_irqsave(&ctx->buf_lock, flags);
	if (ctx->kernel_binder_stats && ctx->user_binder_stats) {
		swap_tmp = ctx->kernel_binder_stats;
		ctx->kernel_binder_stats = ctx->user_binder_stats;
		ctx->user_binder_stats = swap_tmp;

		ctx->kernel_binder_stats->max_item_cnt = ctx->alloc_item_cnt;
		ctx->kernel_binder_stats->valid_item_cnt = 0;
		hash_for_each_safe(ctx->kernel_binder_stats_hash, bkt, tmp, ref_node, hentry)
			hash_del(&ref_node->hentry);
	} else {
		ret = -EINVAL;
	}
	spin_unlock_irqrestore(&ctx->buf_lock, flags);

	return ret;
}

static int user_binder_stats_cfg_clear(struct binder_stats_user_context *ctx)
{
	struct binder_stats_filter_srv_name_node *srv_node;
	struct binder_stats_filter_proc_comm_node *comm_node;
	struct binder_stats_filter_uid_node *uid_node;
	struct hlist_node *tmp;
	int bkt;

	if (ctx->enable == 1)
		return -EBUSY;

	hash_for_each_safe(ctx->intre_srv_name_hash, bkt, tmp, srv_node, hentry) {
		hash_del(&srv_node->hentry);
		kfree(srv_node);
	}
	ctx->has_intr_srv_name = false;
	ctx->has_unintr_srv_name = false;

	hash_for_each_safe(ctx->intre_proc_comm_hash, bkt, tmp, comm_node, hentry) {
		hash_del(&comm_node->hentry);
		kfree(comm_node);
	}
	ctx->has_intr_proc_comm = false;
	ctx->has_unintr_proc_comm = false;

	hash_for_each_safe(ctx->intre_uid_hash, bkt, tmp, uid_node, hentry) {
		hash_del(&uid_node->hentry);
		kfree(uid_node);
	}
	ctx->has_intr_uid = false;
	ctx->has_unintr_uid = false;

	ctx->enable_binder_comm = 0;
	ctx->max_item_cnt = 0;

	return 0;
}

static int user_binder_stats_cfg_set_max_item_cnt(struct binder_stats_user_context *ctx,
						  int max_item_cnt)
{
	if (ctx->enable == 1)
		return -EBUSY;
	if (max_item_cnt < 0 || max_item_cnt > BINDER_STATS_MAX_COUNT_LIMIT)
		return -EINVAL;

	ctx->max_item_cnt = max_item_cnt;
	return 0;
}

static int user_binder_stats_cfg_set_enable_binder_comm(struct binder_stats_user_context *ctx,
							int enable_binder_comm)
{
	if (ctx->enable == 1)
		return -EBUSY;
	if (enable_binder_comm != 0 && enable_binder_comm != 1)
		return -EINVAL;

	ctx->enable_binder_comm = enable_binder_comm;
	return 0;
}

static int user_binder_stats_add_svr_name(struct binder_stats_user_context *ctx,
					  struct binder_stats_filter_srv_name *filter)
{
	int bkt, cur_cnt = 0;
	struct binder_stats_filter_srv_name_node *node;

	if (ctx->enable == 1)
		return -EBUSY;

	hash_for_each(ctx->intre_srv_name_hash, bkt, node, hentry)
		cur_cnt++;
	if (cur_cnt >= BINDER_STATS_FILTER_LIMIT_MAX)
		return -ENOSPC;

	node = kzalloc(sizeof(*node), GFP_KERNEL);
	if (!node)
		return -ENOMEM;

	filter->service_name[OPLUS_MAX_SERVICE_NAME_LEN - 1] = '\0';
	strscpy(node->service_name, filter->service_name, sizeof(node->service_name));
	node->interesting = filter->interesting;
	hash_add(ctx->intre_srv_name_hash, &node->hentry,
		 bs_hash_str(node->service_name, sizeof(node->service_name)));

	if (node->interesting)
		ctx->has_intr_srv_name = true;
	else
		ctx->has_unintr_srv_name = true;

	return 0;
}

static int user_binder_stats_add_proc_comm(struct binder_stats_user_context *ctx,
					   struct binder_stats_filter_proc_comm *filter)
{
	int bkt, cur_cnt = 0;
	struct binder_stats_filter_proc_comm_node *node;

	if (ctx->enable == 1)
		return -EBUSY;

	hash_for_each(ctx->intre_proc_comm_hash, bkt, node, hentry)
		cur_cnt++;
	if (cur_cnt >= BINDER_STATS_FILTER_LIMIT_MAX)
		return -ENOSPC;

	node = kzalloc(sizeof(*node), GFP_KERNEL);
	if (!node)
		return -ENOMEM;

	filter->comm[TASK_COMM_LEN - 1] = '\0';
	strscpy(node->comm, filter->comm, sizeof(node->comm));
	node->interesting = filter->interesting;
	hash_add(ctx->intre_proc_comm_hash, &node->hentry,
		 bs_hash_str(node->comm, sizeof(node->comm)));

	if (node->interesting)
		ctx->has_intr_proc_comm = true;
	else
		ctx->has_unintr_proc_comm = true;

	return 0;
}

static int user_binder_stats_add_uid(struct binder_stats_user_context *ctx,
				     const struct binder_stats_filter_uid *filter)
{
	int bkt, cur_cnt = 0;
	struct binder_stats_filter_uid_node *node;

	if (ctx->enable == 1)
		return -EBUSY;

	hash_for_each(ctx->intre_uid_hash, bkt, node, hentry)
		cur_cnt++;
	if (cur_cnt >= BINDER_STATS_FILTER_LIMIT_MAX)
		return -ENOSPC;

	node = kzalloc(sizeof(*node), GFP_KERNEL);
	if (!node)
		return -ENOMEM;

	node->uid = filter->uid;
	node->interesting = filter->interesting;
	hash_add(ctx->intre_uid_hash, &node->hentry, (u32)node->uid);

	if (node->interesting)
		ctx->has_intr_uid = true;
	else
		ctx->has_unintr_uid = true;

	return 0;
}

static int set_driver_binder_stats_srvmgr_init(void)
{
	WRITE_ONCE(g_binder_stats_driver.srvmgr_tgid, task_tgid_nr(current));
	return 0;
}

static int set_driver_binder_stats_srvmgr_handle_name(struct binder_stats_handle_name *req)
{
	unsigned long flags;
	struct binder_stats_handle_name_node *tmp, *found = NULL, *node;
	bool inserted = false;

	if (!req)
		return -EINVAL;

	req->service_name[OPLUS_MAX_SERVICE_NAME_LEN - 1] = '\0';

	node = kzalloc(sizeof(*node), GFP_KERNEL);
	if (!node)
		return -ENOMEM;

	spin_lock_irqsave(&g_binder_stats_driver.srv_name_lock, flags);

	hash_for_each_possible(g_binder_stats_driver.handle_name_hash, tmp,
			       hentry_handle, (u32)req->handle) {
		if (tmp->handle == req->handle) {
			found = tmp;
			break;
		}
	}

	if (found) {
		strscpy(found->service_name, req->service_name, sizeof(found->service_name));
	} else if (g_binder_stats_driver.handle_cnt < BINDER_STATS_HANDLE_LIMIT_MAX) {
		node->handle = req->handle;
		node->in_debug_id_hash = false;
		strscpy(node->service_name, req->service_name, sizeof(node->service_name));
		hash_add(g_binder_stats_driver.handle_name_hash, &node->hentry_handle,
			 (u32)node->handle);
		g_binder_stats_driver.handle_cnt++;
		inserted = true;
	}

	spin_unlock_irqrestore(&g_binder_stats_driver.srv_name_lock, flags);

	if (!inserted)
		kfree(node);

	return 0;
}

static int binder_stats_driver_open(struct inode *inode, struct file *filp)
{
	struct binder_stats_user_context *ctx;

	if (!midas_privileged())
		return -EPERM;

	ctx = vzalloc(sizeof(*ctx));
	if (!ctx)
		return -ENOMEM;

	INIT_LIST_HEAD(&ctx->list_node);
	spin_lock_init(&ctx->buf_lock);
	hash_init(ctx->kernel_binder_stats_hash);
	hash_init(ctx->intre_srv_name_hash);
	hash_init(ctx->intre_proc_comm_hash);
	hash_init(ctx->intre_uid_hash);

	filp->private_data = ctx;
	return 0;
}

static int binder_stats_driver_release(struct inode *ignored, struct file *filp)
{
	struct binder_stats_user_context *ctx = filp->private_data;

	if (!ctx)
		return 0;

	mutex_lock(&g_binder_stats_driver.lock);
	if (ctx->enable == 1)
		binder_stats_clear_user_context(ctx);
	user_binder_stats_cfg_clear(ctx);
	filp->private_data = NULL;
	mutex_unlock(&g_binder_stats_driver.lock);

	vfree(ctx);
	return 0;
}

static void binder_stats_mmap_open(struct vm_area_struct *vma)
{
	struct binder_stats_user_context *ctx;

	if (!vma || !vma->vm_file || !vma->vm_file->private_data)
		return;

	mutex_lock(&g_binder_stats_driver.lock);
	ctx = vma->vm_file->private_data;
	ctx->user_mmap_count++;
	mutex_unlock(&g_binder_stats_driver.lock);
}

static void binder_stats_mmap_close(struct vm_area_struct *vma)
{
	struct binder_stats_user_context *ctx;

	if (!vma || !vma->vm_file || !vma->vm_file->private_data)
		return;

	mutex_lock(&g_binder_stats_driver.lock);
	ctx = vma->vm_file->private_data;
	if (ctx->user_mmap_count > 0)
		ctx->user_mmap_count--;
	mutex_unlock(&g_binder_stats_driver.lock);
}

static const struct vm_operations_struct binder_stats_mmap_vmops = {
	.open = binder_stats_mmap_open,
	.close = binder_stats_mmap_close,
};

static int binder_stats_driver_mmap(struct file *filp, struct vm_area_struct *vma)
{
	struct binder_stats_user_context *ctx = filp->private_data;
	unsigned long req_size;
	int ret = -EAGAIN;

	if (!ctx)
		return -EINVAL;
	if (vma->vm_pgoff)
		return -EINVAL;

	req_size = vma->vm_end - vma->vm_start;

	mutex_lock(&g_binder_stats_driver.lock);
	if (ctx->user_binder_stats && req_size <= ctx->buf_size) {
		vma->vm_ops = &binder_stats_mmap_vmops;
		if (!remap_vmalloc_range(vma, ctx->user_binder_stats, 0)) {
			ctx->user_mmap_count++;
			ret = 0;
		}
	}
	mutex_unlock(&g_binder_stats_driver.lock);

	return ret;
}

static long binder_stats_driver_ioctl(struct file *filp, unsigned int cmd, unsigned long arg)
{
	long ret = -EINVAL;
	int val = 0;
	unsigned int ver = 0;
	struct binder_stats_filter_srv_name filter_srv_name;
	struct binder_stats_filter_proc_comm filter_proc_comm;
	struct binder_stats_filter_uid filter_uid;
	struct binder_stats_handle_name handle_name;
	struct binder_stats_user_context *ctx = filp->private_data;

	if (!ctx)
		return -EINVAL;

	/*
	 * Copy all userspace inputs BEFORE taking g_binder_stats_driver.lock
	 * (and copy_to_user AFTER releasing it) to avoid ABBA deadlock with
	 * mm->mmap_lock taken by mmap / vm_ops->{open,close}.
	 */
	switch (cmd) {
	case BINDER_STATS_CTL_GET_VERSION:
		if (!arg)
			return -EINVAL;
		break;

	case BINDER_STATS_CTL_ENABLE:
	case BINDER_STATS_CTL_CFG_MAX_ITEM:
	case BINDER_STATS_CTL_CFG_ENABLE_BINDER_COMM:
		if (copy_from_user(&val, (int __user *)arg, sizeof(val)))
			return -EFAULT;
		break;

	case BINDER_STATS_CTL_CFG_SVR_FILTER_NAME:
		if (copy_from_user(&filter_srv_name, (void __user *)arg,
				   sizeof(filter_srv_name)))
			return -EFAULT;
		break;

	case BINDER_STATS_CTL_CFG_SVR_FILTER_PROC_COMM:
		if (copy_from_user(&filter_proc_comm, (void __user *)arg,
				   sizeof(filter_proc_comm)))
			return -EFAULT;
		break;

	case BINDER_STATS_CTL_CFG_SVR_FILTER_UID:
		if (copy_from_user(&filter_uid, (void __user *)arg,
				   sizeof(filter_uid)))
			return -EFAULT;
		break;

	case BINDER_STATS_CTL_SRVMGR_SET_HANDLE_NAME:
		if (copy_from_user(&handle_name, (void __user *)arg,
				   sizeof(handle_name)))
			return -EFAULT;
		break;

	case BINDER_STATS_CTL_UPDATE:
	case BINDER_STATS_CTL_CFG_CLEAR:
	case BINDER_STATS_CTL_SRVMGR_INT:
		break;

	default:
		return -ENOTTY;
	}

	mutex_lock(&g_binder_stats_driver.lock);

	switch (cmd) {
	case BINDER_STATS_CTL_GET_VERSION:
		ver = g_binder_stats_driver.version_code;
		ret = 0;
		break;

	case BINDER_STATS_CTL_ENABLE:
		ret = user_enable_binder_stats(ctx, val);
		break;

	case BINDER_STATS_CTL_UPDATE:
		ret = user_update_binder_stats(ctx);
		break;

	case BINDER_STATS_CTL_CFG_CLEAR:
		ret = user_binder_stats_cfg_clear(ctx);
		break;

	case BINDER_STATS_CTL_CFG_MAX_ITEM:
		ret = user_binder_stats_cfg_set_max_item_cnt(ctx, val);
		break;

	case BINDER_STATS_CTL_CFG_ENABLE_BINDER_COMM:
		ret = user_binder_stats_cfg_set_enable_binder_comm(ctx, val);
		break;

	case BINDER_STATS_CTL_CFG_SVR_FILTER_NAME:
		ret = user_binder_stats_add_svr_name(ctx, &filter_srv_name);
		break;

	case BINDER_STATS_CTL_CFG_SVR_FILTER_PROC_COMM:
		ret = user_binder_stats_add_proc_comm(ctx, &filter_proc_comm);
		break;

	case BINDER_STATS_CTL_CFG_SVR_FILTER_UID:
		ret = user_binder_stats_add_uid(ctx, &filter_uid);
		break;

	case BINDER_STATS_CTL_SRVMGR_INT:
		ret = set_driver_binder_stats_srvmgr_init();
		break;

	case BINDER_STATS_CTL_SRVMGR_SET_HANDLE_NAME:
		ret = set_driver_binder_stats_srvmgr_handle_name(&handle_name);
		break;

	default:
		ret = -ENOTTY;
		break;
	}

	mutex_unlock(&g_binder_stats_driver.lock);

	if (cmd == BINDER_STATS_CTL_GET_VERSION && !ret) {
		if (copy_to_user((unsigned int __user *)arg, &ver, sizeof(ver)))
			ret = -EFAULT;
	}

	return ret;
}

#ifdef CONFIG_COMPAT
static long binder_stats_driver_compat_ioctl(struct file *filp, unsigned int cmd,
					     unsigned long arg)
{
	if (cmd == BINDER_STATS_CTL_UPDATE ||
	    cmd == BINDER_STATS_CTL_CFG_CLEAR ||
	    cmd == BINDER_STATS_CTL_SRVMGR_INT)
		return binder_stats_driver_ioctl(filp, cmd, arg);

	return binder_stats_driver_ioctl(filp, cmd, (unsigned long)compat_ptr(arg));
}
#endif

static const struct file_operations binder_stats_fops = {
	.owner = THIS_MODULE,
	.open = binder_stats_driver_open,
	.release = binder_stats_driver_release,
	.unlocked_ioctl = binder_stats_driver_ioctl,
#ifdef CONFIG_COMPAT
	.compat_ioctl = binder_stats_driver_compat_ioctl,
#endif
	.mmap = binder_stats_driver_mmap,
	.llseek = noop_llseek,
};

static void binder_proc_transaction_hook(void *data,
					 struct task_struct *caller_task,
					 struct task_struct *binder_proc_task,
					 struct task_struct *binder_th_task,
					 int node_debug_id,
					 struct binder_transaction *t,
					 bool pending_async)
{
	unsigned long flags;
	struct binder_stats_handle_name_node *tmp, *found = NULL;
	struct binder_notify bn;
	bool stats_flag = false;

	if (!atomic_read(&g_binder_stats_driver.active_users))
		return;
	if (!caller_task || !binder_proc_task)
		return;

	memset(&bn, 0, sizeof(bn));
	if (READ_ONCE(g_binder_stats_driver.srvmgr_tgid) == task_tgid_nr(binder_proc_task)) {
		strscpy(bn.service_name, binder_proc_task->comm, sizeof(bn.service_name));
		stats_flag = true;
	} else {
		spin_lock_irqsave(&g_binder_stats_driver.srv_name_lock, flags);
		hash_for_each_possible(g_binder_stats_driver.debug_id_name_hash, tmp,
				       hentry_debug_id, (u32)node_debug_id) {
			if (tmp->node_debug_id == node_debug_id) {
				found = tmp;
				break;
			}
		}
		if (found) {
			strscpy(bn.service_name, found->service_name, sizeof(bn.service_name));
			stats_flag = true;
		}
		spin_unlock_irqrestore(&g_binder_stats_driver.srv_name_lock, flags);
	}

	if (stats_flag) {
		bn.caller_task = caller_task;
		bn.pending_async = pending_async;
		bn.binder_task = binder_th_task ?: binder_proc_task;
		store_binder_stats_to_kernel(&bn);
	}
}

static void binder_new_ref_hook(void *data, struct task_struct *proc,
				uint32_t ref_desc, int node_debug_id)
{
	unsigned long flags;
	struct binder_stats_handle_name_node *tmp, *found = NULL, *node;
	bool inserted = false;
	int srvmgr_tgid;

	if (!proc)
		return;

	srvmgr_tgid = READ_ONCE(g_binder_stats_driver.srvmgr_tgid);
	if (srvmgr_tgid < 0 || srvmgr_tgid != task_tgid_nr(proc))
		return;

	node = kzalloc(sizeof(*node), GFP_ATOMIC);
	if (!node)
		return;

	spin_lock_irqsave(&g_binder_stats_driver.srv_name_lock, flags);

	hash_for_each_possible(g_binder_stats_driver.handle_name_hash, tmp,
			       hentry_handle, ref_desc) {
		if ((uint32_t)tmp->handle == ref_desc) {
			found = tmp;
			break;
		}
	}

	if (found) {
		if (found->in_debug_id_hash)
			hash_del(&found->hentry_debug_id);
		found->node_debug_id = node_debug_id;
		hash_add(g_binder_stats_driver.debug_id_name_hash,
			 &found->hentry_debug_id, (u32)node_debug_id);
		found->in_debug_id_hash = true;
	} else if (g_binder_stats_driver.handle_cnt < BINDER_STATS_HANDLE_LIMIT_MAX) {
		node->handle = (int)ref_desc;
		node->node_debug_id = node_debug_id;
		node->in_debug_id_hash = true;
		hash_add(g_binder_stats_driver.handle_name_hash,
			 &node->hentry_handle, ref_desc);
		hash_add(g_binder_stats_driver.debug_id_name_hash,
			 &node->hentry_debug_id, (u32)node_debug_id);
		g_binder_stats_driver.handle_cnt++;
		inserted = true;
	}

	spin_unlock_irqrestore(&g_binder_stats_driver.srv_name_lock, flags);

	if (!inserted)
		kfree(node);
}

static void binder_del_ref_hook(void *data, struct task_struct *proc, uint32_t ref_desc)
{
	unsigned long flags;
	struct binder_stats_handle_name_node *tmp, *found = NULL;
	int srvmgr_tgid;

	if (!proc)
		return;

	srvmgr_tgid = READ_ONCE(g_binder_stats_driver.srvmgr_tgid);
	if (srvmgr_tgid < 0 || srvmgr_tgid != task_tgid_nr(proc))
		return;

	spin_lock_irqsave(&g_binder_stats_driver.srv_name_lock, flags);

	hash_for_each_possible(g_binder_stats_driver.handle_name_hash, tmp,
			       hentry_handle, ref_desc) {
		if ((uint32_t)tmp->handle == ref_desc) {
			found = tmp;
			break;
		}
	}

	if (found) {
		hash_del(&found->hentry_handle);
		if (found->in_debug_id_hash) {
			hash_del(&found->hentry_debug_id);
			found->in_debug_id_hash = false;
		}
		if (g_binder_stats_driver.handle_cnt > 0)
			g_binder_stats_driver.handle_cnt--;
	}

	spin_unlock_irqrestore(&g_binder_stats_driver.srv_name_lock, flags);

	kfree(found);
}

static void binder_stats_free_all_handles(void)
{
	unsigned long flags;
	struct binder_stats_handle_name_node *node;
	struct hlist_node *tmp;
	int bkt;

	spin_lock_irqsave(&g_binder_stats_driver.srv_name_lock, flags);
	hash_for_each_safe(g_binder_stats_driver.handle_name_hash, bkt, tmp, node,
			   hentry_handle) {
		hash_del(&node->hentry_handle);
		if (node->in_debug_id_hash) {
			hash_del(&node->hentry_debug_id);
			node->in_debug_id_hash = false;
		}
		kfree(node);
	}
	g_binder_stats_driver.handle_cnt = 0;
	spin_unlock_irqrestore(&g_binder_stats_driver.srv_name_lock, flags);
}

void binder_stats_dev_exit(void)
{
	if (!g_binder_stats_driver.initialized)
		return;

	if (g_binder_stats_driver.hooks_registered) {
		unregister_trace_android_vh_binder_del_ref(binder_del_ref_hook, NULL);
		unregister_trace_android_vh_binder_new_ref(binder_new_ref_hook, NULL);
		unregister_trace_android_vh_binder_proc_transaction(
			binder_proc_transaction_hook, NULL);
		tracepoint_synchronize_unregister();
		g_binder_stats_driver.hooks_registered = false;
	}

	if (g_binder_stats_driver.device) {
		device_destroy(g_binder_stats_driver.dev_class, g_binder_stats_driver.dev);
		g_binder_stats_driver.device = NULL;
	}
	if (g_binder_stats_driver.dev_class) {
		class_destroy(g_binder_stats_driver.dev_class);
		g_binder_stats_driver.dev_class = NULL;
	}
	if (g_binder_stats_driver.cdev_added) {
		cdev_del(&g_binder_stats_driver.cdev);
		g_binder_stats_driver.cdev_added = false;
	}
	if (g_binder_stats_driver.dev) {
		unregister_chrdev_region(g_binder_stats_driver.dev, 1);
		g_binder_stats_driver.dev = 0;
	}

	binder_stats_free_all_handles();
	g_binder_stats_driver.initialized = false;
}

int __init binder_stats_dev_init(void)
{
	int err;

	g_binder_stats_driver.version_code = BINDER_STATS_CTL_VERSION_CODE;
	mutex_init(&g_binder_stats_driver.lock);
	spin_lock_init(&g_binder_stats_driver.user_list_lock);
	INIT_LIST_HEAD(&g_binder_stats_driver.user_list_head);
	atomic_set(&g_binder_stats_driver.active_users, 0);
	hash_init(g_binder_stats_driver.handle_name_hash);
	hash_init(g_binder_stats_driver.debug_id_name_hash);
	g_binder_stats_driver.handle_cnt = 0;
	g_binder_stats_driver.srvmgr_tgid = -1;
	spin_lock_init(&g_binder_stats_driver.srv_name_lock);
	g_binder_stats_driver.initialized = true;

	err = alloc_chrdev_region(&g_binder_stats_driver.dev, 0, 1, "binder_stats");
	if (err < 0) {
		pr_err("failed to alloc chrdev: %d\n", err);
		g_binder_stats_driver.dev = 0;
		goto fail;
	}

	cdev_init(&g_binder_stats_driver.cdev, &binder_stats_fops);
	g_binder_stats_driver.cdev.owner = THIS_MODULE;
	err = cdev_add(&g_binder_stats_driver.cdev, g_binder_stats_driver.dev, 1);
	if (err < 0) {
		pr_err("cdev_add failed: %d\n", err);
		goto fail;
	}
	g_binder_stats_driver.cdev_added = true;

	g_binder_stats_driver.dev_class = class_create("binder_stats_class");
	if (IS_ERR(g_binder_stats_driver.dev_class)) {
		err = PTR_ERR(g_binder_stats_driver.dev_class);
		g_binder_stats_driver.dev_class = NULL;
		pr_err("class_create failed: %d\n", err);
		goto fail;
	}

	g_binder_stats_driver.device = device_create(g_binder_stats_driver.dev_class,
						     NULL, g_binder_stats_driver.dev,
						     NULL, "binder_stats");
	if (IS_ERR(g_binder_stats_driver.device)) {
		err = PTR_ERR(g_binder_stats_driver.device);
		g_binder_stats_driver.device = NULL;
		pr_err("device_create failed: %d\n", err);
		goto fail;
	}

	err = register_trace_android_vh_binder_proc_transaction(
		binder_proc_transaction_hook, NULL);
	if (err) {
		pr_err("register binder_proc_transaction hook failed: %d\n", err);
		goto fail;
	}
	err = register_trace_android_vh_binder_new_ref(binder_new_ref_hook, NULL);
	if (err) {
		unregister_trace_android_vh_binder_proc_transaction(
			binder_proc_transaction_hook, NULL);
		tracepoint_synchronize_unregister();
		pr_err("register binder_new_ref hook failed: %d\n", err);
		goto fail;
	}
	err = register_trace_android_vh_binder_del_ref(binder_del_ref_hook, NULL);
	if (err) {
		unregister_trace_android_vh_binder_new_ref(binder_new_ref_hook, NULL);
		unregister_trace_android_vh_binder_proc_transaction(
			binder_proc_transaction_hook, NULL);
		tracepoint_synchronize_unregister();
		pr_err("register binder_del_ref hook failed: %d\n", err);
		goto fail;
	}
	g_binder_stats_driver.hooks_registered = true;

	return 0;

fail:
	binder_stats_dev_exit();
	return err;
}
