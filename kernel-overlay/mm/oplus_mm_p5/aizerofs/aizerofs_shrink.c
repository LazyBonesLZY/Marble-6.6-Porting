// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2020-2025 Oplus. All rights reserved
 */
#define pr_fmt(fmt) "aizerofs: " fmt

#include "aizerofs_shrink.h"
#include <linux/list.h>
#include <linux/shrinker.h>
#include <linux/spinlock.h>
#include <linux/swap.h>
#include <linux/sched/signal.h>
#include <linux/dma-buf.h>
#include <linux/dma-heap.h>
#include <linux/scatterlist.h>
#include <linux/slab.h>
#include <linux/proc_fs.h>
#include <linux/idr.h>
#include <linux/rcupdate.h>
#include <linux/fsnotify.h>
#include <linux/namei.h>
#include <linux/vmalloc.h>
#include <linux/timer.h>
#include <linux/sizes.h>
#include <linux/math64.h>
#include "aizerofs_internal.h"

/*
 * The dma-buf cache is used specifically for large AI files to improve their read
 * and write performance.
 * 1. When the dma-buf is allocated for the first time, a dma-buf cache is created
 * for large AI files. When the dma-buf is allocated again, it is searched for
 * relevant pages from dma-buf cache(from front to back). If relevant pages exist,
 * add them directly to the sglist of dma-buf.
 * 2. When reading large AI files to dma-buf, I/O is not required if relevant pages
 * exist in the dma-buf cache.
 * 3. When the dma-buf is released, the page is added to the dma-buf cache.
 * 4. When memory is reclaimed, shrink the pages in the dma-buf cache from
 * the back to the front.
 *
 * dbuf_cache->pages description:
 * find --->
 * 0                            remained_pages-1        total_pages-1
 * |---------------------------|------------------------|
 *                           <--- shrink
 */

MODULE_IMPORT_NS(DMA_BUF);

/* Just to protect muliple rcu writers */
static DEFINE_SPINLOCK(dbuf_cache_lock);
LIST_HEAD(dbuf_cache_list);

static DEFINE_IDR(dbuf_cache_param_idr);
/* idr index must be protected */
static DEFINE_MUTEX(dbuf_cache_param_idr_mutex);

static struct aizerofs_dma_buf_cache *create_dbuf_cache(char *path,
						loff_t pos,
						loff_t size);

static struct aizerofs_dma_buf_cache *
	find_and_prep_destroy_dmabuf_cache_by_inode(struct inode *inode);

static struct aizerofs_dma_buf_cache *find_and_prep_destroy_dmabuf_cache_by_path(char *path);

static int enable_fsnotify = 1;
module_param(enable_fsnotify, int, 0644);
MODULE_PARM_DESC(enable_fsnotify, "enable fsnotify (1 or 0)");

#define SCENE_IMAGE_SEGMENTATION_OR_INPAINTING 1
#define AIZEROFS_SCENE_SHRINK_AVAILABLE_WATER_MARK ((SZ_2G) >> PAGE_SHIFT)
#define DEFAULT_TIMEOUT_TIMES_MS (10 * 1000)

struct timer_list aizerofs_scene_timer;

static int aizerofs_scene = 0;
static void aizerofs_scene_timeout_callback(struct timer_list *t)
{
	aizerofs_scene = 0;
	pr_debug("%s aizerofs_scene:%d!\n", __func__, aizerofs_scene);
}

int aizerofs_set_scene(unsigned long arg)
{
	aizerofs_scene = (int)arg;
	pr_debug("%s aizerofs_scene:%d!\n", __func__, aizerofs_scene);

	mod_timer(&aizerofs_scene_timer,
		  jiffies + msecs_to_jiffies(DEFAULT_TIMEOUT_TIMES_MS));

	return 0;
}
/*
 * This list is used to hold the inode information
 * of the parent directory associated with fsnotify.
 */
static LIST_HEAD(dir_inode_list);
static DEFINE_MUTEX(dir_inode_mutex);
/*
 * Inode information of the parent directory
 * associated with fsnotify.
 *
 * NOTE: This is simply to prevent concurrent
 * association of mark to the parent inode.
 */
struct fsnotify_inode_data {
	struct list_head list;
	struct inode *parent_inode;
	struct fsnotify_mark *mark;
};

/************************** manage param data (due to gki restriction) *************************/
#define AIZEROFS_PATH_MAX 512
/* in/out data from user */
struct aizerofs_param_data {
	int idx; /* out */
	/* in */
	__u64 pos; /* unit: byte */
	__u64 bin_len;
	char bin_path[AIZEROFS_PATH_MAX];
};


int aizerofs_handle_get_param_idx(unsigned long arg)
{
	struct aizerofs_param_data *param_data;
	unsigned int in_size;
	int ret = 0;

	in_size = sizeof(struct aizerofs_param_data);

	param_data = kmalloc(in_size, GFP_KERNEL);
	if (!param_data)
		return -ENOMEM;

	if (copy_from_user(param_data, (void __user *)arg, in_size) != 0) {
		ret = -EFAULT;
		goto out_free_param_data;
	}

	if (unlikely(strnlen(param_data->bin_path, AIZEROFS_PATH_MAX) >=
		     AIZEROFS_PATH_MAX)) {
		pr_err("aizerofs: WARNING: func:%s unterminated path (>= %u)\n",
			__func__, (unsigned int)AIZEROFS_PATH_MAX);
		kfree(param_data);
		return -EINVAL;
	}

	{
		struct aizerofs_param_data out_param;
		int alloc_idx;

		/* get param_idx */
		mutex_lock(&dbuf_cache_param_idr_mutex);
		param_data->idx = idr_alloc(&dbuf_cache_param_idr, param_data, 0, 4096, GFP_KERNEL);
		if (param_data->idx < 0) {
			ret = param_data->idx;
			mutex_unlock(&dbuf_cache_param_idr_mutex);
			goto out_free_param_data;
		}
		alloc_idx = param_data->idx;
		out_param = *param_data;
		mutex_unlock(&dbuf_cache_param_idr_mutex);
		pr_debug("%s:%d idr_alloc param_data->idx:%d \n",
			__func__, __LINE__, alloc_idx);

		if (copy_to_user((void __user *)arg, &out_param, in_size) != 0) {
			struct aizerofs_param_data *removed = NULL;

			mutex_lock(&dbuf_cache_param_idr_mutex);
			if (idr_find(&dbuf_cache_param_idr, alloc_idx) == param_data)
				removed = idr_remove(&dbuf_cache_param_idr, alloc_idx);
			mutex_unlock(&dbuf_cache_param_idr_mutex);
			kfree(removed);
			return -EFAULT;
		}
	}

	return 0;

out_free_param_data:
	kfree(param_data);

	return ret;
}

static inline struct aizerofs_param_data *find_param_data_by_idx(int param_idx, bool del_idr)
{
	struct aizerofs_param_data *param_data;

	mutex_lock(&dbuf_cache_param_idr_mutex);
	param_data = (struct aizerofs_param_data *)idr_find(&dbuf_cache_param_idr, param_idx);
	if (!param_data) {
		mutex_unlock(&dbuf_cache_param_idr_mutex);
		pr_err("@ %s Warning: param_data(%d) dont exist! @\n", __func__, param_idx);
		return NULL;
	}
	if (del_idr)
		idr_remove(&dbuf_cache_param_idr, param_idx);
	mutex_unlock(&dbuf_cache_param_idr_mutex);

	return param_data;
}

int aizerofs_handle_put_param_idx(int param_idx)
{
	struct aizerofs_param_data *param_data;

	param_data = find_param_data_by_idx(param_idx, true);
	if (!param_data)
		return -ENODEV;

	/* release param_data */
	kfree(param_data);

	pr_debug("%s:%d  free idr and param_data, param_idx:%d! \n",
		__func__, __LINE__, param_idx);

	return 0;
}

static int get_param_data_copy_by_idx(int idx, struct aizerofs_param_data *out)
{
	struct aizerofs_param_data *data;

	mutex_lock(&dbuf_cache_param_idr_mutex);
	data = (struct aizerofs_param_data *)idr_find(&dbuf_cache_param_idr, idx);
	if (!data) {
		mutex_unlock(&dbuf_cache_param_idr_mutex);
		return -ENODEV;
	}
	*out = *data;
	mutex_unlock(&dbuf_cache_param_idr_mutex);
	return 0;
}

/* only be used during system_heap_do_allocate */
static inline struct aizerofs_dma_buf_cache *find_dmabuf_cache_by_idx(int param_idx)
{
	struct aizerofs_param_data param_copy;

	if (get_param_data_copy_by_idx(param_idx, &param_copy))
		return NULL;

	return find_dmabuf_cache_by_path(param_copy.bin_path, true);
}

static struct aizerofs_dma_buf_cache *create_dbuf_cache_by_idx(int param_idx)
{
	struct aizerofs_param_data param_copy;
	struct aizerofs_dma_buf_cache *dbuf_cache;

	if (get_param_data_copy_by_idx(param_idx, &param_copy))
		return NULL;
	dbuf_cache = create_dbuf_cache(param_copy.bin_path, param_copy.pos,
				 param_copy.bin_len);

	return dbuf_cache;
}

/********************* fsnotify for FS_OPEN_WRITE *********************/
static LIST_HEAD(marks);
static DEFINE_SPINLOCK(marks_list_lock);

struct aizerofs_fsnotify_mark {
	struct fsnotify_mark mark;
	struct list_head free_node;
	bool queued_free;
};

static void free_marks(struct work_struct *work)
{
	struct aizerofs_fsnotify_mark *amark = NULL;
	unsigned long flags;

again:
	amark = NULL;
	spin_lock_irqsave(&marks_list_lock, flags);
	if (!list_empty(&marks)) {
		amark = list_first_entry(&marks, struct aizerofs_fsnotify_mark,
					 free_node);
		list_del_init(&amark->free_node);
	}
	spin_unlock_irqrestore(&marks_list_lock, flags);
	if (!amark)
		return;

	{
		struct fsnotify_mark *mark = &amark->mark;
		struct fsnotify_group *group = mark->group;

		pr_info_ratelimited("%s dropping marks:%pK\n", __func__, mark);
		fsnotify_destroy_mark(mark, group);
		fsnotify_put_mark(mark);
		if (group)
			fsnotify_put_group(group);
	}
	goto again;
}
static DECLARE_WORK(deferred_remove_marks, free_marks);

static void async_free_mark(struct fsnotify_mark *mark)
{
	struct aizerofs_fsnotify_mark *amark;
	unsigned long flags;

	if (!mark)
		return;
	amark = container_of(mark, struct aizerofs_fsnotify_mark, mark);
	spin_lock_irqsave(&marks_list_lock, flags);
	if (!amark->queued_free) {
		amark->queued_free = true;
		list_add_tail(&amark->free_node, &marks);
		queue_work(system_power_efficient_wq, &deferred_remove_marks);
	}
	spin_unlock_irqrestore(&marks_list_lock, flags);
}

static DEFINE_MUTEX(dbuf_cache_fsnotify_mutex);
static LIST_HEAD(fsnotify_ev_list);
static DEFINE_SPINLOCK(fsnotify_ev_lock);

struct async_fsnotify_event {
	struct list_head node;
	struct inode *inode;
	bool is_dir;
};

static void aizerofs_fsnotify_work_fn(struct work_struct *work)
{
	for (;;) {
		struct async_fsnotify_event *ev = NULL;
		struct aizerofs_dma_buf_cache *dbuf_cache;
		struct inode *inode;
		bool is_dir;
		unsigned long flags;
		int retries = 0;

		spin_lock_irqsave(&fsnotify_ev_lock, flags);
		if (!list_empty(&fsnotify_ev_list)) {
			ev = list_first_entry(&fsnotify_ev_list,
					      struct async_fsnotify_event, node);
			list_del(&ev->node);
		}
		spin_unlock_irqrestore(&fsnotify_ev_lock, flags);
		if (!ev)
			break;

		inode = ev->inode;
		is_dir = ev->is_dir;
		kfree(ev);

		mutex_lock(&dbuf_cache_fsnotify_mutex);
		do {
			dbuf_cache = find_and_prep_destroy_dmabuf_cache_by_inode(inode);
			if (!dbuf_cache)
				break;
			if (IS_ERR(dbuf_cache)) {
				if (++retries >= 30)
					break;
				schedule_timeout_uninterruptible(HZ / 15);
				continue;
			}
			dmabuf_cache_shrink(0, PAGE_COUNTER_MAX, dbuf_cache);
			AIZEROFS_BUG_ON(dbuf_cache->remained_pages);
			dmabuf_cache_destroy(dbuf_cache);
			put_dmabuf_cache(dbuf_cache);
		} while (is_dir);
		mutex_unlock(&dbuf_cache_fsnotify_mutex);

		if (is_dir) {
			struct fsnotify_inode_data *inode_data;

			mutex_lock(&dir_inode_mutex);
			list_for_each_entry(inode_data, &dir_inode_list, list) {
				if (inode_data->parent_inode == inode) {
					async_free_mark(inode_data->mark);
					list_del(&inode_data->list);
					kfree(inode_data);
					break;
				}
			}
			mutex_unlock(&dir_inode_mutex);
		}
		iput(inode);
	}
}
static DECLARE_WORK(deferred_fsnotify_work, aizerofs_fsnotify_work_fn);

/*
 * Offload cache shrink & RCU teardown out of fsnotify's SRCU/VFS callback.
 */
static int aizerofs_fsnotify_handle_event(
		struct fsnotify_group *group,
		u32 mask, const void *data,
		int data_type, struct inode *dir,
		const struct qstr *file_name, u32 cookie,
		struct fsnotify_iter_info *iter_info)
{
	struct inode *inode;
	struct path *path;
	struct async_fsnotify_event *ev;
	unsigned long flags;
	bool is_dir;

	if (!(mask & (FS_OPEN_WRITE | FS_DELETE_SELF | FS_MOVE_SELF)))
		return 0;

	if (mask & FS_OPEN_WRITE) {
		path = (struct path *)data;
		if (!path || !path->dentry)
			return 0;
		inode = d_inode(path->dentry);
	} else {
		inode = (struct inode *)data;
	}
	if (!inode)
		return 0;
	is_dir = S_ISDIR(inode->i_mode);

	ev = kzalloc(sizeof(*ev), GFP_NOWAIT | __GFP_NOWARN);
	if (!ev) {
		struct aizerofs_dma_buf_cache *c;

		rcu_read_lock();
		list_for_each_entry_rcu(c, &dbuf_cache_list, list) {
			if (c->inode == inode || c->parent_inode == inode) {
				spin_lock(&c->lock);
				c->flags |= DBUF_CACHE_DEFERRED_DESTROY;
				spin_unlock(&c->lock);
			}
		}
		rcu_read_unlock();
		return 0;
	}
	if (!igrab(inode)) {
		kfree(ev);
		return 0;
	}
	ev->inode = inode;
	ev->is_dir = is_dir;
	spin_lock_irqsave(&fsnotify_ev_lock, flags);
	list_add_tail(&ev->node, &fsnotify_ev_list);
	spin_unlock_irqrestore(&fsnotify_ev_lock, flags);
	queue_work(system_unbound_wq, &deferred_fsnotify_work);
	return 0;
}

static void aizerofs_free_mark(struct fsnotify_mark *mark)
{
	struct aizerofs_fsnotify_mark *amark =
		container_of(mark, struct aizerofs_fsnotify_mark, mark);

	pr_debug("%s:%d kfree mark:%pK  refcnt:%d\n", __func__, __LINE__,
		mark, refcount_read(&mark->refcnt));
	kfree(amark);
}

static const struct fsnotify_ops aizerofs_fsnotify_ops = {
	.handle_event = aizerofs_fsnotify_handle_event,
	.free_mark = aizerofs_free_mark,
};

static int aizerofs_register_fsnotify_mark(void *data,
				struct inode *inode, bool is_parent)
{
	int ret;
	struct fsnotify_group *group;
	struct aizerofs_fsnotify_mark *amark;
	struct fsnotify_mark *mark;
	struct fsnotify_inode_data *inode_data;
	struct aizerofs_dma_buf_cache *dbuf_cache;
	int retries = 0;

	if (is_parent)
		inode_data = (struct fsnotify_inode_data *)data;
	else
		dbuf_cache = (struct aizerofs_dma_buf_cache *)data;

	amark = kzalloc(sizeof(*amark), GFP_KERNEL);
	if (!amark) {
		pr_err("aizerofs: failed to alloc mark\n");
		return -ENOMEM;
	}
	INIT_LIST_HEAD(&amark->free_node);
	mark = &amark->mark;
	pr_debug("%s:%d alloc mark:%pK\n", __func__, __LINE__, mark);

retry:
	group = fsnotify_alloc_group(&aizerofs_fsnotify_ops, 0);
	if (IS_ERR(group)) {
		if (++retries >= 50) {
			pr_err("aizerofs: fsnotify_alloc_group failed after %d retries (%ld)\n",
			       retries, PTR_ERR(group));
			kfree(amark);
			return PTR_ERR(group);
		}
		schedule_timeout_uninterruptible(1);
		goto retry;
	}
	pr_debug("%s:%d alloc group:%pK\n", __func__, __LINE__, group);

	fsnotify_init_mark(mark, group);
	if (is_parent)
		mark->mask = FS_OPEN | FS_DELETE_SELF | FS_MOVE_SELF;
	else
		mark->mask = FS_OPEN | FS_OPEN_WRITE | FS_DELETE_SELF | FS_MOVE_SELF;
	ret = fsnotify_add_inode_mark(mark, inode, 0);
	if (ret < 0) {
		pr_err("aizerofs: failed to fsnotify_add_inode_mark\n");
		goto put_group;
	}

	if (is_parent)
		inode_data->mark = mark;
	else
		dbuf_cache->mark = mark;

	pr_info_ratelimited("%s:%d is_parent:%d mark:%pK %s:%pK\n",
		__func__, __LINE__, is_parent, mark,
		is_parent ? "inode_data->mark" : "dbuf_cache->mark",
		is_parent ? inode_data->mark : dbuf_cache->mark);

	return 0;

put_group:
	fsnotify_put_mark(mark);
	fsnotify_put_group(group);

	return ret;
}

int dbuf_cache_drop_by_path(char *path)
{
	struct aizerofs_dma_buf_cache *dbuf_cache;
	int retries = 0;

retry:
	dbuf_cache = find_and_prep_destroy_dmabuf_cache_by_path(path);
	if (!dbuf_cache) {
		pr_err_ratelimited("%s failed to find dbuf_cache for %s\n",
			__func__, path);
		return 0;
	}
	if (IS_ERR(dbuf_cache)) {
		if (++retries >= 30)
			return PTR_ERR(dbuf_cache);
		/* wait for releasing */
		schedule_timeout_uninterruptible(HZ / 15);
		goto retry;
	}

	pr_info("%s for %s\n", __func__, path);
	dmabuf_cache_shrink(0, PAGE_COUNTER_MAX, dbuf_cache);
	/* arrive here, remained pages should have been zero */
	AIZEROFS_BUG_ON(dbuf_cache->remained_pages);
	dmabuf_cache_destroy(dbuf_cache);
	put_dmabuf_cache(dbuf_cache);

	return 0;
}

int dbuf_cache_drop_all(void)
{
	struct aizerofs_dma_buf_cache *dbuf_cache;
	char path[AIZEROFS_PATH_MAX];
	unsigned int iterations = 0;

	/*
	 * Drop all immediately droppable caches; entries with
	 * DBUF_CACHE_DISABLE_SHRINK are marked DBUF_CACHE_DEFERRED_DESTROY
	 * so they are torn down upon release instead of busy-looping forever.
	 */
	while (iterations++ < 1024) {
		path[0] = '\0';
		rcu_read_lock();
		list_for_each_entry_rcu(dbuf_cache, &dbuf_cache_list, list) {
			spin_lock(&dbuf_cache->lock);
			if (dbuf_cache->flags & DBUF_CACHE_DISABLE_SHRINK) {
				dbuf_cache->flags |= DBUF_CACHE_DEFERRED_DESTROY;
				spin_unlock(&dbuf_cache->lock);
				continue;
			}
			if (dbuf_cache->is_destroying) {
				spin_unlock(&dbuf_cache->lock);
				continue;
			}
			strscpy(path, dbuf_cache->bin_path, AIZEROFS_PATH_MAX);
			spin_unlock(&dbuf_cache->lock);
			break;
		}
		rcu_read_unlock();

		if (path[0] == '\0')
			break;

		dbuf_cache_drop_by_path(path);
		cond_resched();
	}

	return 0;
}

/********************* dma-buf cache operation set * *********************/
struct page *get_page_from_dbuf_cache(struct aizerofs_dma_buf_cache *dbuf_cache,
				unsigned long idx)
{
	if (dbuf_cache && dbuf_cache->remained_pages > 0 &&
	    idx < dbuf_cache->remained_pages)
		return dbuf_cache->pages[idx];

	return NULL;
}
EXPORT_SYMBOL_GPL(get_page_from_dbuf_cache);

struct aizerofs_dma_buf_cache *find_dmabuf_cache_by_path(char *path, bool allocate)
{
	struct aizerofs_dma_buf_cache *dbuf_cache = NULL;

	if (!path)
		return NULL;

	rcu_read_lock();
	list_for_each_entry_rcu(dbuf_cache, &dbuf_cache_list, list) {
		if (!strcmp(dbuf_cache->bin_path, path)) {
			if (!allocate) {
				spin_lock(&dbuf_cache->lock);
				if (dbuf_cache->is_destroying ||
				    !kref_get_unless_zero(&dbuf_cache->ref)) {
					pr_err("ERROR!!!%s search %s during destoying\n", __func__, path);
					spin_unlock(&dbuf_cache->lock);
					dbuf_cache = NULL;
				}
				if (dbuf_cache) {
					spin_unlock(&dbuf_cache->lock);
					pr_info("%s find dbuf_cache for %s allocate:%d\n", __func__, path, allocate);
				}
				rcu_read_unlock();
				return dbuf_cache;
			}

			spin_lock(&dbuf_cache->lock);

			/* dbuf has not been released or dbuf_cache is destroying */
			if (dbuf_cache->flags & DBUF_CACHE_DISABLE_SHRINK) {
				pr_err("ERROR!!!%s new %s allocation before release\n", __func__, path);
				spin_unlock(&dbuf_cache->lock);
				rcu_read_unlock();
				return ERR_PTR(-EBUSY);
			}
			if (dbuf_cache->is_destroying ||
			    !kref_get_unless_zero(&dbuf_cache->ref)) {
				pr_err("ERROR!!!%s new %s allocation during destoying\n", __func__, path);
				spin_unlock(&dbuf_cache->lock);
				rcu_read_unlock();
				return ERR_PTR(-EBUSY);
			}

			/* Okay, everything is fine */
			dbuf_cache->flags |= DBUF_CACHE_DISABLE_SHRINK;
			dbuf_cache->allocated_pages = 0;
			dbuf_cache->stop_io_worker = 0;
			dbuf_cache->read_pages = dbuf_cache->remained_pages;
			pr_info("%s find dbuf_cache for %s allocate:%d\n", __func__, path, allocate);
			spin_unlock(&dbuf_cache->lock);
			rcu_read_unlock();
			return dbuf_cache;
		}
	}

	rcu_read_unlock();
	return NULL;
}

static struct aizerofs_dma_buf_cache *find_and_prep_destroy_dmabuf_cache_by_path(char *path)
{
	struct aizerofs_dma_buf_cache *dbuf_cache = NULL;
	bool saw_destroying = false;

	if (!path)
		return NULL;

	rcu_read_lock();
	list_for_each_entry_rcu(dbuf_cache, &dbuf_cache_list, list) {
		if (!strcmp(dbuf_cache->bin_path, path)) {
			spin_lock(&dbuf_cache->lock);
			if (dbuf_cache->flags & DBUF_CACHE_DISABLE_SHRINK) {
				pr_err_ratelimited("ERROR!!!%s destroy dbuf_cache %s before releasing\n",
					__func__, dbuf_cache->bin_path);
				dbuf_cache->flags |= DBUF_CACHE_DEFERRED_DESTROY;
				spin_unlock(&dbuf_cache->lock);
				continue;
			}

			if (dbuf_cache->is_destroying ||
			    !kref_get_unless_zero(&dbuf_cache->ref)) {
				pr_err("ERROR!!!%s search %s during destoying\n", __func__, path);
				spin_unlock(&dbuf_cache->lock);
				saw_destroying = true;
				continue;
			}

			pr_info_ratelimited("%s for %s inode:%pK enter stage1\n", __func__, path,
				dbuf_cache->inode);
			dbuf_cache->is_destroying = DESTROY_STAGE1;
			spin_unlock(&dbuf_cache->lock);
			rcu_read_unlock();
			return dbuf_cache;
		}
	}
	rcu_read_unlock();

	return saw_destroying ? ERR_PTR(-EBUSY) : NULL;
}

static struct aizerofs_dma_buf_cache *find_and_prep_destroy_dmabuf_cache_by_inode(struct inode *inode)
{
	struct aizerofs_dma_buf_cache *dbuf_cache = NULL;

	if (!inode)
		return NULL;

	rcu_read_lock();
	list_for_each_entry_rcu(dbuf_cache, &dbuf_cache_list, list) {
		if (dbuf_cache->inode &&
		    (dbuf_cache->inode == inode ||
		     dbuf_cache->parent_inode == inode)) {
			spin_lock(&dbuf_cache->lock);
			if (dbuf_cache->flags & DBUF_CACHE_DISABLE_SHRINK) {
				pr_err_ratelimited("ERROR!!!%s destroy dbuf_cache %s before releasing\n",
					__func__, dbuf_cache->bin_path);
				dbuf_cache->flags |= DBUF_CACHE_DEFERRED_DESTROY;
				spin_unlock(&dbuf_cache->lock);
				continue;
			}

			if (dbuf_cache->is_destroying ||
			    !kref_get_unless_zero(&dbuf_cache->ref)) {
				pr_err("ERROR!!!%s search %s during destoying\n", __func__, dbuf_cache->bin_path);
				spin_unlock(&dbuf_cache->lock);
				dbuf_cache = ERR_PTR(-EBUSY);
			} else {
				pr_info_ratelimited("%s for %s inode:%pK enter stage1\n", __func__, dbuf_cache->bin_path,
					dbuf_cache->inode);
				dbuf_cache->is_destroying = DESTROY_STAGE1;
				spin_unlock(&dbuf_cache->lock);
			}
			rcu_read_unlock();
			return dbuf_cache;
		}
	}
	rcu_read_unlock();

	return NULL;
}

struct aizerofs_dma_buf_cache *find_dmabuf_cache_by_dmabuf(struct dma_buf *dbuf)
{
	struct aizerofs_dma_buf_cache *dbuf_cache;

	rcu_read_lock();
	list_for_each_entry_rcu(dbuf_cache, &dbuf_cache_list, list) {
		if (dbuf_cache->dbuf == dbuf) {
			spin_lock(&dbuf_cache->lock);
			if (dbuf_cache->is_destroying == DESTROY_STAGE2 ||
			    !kref_get_unless_zero(&dbuf_cache->ref)) {
				pr_err("ERROR!!!%s search %s during destoying\n",
					__func__, dbuf_cache->bin_path);
				spin_unlock(&dbuf_cache->lock);
				rcu_read_unlock();
				return NULL;
			}
			spin_unlock(&dbuf_cache->lock);
			rcu_read_unlock();
			return dbuf_cache;
		}
	}
	rcu_read_unlock();

	return NULL;
}

#define BATCH_IO 32
#define BATCH_SIZE (BATCH_IO * PAGE_SIZE)

struct aizerofs_io {
	struct file *filp;
	loff_t pos;
	unsigned long len;
	struct page **pages;
	struct bio_vec bvec[BATCH_IO];
};

bool is_overlayfs(struct file *filp) {
	struct super_block *sb;

	if (!filp) {
		return false;
	}

	sb = filp->f_inode->i_sb;
	if (sb && sb->s_magic == OVERLAYFS_SUPER_MAGIC) {
		return true;
	}

	return false;
}

static int aizerofs_do_batch_io(struct aizerofs_io *io, struct aizerofs_dma_buf_cache *dbuf_cache)
{
	unsigned long len;

	for (len = 0; len < io->len; len += BATCH_SIZE) {
		struct bio_vec *bvec = io->bvec;
		struct iov_iter iter;
		struct kiocb kiocb;
		loff_t start_pos;
		int nr = (io->len - len) >= BATCH_SIZE ?  BATCH_IO : (io->len - len) / PAGE_SIZE;
		int retries = 0;
		int ret;
		int i;

retry:
		if (!io->filp->f_op || !io->filp->f_op->read_iter)
			return -EINVAL;
		for (i = 0; i < nr; i++) {
			unsigned long base_pgoff = dbuf_cache->pos >> PAGE_SHIFT;
			unsigned long abs_pgoff = (io->pos + len) >> PAGE_SHIFT;
			unsigned long idx;
			struct page *page;

			if (abs_pgoff < base_pgoff)
				return -EINVAL;
			idx = abs_pgoff - base_pgoff + i;
			if (idx >= dbuf_cache->total_pages)
				return -EINVAL;
			page = io->pages[idx];

			if (!page) {
				pr_err("!!!!!!!ERROR %s for %s pos: %ld allocated_pages %ld read_pages:%lx nr_reclaimed:%ld flags:%lx\n",
					__func__, dbuf_cache->bin_path,
					idx,
					READ_ONCE(dbuf_cache->allocated_pages),
					READ_ONCE(dbuf_cache->read_pages),
					dbuf_cache->nr_reclaimed,
					dbuf_cache->flags);
				return -ENOMEM;
			}
			bvec[i].bv_page = page;
			bvec[i].bv_offset = 0;
			bvec[i].bv_len = PAGE_SIZE;
		}

		start_pos = io->pos + len;

		init_sync_kiocb(&kiocb, io->filp);
		kiocb.ki_pos = start_pos;
		iov_iter_bvec(&iter, ITER_DEST, bvec, nr, nr * PAGE_SIZE);

		ret = io->filp->f_op->read_iter(&kiocb, &iter);
		if (ret < 0 && ret != -EAGAIN) {
			pr_err("%s-%s io error at %llx ret:%d\n",
				__func__, current->comm, io->pos, ret);
			return ret;
		}
		if (ret == 0 || (ret > 0 && ret != nr * PAGE_SIZE &&
				 start_pos + ret < i_size_read(file_inode(io->filp)))) {
			pr_err("%s-%s short io at %llx ret:%d expected:%ld\n",
				__func__, current->comm, start_pos, ret,
				nr * (long)PAGE_SIZE);
			return -EIO;
		}
		if (ret == -EAGAIN) {
			if (++retries >= 200) {
				pr_err("%s IO retry limit reached @%llx for %s\n",
				       __func__, io->pos, dbuf_cache->bin_path);
				return -EAGAIN;
			}
			schedule_timeout_uninterruptible(1);
			pr_err_ratelimited("%s IO retry @%llx for %s\n",
				__func__, io->pos, dbuf_cache->bin_path);
			goto retry;
		}
	}

	return 0;
}

static void io_work(struct work_struct *work)
{
	struct file *bin_file;
	unsigned long pos, offs;
	struct aizerofs_dma_buf_cache *dbuf_cache = container_of(work, struct aizerofs_dma_buf_cache,
			io_worker);
	int ret;
	const struct cred *old_cred;
	const struct cred *worker_cred;

	/* everything is still in memory */
	if (dbuf_cache->remained_pages == dbuf_cache->total_pages) {
		pr_info_ratelimited("%s bypass async read: dbuf_cache:%pK remained_pages:%ld read_pages:%ld total_pages:%ld\n",
			__func__, dbuf_cache, dbuf_cache->remained_pages, dbuf_cache->read_pages,
			dbuf_cache->total_pages);
		return;
	}

	spin_lock(&dbuf_cache->lock);
	worker_cred = dbuf_cache->cred ? get_cred(dbuf_cache->cred) : NULL;
	spin_unlock(&dbuf_cache->lock);
	if (!worker_cred) {
		pr_err("cred is NULL\n");
		return;
	}

	old_cred = override_creds(worker_cred);
	pr_debug("override_dbuf_cache_creds\n");

	bin_file = filp_open(dbuf_cache->bin_path, O_RDONLY | O_DIRECT, 0);
	if (IS_ERR(bin_file)) {
		pr_err("%s failed to open %s: %ld\n", __func__, dbuf_cache->bin_path, PTR_ERR(bin_file));
		goto out_cred;
	}

	offs = dbuf_cache->pos / PAGE_SIZE;
	pos = offs + dbuf_cache->remained_pages;

	pr_info_ratelimited("%s start async read: dbuf_cache:%pK pos:%lx offs:%lx remained_pages:%ld read_pages:%ld total_pages:%ld allocated_pages:%ld\n",
		__func__, dbuf_cache, pos, offs, dbuf_cache->remained_pages, dbuf_cache->read_pages,
		dbuf_cache->total_pages, dbuf_cache->allocated_pages);

	while (1) {
		unsigned long alloc_pages = READ_ONCE(dbuf_cache->allocated_pages);
		unsigned long rem_pages = READ_ONCE(dbuf_cache->remained_pages);
		unsigned long tot_pages = READ_ONCE(dbuf_cache->total_pages);
		unsigned long done_pages = pos - offs;

		if (READ_ONCE(dbuf_cache->stop_io_worker) || done_pages >= tot_pages) {
			pr_info("%s end async read, remained_pages:%ld read_pages:%ld total_pages:%ld\n",
				__func__, READ_ONCE(dbuf_cache->remained_pages),
				READ_ONCE(dbuf_cache->read_pages), tot_pages);
			break;
		}
		if (alloc_pages >= rem_pages && alloc_pages > done_pages &&
		    alloc_pages - done_pages >= BATCH_IO) {
			struct aizerofs_io io = {
				.filp = bin_file,
				.pos = pos * PAGE_SIZE,
				.len = BATCH_SIZE,
				.pages = dbuf_cache->pages,
			};
			pr_debug("%s allocated:%lx pos:%lx len:%lx nr:%d\n", __func__, alloc_pages, pos, io.len, BATCH_IO);
			ret = aizerofs_do_batch_io(&io, dbuf_cache);
			if (ret) {
				pr_err("%s failed to read pos:%lx len:%lx\n", __func__, pos, io.len);
				break;
			}
			pos += BATCH_IO;
			WRITE_ONCE(dbuf_cache->read_pages, dbuf_cache->read_pages + BATCH_IO);
		} else if (alloc_pages == tot_pages && done_pages < tot_pages) {
			int nr = (int)min_t(unsigned long, tot_pages - done_pages, BATCH_IO);
			struct aizerofs_io io = {
				.filp = bin_file,
				.pos = pos * PAGE_SIZE,
				.len = (unsigned long)nr * PAGE_SIZE,
				.pages = dbuf_cache->pages,
			};
			pr_debug("%s allocated:%lx pos:%lx len:%lx nr:%d\n", __func__, alloc_pages, pos, io.len, nr);
			ret = aizerofs_do_batch_io(&io, dbuf_cache);
			if (ret) {
				pr_err("%s failed to read pos:%lx len:%lx\n", __func__, pos, io.len);
				break;
			}
			pos += nr;
			WRITE_ONCE(dbuf_cache->read_pages, dbuf_cache->read_pages + nr);
		} else {
			schedule_timeout_uninterruptible(2);
		}

		if ((pos - offs) >= READ_ONCE(dbuf_cache->total_pages) ||
		    READ_ONCE(dbuf_cache->stop_io_worker)) {
			pr_info("%s end async read, remained_pages:%ld read_pages:%ld total_pages:%ld\n",
				__func__, READ_ONCE(dbuf_cache->remained_pages),
				READ_ONCE(dbuf_cache->read_pages),
				READ_ONCE(dbuf_cache->total_pages));
			break;
		}
	}
	filp_close(bin_file, NULL);
out_cred:
	revert_creds(old_cred);
	put_cred(worker_cred);
}

static inline int register_fsnotify_for_parent_dir(
		struct aizerofs_dma_buf_cache *dbuf_cache, struct path *path)
{
	int ret;
	struct dentry *parent_dentry;
	struct inode *parent_inode;
	struct fsnotify_inode_data *inode_data;

	mutex_lock(&dir_inode_mutex);
	parent_dentry = dget_parent(path->dentry);
	parent_inode = d_inode(parent_dentry);
	if (!parent_inode) {
		dput(parent_dentry);
		mutex_unlock(&dir_inode_mutex);
		return -ENOENT;
	}
	ihold(parent_inode);
	dput(parent_dentry);
	/* First we check if anyone has registered mark to parent_inode */
	if (!list_empty(&dir_inode_list)) {
		list_for_each_entry(inode_data, &dir_inode_list, list) {
			if (inode_data->parent_inode == parent_inode) {
				/* we don't set dbuf_cache->parent_mark! */
				spin_lock(&dbuf_cache->lock);
				dbuf_cache->parent_inode = parent_inode;
				spin_unlock(&dbuf_cache->lock);
				iput(parent_inode);
				mutex_unlock(&dir_inode_mutex);
				return 0;
			}
		}
	}
	inode_data = kzalloc(sizeof(struct fsnotify_inode_data), GFP_KERNEL);
	if (!inode_data) {
		iput(parent_inode);
		mutex_unlock(&dir_inode_mutex);
		return -ENOMEM;
	}
	pr_debug("%s:%d alloc inode_data:%pK\n", __func__, __LINE__, inode_data);
	inode_data->parent_inode = parent_inode;
	list_add_tail(&inode_data->list, &dir_inode_list);

	ret = aizerofs_register_fsnotify_mark((void *)inode_data, parent_inode, true);
	if (ret) {
		list_del(&inode_data->list);
		kfree(inode_data);
		iput(parent_inode);
		mutex_unlock(&dir_inode_mutex);
		pr_err("%s %d failed to register_fsnotify ret:%d\n",
				__func__, __LINE__, ret);
		return ret;
	}
	spin_lock(&dbuf_cache->lock);
	dbuf_cache->parent_inode = parent_inode;
	spin_unlock(&dbuf_cache->lock);
	iput(parent_inode);
	mutex_unlock(&dir_inode_mutex);
	return 0;
}

static int prepare_register_fsnotify(char *path, struct aizerofs_dma_buf_cache *dbuf_cache)
{
	struct path _path;
	struct inode *inode;
	int ret;

	ret = kern_path(path, LOOKUP_FOLLOW, &_path);
	if (ret) {
		pr_err("%s failed to open path:%s ret:%d\n", __func__, path, ret);
		return -EINVAL;
	}
	inode = d_inode(_path.dentry);
	ihold(inode);
	ret = aizerofs_register_fsnotify_mark((void *)dbuf_cache, inode, false);
	if (ret) {
		pr_err("%s %d failed to register_fsnotify:%s ret:%d\n",
			__func__, __LINE__, path, ret);
		goto put_path;
	}
	dbuf_cache->inode = inode;

	/* register fsnotify mark for parent dir */
	ret = register_fsnotify_for_parent_dir(dbuf_cache, &_path);
	if (ret)
		goto put_mark;

	path_put(&_path);
	iput(inode);

	return 0;

put_mark:
	{
		struct fsnotify_mark *mark = dbuf_cache->mark;
		struct fsnotify_group *group = mark ? mark->group : NULL;

		dbuf_cache->mark = NULL;
		dbuf_cache->inode = NULL;
		if (mark) {
			fsnotify_destroy_mark(mark, group);
			fsnotify_put_mark(mark);
			if (group)
				fsnotify_put_group(group);
		}
	}

put_path:
	path_put(&_path);
	iput(inode);

	return ret;
}

static struct aizerofs_dma_buf_cache *create_dbuf_cache(char *path,
						loff_t pos,
						loff_t size)
{
	unsigned int nr_pages;
	struct aizerofs_dma_buf_cache *dbuf_cache;

	if (!path || size <= 0 || (u64)size > SZ_2G)
		return NULL;

	/* create new dbuf_cache */
	dbuf_cache = kzalloc(sizeof(*dbuf_cache), GFP_KERNEL);
	if (!dbuf_cache)
		return NULL;

	/* add data to dbuf_cache */
	nr_pages = (unsigned int)DIV_ROUND_UP_ULL((u64)size, PAGE_SIZE);
	if (!nr_pages) {
		kfree(dbuf_cache);
		return NULL;
	}
	dbuf_cache->pages = __vmalloc_array(nr_pages, sizeof(struct page *),
							GFP_KERNEL);
	if (!dbuf_cache->pages) {
		kfree(dbuf_cache);
		return NULL;
	}
	dbuf_cache->pos = pos;
	dbuf_cache->total_pages = nr_pages;
	strscpy(dbuf_cache->bin_path, path, sizeof(dbuf_cache->bin_path));
	memset(dbuf_cache->pages, 0, nr_pages * sizeof(struct page *));
	kref_init(&dbuf_cache->ref);
	spin_lock_init(&dbuf_cache->lock);
	INIT_WORK(&dbuf_cache->io_worker, io_work);
	/* forbit shrink..., until call handle_dbuf_cache_release */
	dbuf_cache->flags |= DBUF_CACHE_DISABLE_SHRINK;
	smp_mb();

	if (enable_fsnotify) {
		if (prepare_register_fsnotify(path, dbuf_cache)) {
			pr_err("%s failed to prepare_register_fsnotify path:%s \n",
				__func__, path);
			kvfree(dbuf_cache->pages);
			kfree(dbuf_cache);
			return NULL;
		}
	}

	/* ref=1 belongs to dbuf_cache_list; active allocation holds ref=2 until release. */
	kref_get(&dbuf_cache->ref);
	spin_lock(&dbuf_cache_lock);
	list_add_tail_rcu(&dbuf_cache->list, &dbuf_cache_list);
	spin_unlock(&dbuf_cache_lock);

	pr_info_ratelimited("%s create dbuf_cache for %s total_pages:%ld pages:%pK [0]:%pK [nr_pages -1]:%pK\n",
		__func__, path, dbuf_cache->total_pages, dbuf_cache->pages,
		dbuf_cache->pages[0], dbuf_cache->pages[nr_pages - 1]);

	return dbuf_cache;
}

/********************* public hook func used by xxx_heap, eg system_heap *********************/
struct system_heap_buffer {
	struct dma_heap *heap;
	struct list_head attachments;
	struct mutex lock;
	unsigned long len;
	struct sg_table sg_table;
	int vmap_cnt;
	void *vaddr;

	bool uncached;
};

bool handle_dbuf_cache_release(struct dma_buf *dmabuf)
{
	struct aizerofs_dma_buf_cache *dbuf_cache;

	if (!dmabuf)
		return false;

	dbuf_cache = find_dmabuf_cache_by_dmabuf(dmabuf);
	if (!dbuf_cache)
		return false;

	spin_lock(&dbuf_cache->lock);
	/*
	 * AI app crashes before Async_io has been asked to stop by
	 * direct pass-through
	 */
	if (!dbuf_cache->stop_io_worker) {
		int i;
		struct system_heap_buffer *buffer = dmabuf->priv;
		struct sg_table *table;
		struct scatterlist *sg;
		bool do_destroy = false;

		if (dbuf_cache->flags & DBUF_CACHE_DEFERRED_DESTROY)
			dbuf_cache->is_destroying = DESTROY_STAGE1;
		dbuf_cache->dbuf = NULL;
		/* We must wait for async io to complete! */
		dbuf_cache->stop_io_worker = 1;
		spin_unlock(&dbuf_cache->lock);
		flush_work(&dbuf_cache->io_worker);

		table = &buffer->sg_table;
		for_each_sgtable_sg(table, sg, i) {
			struct page *page = sg_page(sg);

			__free_pages(page, compound_order(page));
		}

		spin_lock(&dbuf_cache->lock);
		if (dbuf_cache->flags & DBUF_CACHE_DEFERRED_DESTROY) {
			dbuf_cache->is_destroying = DESTROY_STAGE1;
			do_destroy = true;
		}
		dbuf_cache->read_pages = 0;
		dbuf_cache->allocated_pages = 0;
		dbuf_cache->remained_pages = 0;
		memset(dbuf_cache->pages, 0, dbuf_cache->total_pages * sizeof(struct page *));
		/* for drop metadata */
		dbuf_cache->flags &= ~(DBUF_CACHE_THREAD_IO_ERR |
				       DBUF_CACHE_DISABLE_SHRINK |
				       DBUF_CACHE_DEFERRED_DESTROY);

		pr_info("%s:%d(non-stopped-io) for %s remained_pages:%ld total_pages:%ld allocated_pages:%ld read_pages:%ld stop_io_worker:%d\n",
				__func__, __LINE__, dbuf_cache->bin_path, dbuf_cache->remained_pages, dbuf_cache->total_pages,
				dbuf_cache->allocated_pages, dbuf_cache->read_pages, dbuf_cache->stop_io_worker);
		spin_unlock(&dbuf_cache->lock);

		atomic64_inc(&aizerofs_perf_stat.kill_stat[AIZEROFS_RELEASE_HIT_KILL_WITH_AIO]);
		if (do_destroy) {
			put_dmabuf_cache(dbuf_cache);
			mutex_lock(&dbuf_cache_fsnotify_mutex);
			dmabuf_cache_destroy(dbuf_cache);
			mutex_unlock(&dbuf_cache_fsnotify_mutex);
			put_dmabuf_cache(dbuf_cache);
			return true;
		}
	} else {
		if (dbuf_cache->flags & (DBUF_CACHE_THREAD_IO_ERR | DBUF_CACHE_DEFERRED_DESTROY)) {
			int i;
			struct system_heap_buffer *buffer = dmabuf->priv;
			struct sg_table *table;
			struct scatterlist *sg;
			bool do_destroy = false;

			if (dbuf_cache->flags & DBUF_CACHE_DEFERRED_DESTROY)
				dbuf_cache->is_destroying = DESTROY_STAGE1;

			spin_unlock(&dbuf_cache->lock);

			table = &buffer->sg_table;
			for_each_sgtable_sg(table, sg, i) {
				struct page *page = sg_page(sg);

				__free_pages(page, compound_order(page));
			}

			spin_lock(&dbuf_cache->lock);

			pr_info("%s:%d(destroy) for %s remained_pages:%ld total_pages:%ld allocated_pages:%ld read_pages:%ld stop_io_worker:%d\n",
				__func__, __LINE__, dbuf_cache->bin_path, dbuf_cache->remained_pages, dbuf_cache->total_pages,
				dbuf_cache->allocated_pages, dbuf_cache->read_pages, dbuf_cache->stop_io_worker);
			if ((dbuf_cache->flags & DBUF_CACHE_DEFERRED_DESTROY) &&
			    dbuf_cache->is_destroying == DESTROY_STAGE1)
				do_destroy = true;
			dbuf_cache->dbuf = NULL;
			dbuf_cache->read_pages = 0;
			dbuf_cache->allocated_pages = 0;
			dbuf_cache->remained_pages = 0;
			memset(dbuf_cache->pages, 0, dbuf_cache->total_pages * sizeof(struct page *));
			dbuf_cache->flags &= ~(DBUF_CACHE_THREAD_IO_ERR |
					       DBUF_CACHE_DISABLE_SHRINK |
					       DBUF_CACHE_DEFERRED_DESTROY);
			spin_unlock(&dbuf_cache->lock);
			/* Drop active allocation ref and lookup ref. */
			put_dmabuf_cache(dbuf_cache);
			if (do_destroy) {
				mutex_lock(&dbuf_cache_fsnotify_mutex);
				dmabuf_cache_destroy(dbuf_cache);
				mutex_unlock(&dbuf_cache_fsnotify_mutex);
			}
			put_dmabuf_cache(dbuf_cache);

			return true;
		}

		pr_info("%s:%d(normal) for %s remained_pages:%ld total_pages:%ld allocated_pages:%ld read_pages:%ld stop_io_worker:%d\n",
				__func__, __LINE__, dbuf_cache->bin_path, dbuf_cache->remained_pages, dbuf_cache->total_pages,
				dbuf_cache->allocated_pages, dbuf_cache->read_pages, dbuf_cache->stop_io_worker);
		dbuf_cache->remained_pages = dbuf_cache->total_pages;
		dbuf_cache->dbuf = NULL;
		dbuf_cache->flags &= ~DBUF_CACHE_DISABLE_SHRINK;
		/* we have only one NUMA node */
		if (dbuf_cache->total_pages > 0 && dbuf_cache->pages &&
		    dbuf_cache->pages[0])
			mod_node_page_state(page_pgdat(dbuf_cache->pages[0]),
					NR_KERNEL_MISC_RECLAIMABLE, dbuf_cache->total_pages);
		spin_unlock(&dbuf_cache->lock);
	}

#if AIZEROFS_DISABLE_DCACHE
	dmabuf_cache_shrink(0, PAGE_COUNTER_MAX, dbuf_cache);
#endif
	/* Drop active allocation ref and lookup ref. */
	put_dmabuf_cache(dbuf_cache);
	put_dmabuf_cache(dbuf_cache);
	return true;
}
EXPORT_SYMBOL_GPL(handle_dbuf_cache_release);

struct aizerofs_dma_buf_cache *find_or_create_dbuf_cache(unsigned long *len)
{
	struct aizerofs_dma_buf_cache *dbuf_cache = NULL;
	/* decode param_idx from len */
	unsigned long real_len = *len & (SZ_4G - 1);
	/* Node: (1 << 63) for identify encode! */
	unsigned int param_idx = (*len >> 32) & (~(1 << 31));

	if (*len & BIT(63)) {
		*len = real_len;

		if (!aizerofs_enabled()) {
			pr_err("!!!!FIXME: call dbuf_cache allocation after disabling aizerofs\n");
			aizerofs_handle_put_param_idx(param_idx);
			return ERR_PTR(-ENOMEM);
		}

		/* case: use dbuf cache */
		dbuf_cache = find_dmabuf_cache_by_idx(param_idx);
		if (!dbuf_cache) {
			/* first: dbuf_cache->dbuf set null */
			dbuf_cache = create_dbuf_cache_by_idx(param_idx);
			if (!dbuf_cache) {
				pr_err("FIXME: fail to create_dbuf_cache\n");
				aizerofs_handle_put_param_idx(param_idx);
				return ERR_PTR(-ENOMEM);
			}
		} else if (IS_ERR(dbuf_cache)) {
			aizerofs_handle_put_param_idx(param_idx);
			goto out;
		}

		aizerofs_handle_put_param_idx(param_idx);
		{
			struct cred *new_cred = prepare_kernel_cred(current);
			const struct cred *old_cred;

			if (!new_cred) {
				spin_lock(&dbuf_cache->lock);
				dbuf_cache->flags &= ~DBUF_CACHE_DISABLE_SHRINK;
				spin_unlock(&dbuf_cache->lock);
				put_dmabuf_cache(dbuf_cache);
				return ERR_PTR(-ENOMEM);
			}
			spin_lock(&dbuf_cache->lock);
			old_cred = dbuf_cache->cred;
			dbuf_cache->cred = new_cred;
			spin_unlock(&dbuf_cache->lock);
			if (old_cred)
				put_cred(old_cred);
		}
		queue_work(system_power_efficient_wq, &dbuf_cache->io_worker);
	}

out:
	return dbuf_cache;
}
EXPORT_SYMBOL_GPL(find_or_create_dbuf_cache);

void dbuf_cache_add_pages(struct aizerofs_dma_buf_cache *dbuf_cache,
				 struct page *page, unsigned long idx)
{
	int j;
	unsigned long nr;

	if (!dbuf_cache || !page)
		return;

	/* All pages from sglist of dma-buf are added to dbuf_cache->pages */
	spin_lock(&dbuf_cache->lock);
	nr = compound_nr(page);
	if (idx >= dbuf_cache->total_pages || nr > dbuf_cache->total_pages - idx) {
		spin_unlock(&dbuf_cache->lock);
		return;
	}
	if (!dbuf_cache->pages[idx]) {
		for (j = 0; j < nr; j++)
			dbuf_cache->pages[idx + j] = page + j;
	}
	dbuf_cache->allocated_pages += nr;
	spin_unlock(&dbuf_cache->lock);
}
EXPORT_SYMBOL_GPL(dbuf_cache_add_pages);

void dbuf_cache_init_dbuf(struct aizerofs_dma_buf_cache *dbuf_cache,
				 struct dma_buf *dbuf)
{
	if (!aizerofs_enabled() || !dbuf_cache)
		return;

	/* reset/record dbuf_cache->dbuf */
	spin_lock(&dbuf_cache->lock);
	dbuf_cache->dbuf = dbuf;
	if (dbuf_cache->remained_pages > 0 && dbuf_cache->pages &&
	    dbuf_cache->pages[0])
		mod_node_page_state(page_pgdat(dbuf_cache->pages[0]),
				NR_KERNEL_MISC_RECLAIMABLE, -dbuf_cache->remained_pages);
	spin_unlock(&dbuf_cache->lock);
}
EXPORT_SYMBOL_GPL(dbuf_cache_init_dbuf);


void dbuf_cache_terminate_io_worker(struct aizerofs_dma_buf_cache *dbuf_cache)
{
	if (!dbuf_cache)
		return;

	spin_lock(&dbuf_cache->lock);
	dbuf_cache->dbuf = NULL;
	if (!dbuf_cache->stop_io_worker) {
		/* We must wait for async io to complete! */
		dbuf_cache->stop_io_worker = 1;
		spin_unlock(&dbuf_cache->lock);
		flush_work(&dbuf_cache->io_worker);

		spin_lock(&dbuf_cache->lock);
		dbuf_cache->read_pages = 0;
		dbuf_cache->allocated_pages = 0;
		dbuf_cache->remained_pages = 0;
		/*
		 * NOTE: we need clear dbuf_cache->pages,
		 * check in dbuf_cache_add_pages.
		 */
		if (dbuf_cache->pages)
			memset(dbuf_cache->pages, 0,
			       dbuf_cache->total_pages * sizeof(struct page *));
		/* for drop metadata */
		dbuf_cache->flags &= ~DBUF_CACHE_DISABLE_SHRINK;
		spin_unlock(&dbuf_cache->lock);

		atomic64_inc(&aizerofs_perf_stat.kill_stat[AIZEROFS_ALLOC_HIT_KILL_WITH_AIO]);
	} else {
		dbuf_cache->allocated_pages = 0;
		dbuf_cache->flags &= ~DBUF_CACHE_DISABLE_SHRINK;
		spin_unlock(&dbuf_cache->lock);
		atomic64_inc(&aizerofs_perf_stat.kill_stat[AIZEROFS_ALLOC_HIT_KILL_WITHOUT_AIO]);
	}

	pr_info("%s:%d total_pages:%ld read_pages:%ld remained_pages:%ld stop_io_worker:%d \n",
		__func__, __LINE__, dbuf_cache->total_pages, dbuf_cache->read_pages,
		dbuf_cache->remained_pages, dbuf_cache->stop_io_worker);
	put_dmabuf_cache(dbuf_cache);
}
EXPORT_SYMBOL_GPL(dbuf_cache_terminate_io_worker);

/********************* shrink func *********************/
static void dbuf_cache_release(struct kref *kref)
{
	struct aizerofs_dma_buf_cache *dbuf_cache =
		container_of(kref, struct aizerofs_dma_buf_cache, ref);

	vfree(dbuf_cache->pages);
	if (dbuf_cache->cred)
		put_cred(dbuf_cache->cred);
	kfree(dbuf_cache);
}

void put_dmabuf_cache(struct aizerofs_dma_buf_cache *dbuf_cache)
{
	if (dbuf_cache)
		kref_put(&dbuf_cache->ref, dbuf_cache_release);
}
EXPORT_SYMBOL_GPL(put_dmabuf_cache);

void dmabuf_cache_destroy(struct aizerofs_dma_buf_cache *target_cache)
{
	struct aizerofs_dma_buf_cache *dbuf_cache, *sync_dbuf_cache = NULL;

again:
	spin_lock(&dbuf_cache_lock);
	if (target_cache) {
		spin_lock(&target_cache->lock);
		if (!(target_cache->flags & DBUF_CACHE_DISABLE_SHRINK)
		    && !target_cache->remained_pages &&
		    target_cache->is_destroying ==  DESTROY_STAGE1) {
			pr_info_ratelimited("%s for %s inode:%pK enter stage2\n", __func__, target_cache->bin_path,
				target_cache->inode);
			target_cache->is_destroying = DESTROY_STAGE2;
			sync_dbuf_cache = target_cache;
			list_del_rcu(&target_cache->list);
		}
		spin_unlock(&target_cache->lock);
		goto unlock;
	}

	if (!list_empty(&dbuf_cache_list)) {
		list_for_each_entry_rcu(dbuf_cache, &dbuf_cache_list, list) {
			spin_lock(&dbuf_cache->lock);
			if (!(dbuf_cache->flags & DBUF_CACHE_DISABLE_SHRINK)
					&& !dbuf_cache->remained_pages &&
					dbuf_cache->is_destroying == DESTROY_STAGE1) {
				pr_info_ratelimited("%s for %s inode:%pK enter stage2\n", __func__, dbuf_cache->bin_path,
						dbuf_cache->inode);
				sync_dbuf_cache = dbuf_cache;
				dbuf_cache->is_destroying = DESTROY_STAGE2;
				list_del_rcu(&dbuf_cache->list);
				spin_unlock(&dbuf_cache->lock);
				break;
			}
			spin_unlock(&dbuf_cache->lock);
		}
	}

unlock:
	spin_unlock(&dbuf_cache_lock);

	if (sync_dbuf_cache) {
		synchronize_rcu();
		pr_info_ratelimited("%s dropping metadata for %s marks:%pK\n", __func__,
			sync_dbuf_cache->bin_path, sync_dbuf_cache->mark);
		async_free_mark(sync_dbuf_cache->mark);
		put_dmabuf_cache(sync_dbuf_cache);
		/* we are destroying all */
		if (!target_cache) {
			sync_dbuf_cache = NULL;
			goto again;
		}
	}
}

unsigned long dmabuf_cache_shrink(gfp_t gfp_mask, unsigned long nr_to_scan,
				 struct aizerofs_dma_buf_cache *target_cache)
{
	unsigned long nr_total = 0;
	struct page *page, *head;
	unsigned int order, nr;
	struct aizerofs_dma_buf_cache *dbuf_cache;
	int only_scan = 0;
	unsigned long last_valid_idx, idx;

	if (!nr_to_scan)
		only_scan = 1;

	rcu_read_lock();
	list_for_each_entry_rcu(dbuf_cache, &dbuf_cache_list, list) {
		if (only_scan) {
			if (!(READ_ONCE(dbuf_cache->flags) & DBUF_CACHE_DISABLE_SHRINK))
				nr_total += dbuf_cache->remained_pages;
		} else {
			if (target_cache && dbuf_cache != target_cache)
				continue;

			while (nr_total < nr_to_scan) {
				spin_lock(&dbuf_cache->lock);
				if ((READ_ONCE(dbuf_cache->flags) & DBUF_CACHE_DISABLE_SHRINK) ||
				     READ_ONCE(dbuf_cache->remained_pages) == 0 ||
				     READ_ONCE(dbuf_cache->is_destroying) == DESTROY_STAGE2) {
					spin_unlock(&dbuf_cache->lock);
					break;
				}

				if (unlikely(!dbuf_cache->pages)) {
					spin_unlock(&dbuf_cache->lock);
					break;
				}
				last_valid_idx = dbuf_cache->remained_pages - 1;
				page = dbuf_cache->pages[last_valid_idx];
				AIZEROFS_BUG_ON(!page);
				if (unlikely(!page)) {
					dbuf_cache->remained_pages--;
					spin_unlock(&dbuf_cache->lock);
					continue;
				}
				head = compound_head(page);
				order = compound_order(head);
				nr = compound_nr(head);
				if (!nr || nr > dbuf_cache->remained_pages) {
					spin_unlock(&dbuf_cache->lock);
					break;
				}

				for (idx = last_valid_idx - nr + 1; idx <= last_valid_idx; idx++)
					dbuf_cache->pages[idx] = NULL;
				dbuf_cache->remained_pages -= nr;
				dbuf_cache->nr_reclaimed += nr;

				spin_unlock(&dbuf_cache->lock);

				mod_node_page_state(page_pgdat(head), NR_KERNEL_MISC_RECLAIMABLE, -(long)nr);
				__free_pages(head, order);

				nr_total += nr;
			}
		}
	}
	rcu_read_unlock();

	return nr_total ? nr_total : SHRINK_STOP;
}

static unsigned long dmabuf_cache_shrink_count(struct shrinker *shrinker,
		struct shrink_control *sc)
{
	unsigned long ret;
	unsigned long available;

	/* Don't shrink when in aizerofs scene and available is engough. */
	available = si_mem_available();
	if ((aizerofs_scene == SCENE_IMAGE_SEGMENTATION_OR_INPAINTING) &&
		available > AIZEROFS_SCENE_SHRINK_AVAILABLE_WATER_MARK)
		return 0;

	ret = dmabuf_cache_shrink(sc->gfp_mask, 0, NULL);
	return (ret == SHRINK_STOP) ? 0 : ret;
}

static unsigned long dmabuf_cache_shrink_scan(struct shrinker *shrinker,
		struct shrink_control *sc)
{
	if (sc->nr_to_scan == 0)
		return 0;
	return dmabuf_cache_shrink(sc->gfp_mask, sc->nr_to_scan, NULL);
}

static int proc_dma_buf_cache_stat_show(struct seq_file *s, void *v)
{
	long i = 0, tot_size, valid_size, read_size;
	struct aizerofs_dma_buf_cache *dbuf_cache;

	seq_puts(s, "**************** Dma_buf Cache Statistics *****************\n");
	seq_puts(s, "aizerofs_kill_stat:\n");
	for (i = 0; i < NR_AIZEROFS_KILL_STAT_ITEMS; i++)
		seq_printf(s, " %s: %llu\n", aizerofs_kill_stat_text[i],
				atomic64_read(&aizerofs_perf_stat.kill_stat[i]));
	seq_puts(s, "\n");

	rcu_read_lock();
	list_for_each_entry_rcu(dbuf_cache, &dbuf_cache_list, list) {
		tot_size = dbuf_cache->total_pages << PAGE_SHIFT;
		valid_size = dbuf_cache->remained_pages << PAGE_SHIFT;
		read_size = dbuf_cache->read_pages << PAGE_SHIFT;
		seq_printf(s, "dbuf_cache:%ld bin_path:%s pos:%lld(byte)-%lld(page) dma_buf:%pK\n",
				i++, dbuf_cache->bin_path, dbuf_cache->pos, dbuf_cache->pos >> PAGE_SHIFT,
				dbuf_cache->dbuf);
		seq_printf(s, "  STATE -> disable_shrink:%d reclaimed:%ld\n",
				dbuf_cache->flags & DBUF_CACHE_DISABLE_SHRINK ? 1 : 0, dbuf_cache->nr_reclaimed);
		seq_printf(s, "  SIZE -> tot:[%ld page (%ld M) (%ld G)] valid:[%ld page (%ld M) (%ld G)] read:[%ld page (%ld M) (%ld G)]\n\n",
				dbuf_cache->total_pages, tot_size / SZ_1M, tot_size / SZ_1G,
				dbuf_cache->remained_pages, valid_size / SZ_1M, valid_size / SZ_1G,
				dbuf_cache->read_pages, read_size / SZ_1M, read_size /  SZ_1G);
	}
	rcu_read_unlock();

	return 0;
}

void dmabuf_caches_destroy_all(void)
{
	struct aizerofs_dma_buf_cache *dbuf_cache;
	char path[AIZEROFS_PATH_MAX];
	unsigned int iterations = 0;

	if (aizerofs_enabled())
		return;

	/* drop caches and metadata till dbuf_cache_list is empty */
	while (iterations++ < 1024) {
		path[0] = '\0';
		rcu_read_lock();
		list_for_each_entry_rcu(dbuf_cache, &dbuf_cache_list, list) {
			spin_lock(&dbuf_cache->lock);
			/*
			 * for dynamic switching off aizerofs, dma_buf's release() will
			 * destroy the releasing dbuf; also skip entries already destroying.
			 */
			if ((dbuf_cache->flags & DBUF_CACHE_DISABLE_SHRINK) ||
			    dbuf_cache->is_destroying) {
				spin_unlock(&dbuf_cache->lock);
				continue;
			}
			strscpy(path, dbuf_cache->bin_path, AIZEROFS_PATH_MAX);
			spin_unlock(&dbuf_cache->lock);
			break;
		}
		rcu_read_unlock();

		if (path[0] == '\0')
			break;

		dbuf_cache_drop_by_path(path);
		cond_resched();
	}
}
EXPORT_SYMBOL_GPL(dmabuf_caches_destroy_all);

static struct proc_dir_entry *g_dbuf_cache_dir;
static struct proc_dir_entry *g_dbuf_cache_stat;
static struct shrinker g_dbuf_cache_shrinker = {
	.count_objects = dmabuf_cache_shrink_count,
	.scan_objects = dmabuf_cache_shrink_scan,
	.seeks = DEFAULT_SEEKS,
	.batch = 0,
};
static bool g_dbuf_shrinker_registered;

int dmabuf_cache_init(void)
{
	int ret;

	timer_setup(&aizerofs_scene_timer, aizerofs_scene_timeout_callback,
		    TIMER_DEFERRABLE);
	ret = register_shrinker(&g_dbuf_cache_shrinker, "dmabuf-cache-shrinker");
	if (ret)
		return ret;
	g_dbuf_shrinker_registered = true;

	g_dbuf_cache_dir = proc_mkdir("dma_buf_cache", NULL);
	if (!g_dbuf_cache_dir) {
		unregister_shrinker(&g_dbuf_cache_shrinker);
		g_dbuf_shrinker_registered = false;
		return -ENOMEM;
	}
	g_dbuf_cache_stat = proc_create_single("dma_buf_cache_stat", 0400,
					      g_dbuf_cache_dir,
					      proc_dma_buf_cache_stat_show);
	if (!g_dbuf_cache_stat) {
		proc_remove(g_dbuf_cache_dir);
		g_dbuf_cache_dir = NULL;
		unregister_shrinker(&g_dbuf_cache_shrinker);
		g_dbuf_shrinker_registered = false;
		return -ENOMEM;
	}
	return 0;
}

void dmabuf_cache_exit(void)
{
	proc_remove(g_dbuf_cache_stat);
	g_dbuf_cache_stat = NULL;
	proc_remove(g_dbuf_cache_dir);
	g_dbuf_cache_dir = NULL;
	timer_delete_sync(&aizerofs_scene_timer);
	if (g_dbuf_shrinker_registered) {
		unregister_shrinker(&g_dbuf_cache_shrinker);
		g_dbuf_shrinker_registered = false;
	}
	dmabuf_caches_destroy_all();
	flush_work(&deferred_fsnotify_work);
	{
		struct fsnotify_inode_data *inode_data, *tmp;

		mutex_lock(&dir_inode_mutex);
		list_for_each_entry_safe(inode_data, tmp, &dir_inode_list, list) {
			async_free_mark(inode_data->mark);
			list_del(&inode_data->list);
			kfree(inode_data);
		}
		mutex_unlock(&dir_inode_mutex);
	}
	flush_work(&deferred_remove_marks);
	{
		struct aizerofs_param_data *param_data;
		int id;

		mutex_lock(&dbuf_cache_param_idr_mutex);
		idr_for_each_entry(&dbuf_cache_param_idr, param_data, id)
			kfree(param_data);
		idr_destroy(&dbuf_cache_param_idr);
		mutex_unlock(&dbuf_cache_param_idr_mutex);
	}
}
