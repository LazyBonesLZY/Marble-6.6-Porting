// SPDX-License-Identifier: GPL-2.0-only
/*
 * Marble ColorOS P5 HybridSwap / NandSwap engine for canonical zram.ko.
 *
 * Linux 6.6.165 KABI-clean design:
 *  - ZERO struct mem_cgroup layout change: per-memcg memcg_hybs state lives in
 *    hybs_xa (xarray keyed by (unsigned int)READ_ONCE(memcg->id.id)), cleaned up on
 *    android_vh_mem_cgroup_{id_remove,free}.
 *  - ZERO pg_data_t layout change: hybridswapd state lives in hybs_nodes[].
 *  - ZERO struct zram_table_entry bloat when disabled: per-slot memcg id lives
 *    in zram->slot_memcg (allocated in hybridswap_meta_alloc).
 *  - Uses marble_osvelte_test_scene(MM_SCENE_DISPLAY_OFF) instead of DT panel
 *    notifier dependency so zram.ko stays early-boot clean.
 */
#define pr_fmt(fmt) "hybridswap: " fmt

#include <linux/atomic.h>
#include <linux/blkdev.h>
#include <linux/cpufreq.h>
#include <linux/cpumask.h>
#include <linux/cred.h>
#include <linux/device.h>
#include <linux/freezer.h>
#include <linux/jiffies.h>
#include <linux/kernel.h>
#include <linux/kthread.h>
#include <linux/ktime.h>
#include <linux/list.h>
#include <linux/marble_mm_osvelte.h>
#include <linux/memcontrol.h>
#include <linux/mm.h>
#include <linux/mmzone.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/proc_fs.h>
#include <linux/rcupdate.h>
#include <linux/refcount.h>
#include <linux/seq_file.h>
#include <linux/sizes.h>
#include <linux/slab.h>
#include <linux/spinlock.h>
#include <linux/string.h>
#include <linux/suspend.h>
#include <linux/swap.h>
#include <linux/uaccess.h>
#include <linux/vmalloc.h>
#include <linux/wait.h>
#include <linux/xarray.h>
#include <trace/hooks/mm.h>

#include "../zram_drv.h"
#include "hybridswap.h"

#define HYB_DEFAULT_WM_RATIO		70U
#define HYB_DEFAULT_QUOTA_DAY_BYTES	(2ULL << 30) /* 2 GiB/day default */
#define HYB_PATH_MAX			128

struct memcg_hybs {
	struct mem_cgroup *memcg;
	unsigned int mcg_id;
	refcount_t usage;
	struct rcu_head rcu;
	struct list_head score_node;
	bool dead;
	atomic64_t app_score;
	atomic_t ub_mem2zram_ratio;
	atomic_t ub_zram2ufs_ratio;
	atomic_t ub_ufs2zram_ratio;
	atomic_t refault_threshold;
	atomic64_t zram_stored_pages;
	atomic64_t disk_stored_pages;
};

struct hybridswapd_node {
	struct task_struct *tsk;
	wait_queue_head_t wq;
	atomic_t wake_flag;
	atomic64_t wakes;
	atomic64_t reclaimed;
};

static DEFINE_XARRAY_FLAGS(hybs_xa, XA_FLAGS_LOCK_IRQ);
static DEFINE_SPINLOCK(hybs_score_lock);
static LIST_HEAD(hybs_score_list);
static struct kmem_cache *hybs_cache;
static struct hybridswapd_node hybs_nodes[MAX_NUMNODES];
static DEFINE_MUTEX(hybs_zram_lock);
static struct zram __rcu *g_hybs_zram;

static atomic_t hybs_ready = ATOMIC_INIT(0);
static bool hybs_initialized;
static atomic_t hybs_enable = ATOMIC_INIT(0);
static atomic_t hybs_core_enable = ATOMIC_INIT(0);
static atomic_t hybs_swapd_pause = ATOMIC_INIT(0);
static atomic_t hybs_pm_suspended = ATOMIC_INIT(0);
static bool hybs_pm_registered;
static unsigned long hybs_backoff_until;
static atomic_t hybs_fn_enable = ATOMIC_INIT(0);
static atomic_t hybs_ui_ctrl = ATOMIC_INIT(0);
static atomic_t hybs_life_protect = ATOMIC_INIT(1);
static atomic_t hybs_loglevel = ATOMIC_INIT(0);
static atomic_t hybs_dev_life = ATOMIC_INIT(100);
static atomic_t hybs_wm_ratio = ATOMIC_INIT(HYB_DEFAULT_WM_RATIO);
static atomic_t hybs_zram_limit_mb = ATOMIC_INIT(0);
static atomic_t hybs_zram_increase_mb = ATOMIC_INIT(0);
static atomic64_t hybs_quota_day = ATOMIC64_INIT(HYB_DEFAULT_QUOTA_DAY_BYTES);
static atomic64_t hybs_quota_used = ATOMIC64_INIT(0);
static atomic64_t hybs_reclaim_in = ATOMIC64_INIT(0);
static atomic64_t hybs_reclaim_out = ATOMIC64_INIT(0);
static atomic64_t hybs_fault_in = ATOMIC64_INIT(0);
static atomic64_t hybs_tracked_slots = ATOMIC64_INIT(0);

#define HYB_ERR_RING_SIZE	8

struct hybs_err_entry {
	u32 point;
	u32 index;
	int ext_id;
	ktime_t time;
	char task_comm[TASK_COMM_LEN];
};

static DEFINE_SPINLOCK(hybs_err_lock);
static struct hybs_err_entry hybs_err_ring[HYB_ERR_RING_SIZE];
static unsigned int hybs_err_head;
static unsigned int hybs_err_count;

static void hybs_record_err(u32 point, u32 index, int ext_id)
{
	unsigned long flags;
	struct hybs_err_entry *e;

	spin_lock_irqsave(&hybs_err_lock, flags);
	e = &hybs_err_ring[hybs_err_head];
	e->point = point;
	e->index = index;
	e->ext_id = ext_id;
	e->time = ktime_get();
	strscpy(e->task_comm, current->comm, sizeof(e->task_comm));
	hybs_err_head = (hybs_err_head + 1) % HYB_ERR_RING_SIZE;
	if (hybs_err_count < HYB_ERR_RING_SIZE)
		hybs_err_count++;
	spin_unlock_irqrestore(&hybs_err_lock, flags);
}

static char hybs_loop_path[HYB_PATH_MAX];
static DEFINE_MUTEX(hybs_loop_lock);

static struct proc_dir_entry *nandswap_dir;
static struct proc_dir_entry *ns_swap_ctrl;
static struct proc_dir_entry *ns_fn_enable;
static struct proc_dir_entry *ns_swap_stat;
static struct proc_dir_entry *ns_life_protect;
static struct proc_dir_entry *ns_dev_life;
static struct proc_dir_entry *ns_ui_ctrl;

static bool hybs_caller_allowed(void)
{
	return capable(CAP_SYS_ADMIN) || uid_eq(current_uid(), KUIDT_INIT(1000));
}

static void hybs_free_rcu(struct rcu_head *rcu)
{
	struct memcg_hybs *h = container_of(rcu, struct memcg_hybs, rcu);

	kmem_cache_free(hybs_cache, h);
}

static void hybs_put(struct memcg_hybs *h)
{
	if (h && refcount_dec_and_test(&h->usage))
		call_rcu(&h->rcu, hybs_free_rcu);
}

static struct memcg_hybs *hybs_get_by_id(unsigned int id)
{
	struct memcg_hybs *h;

	if (!id)
		return NULL;
	rcu_read_lock();
	h = xa_load(&hybs_xa, id);
	if (h && !refcount_inc_not_zero(&h->usage))
		h = NULL;
	rcu_read_unlock();
	return h;
}

static struct memcg_hybs *hybs_ensure(struct mem_cgroup *memcg, gfp_t gfp)
{
	struct memcg_hybs *h, *old;
	unsigned int id;

	if (!memcg || !hybs_cache || !atomic_read(&hybs_ready))
		return NULL;
	id = (unsigned int)READ_ONCE(memcg->id.id);
	if (!id)
		return NULL;

	h = hybs_get_by_id(id);
	if (h)
		return h;

	h = kmem_cache_zalloc(hybs_cache, gfp);
	if (!h)
		return NULL;
	h->memcg = memcg;
	h->mcg_id = id;
	refcount_set(&h->usage, 2); /* 1 for hybs_xa, 1 returned to caller */
	INIT_LIST_HEAD(&h->score_node);
	atomic64_set(&h->app_score, 300);
	atomic_set(&h->ub_mem2zram_ratio, 80);
	atomic_set(&h->ub_zram2ufs_ratio, 50);
	atomic_set(&h->ub_ufs2zram_ratio, 100);
	atomic_set(&h->refault_threshold, 50);

	{
		XA_STATE(xas, &hybs_xa, id);
		unsigned long xa_flags;

		do {
			xa_lock_irqsave(&hybs_xa, xa_flags);
			old = xas_load(&xas);
			if (!old)
				xas_store(&xas, h);
			xa_unlock_irqrestore(&hybs_xa, xa_flags);
		} while (xas_nomem(&xas, gfp));
		if (xas_error(&xas)) {
			kmem_cache_free(hybs_cache, h);
			return NULL;
		}
	}
	if (old) {
		kmem_cache_free(hybs_cache, h);
		return hybs_get_by_id(id);
	}
	return h;
}

static void hybs_score_insert(struct memcg_hybs *h)
{
	struct list_head *pos;
	unsigned long flags;
	s64 score = atomic64_read(&h->app_score);

	spin_lock_irqsave(&hybs_score_lock, flags);
	if (h->dead) {
		spin_unlock_irqrestore(&hybs_score_lock, flags);
		return;
	}
	list_for_each(pos, &hybs_score_list) {
		struct memcg_hybs *cur = list_entry(pos, struct memcg_hybs, score_node);

		if (atomic64_read(&cur->app_score) < score)
			break;
	}
	list_move_tail(&h->score_node, pos);
	spin_unlock_irqrestore(&hybs_score_lock, flags);
}

static void hybs_remove_by_id(unsigned int id)
{
	struct memcg_hybs *h;
	unsigned long flags;

	if (!id)
		return;
	xa_lock_irqsave(&hybs_xa, flags);
	h = __xa_erase(&hybs_xa, id);
	xa_unlock_irqrestore(&hybs_xa, flags);
	if (!h)
		return;
	spin_lock_irqsave(&hybs_score_lock, flags);
	h->dead = true;
	list_del_init(&h->score_node);
	spin_unlock_irqrestore(&hybs_score_lock, flags);
	hybs_put(h);
}

static void hybs_drain_xa(void)
{
	unsigned long idx = 0;

	rcu_read_lock();
	while (xa_find(&hybs_xa, &idx, ULONG_MAX, XA_PRESENT)) {
		unsigned int id = (unsigned int)idx;

		rcu_read_unlock();
		hybs_remove_by_id(id);
		if (idx == ULONG_MAX) {
			rcu_read_lock();
			break;
		}
		idx++;
		rcu_read_lock();
	}
	rcu_read_unlock();
}

static void vh_memcg_online(void *unused, struct cgroup_subsys_state *css,
			    struct mem_cgroup *memcg)
{
	struct memcg_hybs *h = hybs_ensure(memcg, __GFP_HIGH | __GFP_NOWARN);

	if (h) {
		hybs_score_insert(h);
		hybs_put(h);
	}
}

static void vh_memcg_offline(void *unused, struct cgroup_subsys_state *css,
			     struct mem_cgroup *memcg)
{
	struct memcg_hybs *h;
	unsigned long flags;

	if (!memcg)
		return;
	h = hybs_get_by_id((unsigned int)READ_ONCE(memcg->id.id));
	if (!h)
		return;
	spin_lock_irqsave(&hybs_score_lock, flags);
	list_del_init(&h->score_node);
	spin_unlock_irqrestore(&hybs_score_lock, flags);
	hybs_put(h);
}

static void vh_memcg_id_remove(void *unused, struct mem_cgroup *memcg)
{
	if (memcg)
		hybs_remove_by_id((unsigned int)READ_ONCE(memcg->id.id));
}

static void vh_memcg_free(void *unused, struct mem_cgroup *memcg)
{
	if (memcg)
		hybs_remove_by_id((unsigned int)READ_ONCE(memcg->id.id));
}

bool hybridswap_core_enabled(void)
{
	return atomic_read(&hybs_enable) && atomic_read(&hybs_core_enable);
}
EXPORT_SYMBOL_GPL(hybridswap_core_enabled);

static unsigned long hybs_zram_used_pages(struct zram *zram)
{
	if (!zram || !zram->mem_pool)
		return 0;
	return zs_get_total_pages(zram->mem_pool);
}

bool free_zram_is_ok(void)
{
	struct zram *zram;
	unsigned long limit_mb, used_pages = 0;

	if (!atomic_read(&hybs_ready))
		return true;
	limit_mb = (unsigned long)atomic_read(&hybs_zram_limit_mb);
	if (!limit_mb)
		return true;
	rcu_read_lock();
	zram = rcu_dereference(g_hybs_zram);
	if (zram)
		used_pages = hybs_zram_used_pages(zram);
	rcu_read_unlock();
	if (!zram)
		return true;
	return (used_pages >> (20 - PAGE_SHIFT)) < limit_mb;
}
EXPORT_SYMBOL_GPL(free_zram_is_ok);

int hybridswap_meta_alloc(struct zram *zram, size_t num_pages)
{
	u16 *ids, *old;

	ids = vzalloc(array_size(num_pages, sizeof(*ids)));
	if (!ids) {
		hybs_record_err(1, 0, -ENOMEM);
		return -ENOMEM;
	}
	mutex_lock(&hybs_zram_lock);
	old = rcu_replace_pointer(zram->slot_memcg, ids,
				  lockdep_is_held(&hybs_zram_lock));
	rcu_assign_pointer(g_hybs_zram, zram);
	mutex_unlock(&hybs_zram_lock);
	if (old) {
		synchronize_rcu();
		vfree(old);
	}
	return 0;
}

void hybridswap_meta_free(struct zram *zram)
{
	bool detached = false;
	u16 *old;

	mutex_lock(&hybs_zram_lock);
	old = rcu_replace_pointer(zram->slot_memcg, NULL,
				  lockdep_is_held(&hybs_zram_lock));
	if (rcu_dereference_protected(g_hybs_zram, lockdep_is_held(&hybs_zram_lock)) == zram) {
		RCU_INIT_POINTER(g_hybs_zram, NULL);
		detached = true;
	}
	mutex_unlock(&hybs_zram_lock);
	if (detached || old)
		synchronize_rcu();
	vfree(old);
}

void hybridswap_track(struct zram *zram, u32 index, struct mem_cgroup *memcg)
{
	struct memcg_hybs *h;
	u16 *slots;
	unsigned int id, old_id = 0;

	if (!zram || !memcg || !atomic_read(&hybs_ready))
		return;
	if (index >= (zram->disksize >> PAGE_SHIFT))
		return;
	id = (unsigned int)READ_ONCE(memcg->id.id);
	if (!id || id > U16_MAX)
		return;

	rcu_read_lock();
	slots = rcu_dereference(zram->slot_memcg);
	if (!slots) {
		rcu_read_unlock();
		return;
	}
	h = hybs_ensure(memcg, __GFP_HIGH | __GFP_NOWARN);
	if (!h) {
		rcu_read_unlock();
		hybs_record_err(2, index, (int)id);
		return;
	}
	old_id = READ_ONCE(slots[index]);
	WRITE_ONCE(slots[index], (u16)id);
	rcu_read_unlock();

	if (old_id) {
		struct memcg_hybs *old_h = hybs_get_by_id(old_id);

		if (old_h) {
			atomic64_dec_if_positive(&old_h->zram_stored_pages);
			hybs_put(old_h);
		}
	} else {
		atomic64_inc(&hybs_tracked_slots);
	}
	atomic64_inc(&h->zram_stored_pages);
	hybs_put(h);
}

void hybridswap_untrack(struct zram *zram, u32 index)
{
	unsigned int id;
	struct memcg_hybs *h;
	u16 *slots;

	if (!zram)
		return;
	if (index >= (zram->disksize >> PAGE_SHIFT))
		return;
	rcu_read_lock();
	slots = rcu_dereference(zram->slot_memcg);
	if (!slots) {
		rcu_read_unlock();
		return;
	}
	id = READ_ONCE(slots[index]);
	if (id)
		WRITE_ONCE(slots[index], 0);
	rcu_read_unlock();
	if (!id)
		return;
	h = hybs_get_by_id(id);
	if (h) {
		atomic64_dec_if_positive(&h->zram_stored_pages);
		hybs_put(h);
	}
	atomic64_dec_if_positive(&hybs_tracked_slots);
}

void hybridswap_unbind(struct zram *zram)
{
	struct zram *bound = rcu_access_pointer(g_hybs_zram);
	unsigned long idx;
	struct memcg_hybs *h;

	if (zram && bound && bound != zram)
		return;

	rcu_read_lock();
	xa_for_each(&hybs_xa, idx, h) {
		atomic64_set(&h->zram_stored_pages, 0);
		atomic64_set(&h->disk_stored_pages, 0);
	}
	rcu_read_unlock();
	atomic64_set(&hybs_tracked_slots, 0);
}

static void hybs_wake_swapd(int nid)
{
	struct hybridswapd_node *n;

	if (!atomic_read(&hybs_enable) || atomic_read(&hybs_swapd_pause) ||
	    atomic_read(&hybs_pm_suspended))
		return;
	if (READ_ONCE(hybs_backoff_until) &&
	    time_before(jiffies, READ_ONCE(hybs_backoff_until)))
		return;
	if (nid < 0 || nid >= MAX_NUMNODES)
		nid = 0;
	n = &hybs_nodes[nid];
	if (!n->tsk)
		return;
	if (atomic_xchg(&n->wake_flag, 1) == 0) {
		atomic64_inc(&n->wakes);
		wake_up_interruptible(&n->wq);
	}
}

static unsigned long hybs_avail_low_pages(void)
{
	unsigned long low = totalram_pages() / 10;

	return clamp_t(unsigned long, low,
		       SZ_128M >> PAGE_SHIFT, SZ_512M >> PAGE_SHIFT);
}

static bool hybs_memory_pressure_high(void)
{
	return (unsigned long)si_mem_available() < hybs_avail_low_pages();
}

static void vh_slowpath_end(void *unused, gfp_t *gfp_mask, unsigned int order,
			    unsigned long alloc_start, u64 stime,
			    unsigned long did_some_progress,
			    unsigned long pages_reclaimed, int retry_loop_count)
{
	if (!atomic_read(&hybs_enable) || atomic_read(&hybs_swapd_pause) ||
	    atomic_read(&hybs_pm_suspended))
		return;
	/*
	 * GFP_NOWAIT sets __GFP_KSWAPD_RECLAIM without __GFP_DIRECT_RECLAIM
	 * and may run under arbitrary spinlocks (rq->lock, pi_lock, lru_lock,
	 * zram_slot_lock). Never call wake_up_interruptible() unless the
	 * allocation context is blocking and preemptible, and only under real
	 * low-memory pressure.
	 */
	if (order > 0 || !gfp_mask || !(*gfp_mask & __GFP_KSWAPD_RECLAIM) ||
	    !gfpflags_allow_blocking(*gfp_mask) || !preemptible() ||
	    (current->flags & (PF_MEMALLOC | PF_MEMALLOC_NOFS | PF_MEMALLOC_NOIO)))
		return;
	if (!free_zram_is_ok() || !hybs_memory_pressure_high())
		return;
	if (marble_osvelte_test_scene(MM_SCENE_DISPLAY_OFF) ||
	    pages_reclaimed == 0)
		hybs_wake_swapd(0);
}

static unsigned long hybs_reclaim_once(void)
{
	struct mem_cgroup *memcg;
	unsigned long total = 0;
	unsigned int reclaimed_groups = 0;

	if (!atomic_read(&hybs_enable) || atomic_read(&hybs_swapd_pause) ||
	    atomic_read(&hybs_pm_suspended))
		return 0;
	if (!free_zram_is_ok() || !hybs_memory_pressure_high())
		return 0;
	if (atomic_read(&hybs_life_protect) &&
	    atomic64_read(&hybs_quota_used) >= atomic64_read(&hybs_quota_day))
		return 0;

	memcg = mem_cgroup_iter(NULL, NULL, NULL);
	while (memcg) {
		if (!mem_cgroup_is_root(memcg) &&
		    reclaimed_groups < 8 && !kthread_should_stop() &&
		    !freezing(current) && !atomic_read(&hybs_pm_suspended) &&
		    !atomic_read(&hybs_swapd_pause) &&
		    free_zram_is_ok() && hybs_memory_pressure_high() &&
		    page_counter_read(&memcg->memory) >= 128) {
			unsigned long got;

			got = try_to_free_mem_cgroup_pages(
				memcg, 64, GFP_KERNEL,
				MEMCG_RECLAIM_MAY_SWAP | MEMCG_RECLAIM_PROACTIVE);
			total += got;
			reclaimed_groups++;
		}
		memcg = mem_cgroup_iter(NULL, memcg, NULL);
	}
	if (total)
		atomic64_add(total, &hybs_reclaim_in);
	return total;
}

static bool hybs_pin_little_cores(void)
{
	struct cpumask mask;
	unsigned int cpu, min_max_freq = UINT_MAX;
	bool found_policy = false, all_policies = true;

	for_each_possible_cpu(cpu) {
		struct cpufreq_policy *pol = cpufreq_cpu_get(cpu);

		if (!pol) {
			all_policies = false;
			continue;
		}
		found_policy = true;
		if (pol->cpuinfo.max_freq && pol->cpuinfo.max_freq < min_max_freq)
			min_max_freq = pol->cpuinfo.max_freq;
		cpufreq_cpu_put(pol);
	}

	cpumask_clear(&mask);
	if (found_policy && min_max_freq != UINT_MAX) {
		for_each_possible_cpu(cpu) {
			struct cpufreq_policy *pol = cpufreq_cpu_get(cpu);

			if (!pol)
				continue;
			if (pol->cpuinfo.max_freq == min_max_freq)
				cpumask_set_cpu(cpu, &mask);
			cpufreq_cpu_put(pol);
		}
	}
	if (cpumask_empty(&mask)) {
		int i;

		for (i = 0; i < min_t(int, 4, nr_cpu_ids); i++) {
			if (cpu_possible(i))
				cpumask_set_cpu(i, &mask);
		}
	}
	if (!cpumask_empty(&mask) && !cpumask_equal(current->cpus_ptr, &mask))
		set_cpus_allowed_ptr(current, &mask);
	return found_policy && all_policies;
}

static int hybridswapd_fn(void *data)
{
	struct hybridswapd_node *n = data;
	bool pinned;

	pinned = hybs_pin_little_cores();
	/*
	 * Do NOT set PF_KSWAPD: under MGLRU (CONFIG_LRU_GEN_ENABLED=y),
	 * set_mm_walk()/clear_mm_walk() treat PF_KSWAPD as the sole kswapd0,
	 * leaking kzalloc'd lru_gen_mm_walk or racing on pgdat->mm_walk.
	 */
	current->flags |= PF_MEMALLOC;
	set_freezable();

	while (!kthread_should_stop()) {
		unsigned long reclaimed;

		wait_event_freezable(n->wq,
				     kthread_should_stop() ||
				     atomic_read(&n->wake_flag) != 0);
		if (kthread_should_stop())
			break;
		if (!pinned)
			pinned = hybs_pin_little_cores();
		atomic_set(&n->wake_flag, 0);
		reclaimed = hybs_reclaim_once();
		if (reclaimed) {
			WRITE_ONCE(hybs_backoff_until,
				   jiffies + msecs_to_jiffies(200));
			atomic64_add(reclaimed, &n->reclaimed);
		} else {
			WRITE_ONCE(hybs_backoff_until,
				   jiffies + msecs_to_jiffies(500));
		}
	}

	current->flags &= ~PF_MEMALLOC;
	return 0;
}

static int hybs_pm_event(struct notifier_block *nb, unsigned long event,
			 void *unused)
{
	switch (event) {
	case PM_SUSPEND_PREPARE:
		atomic_set(&hybs_pm_suspended, 1);
		break;
	case PM_POST_SUSPEND:
		atomic_set(&hybs_pm_suspended, 0);
		break;
	default:
		break;
	}
	return NOTIFY_DONE;
}

static struct notifier_block hybs_pm_nb = {
	.notifier_call = hybs_pm_event,
};

/* ---------------- sysfs /sys/block/zramX/hybridswap_* ---------------- */
static int hybs_parse_uint(const char *buf, unsigned int max_val, unsigned int *out)
{
	unsigned int v;

	if (kstrtouint(buf, 0, &v) || v > max_val)
		return -EINVAL;
	*out = v;
	return 0;
}

ssize_t hybridswap_enable_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	return sysfs_emit(buf, "%d\n", atomic_read(&hybs_enable));
}

ssize_t hybridswap_enable_store(struct device *dev, struct device_attribute *attr,
				const char *buf, size_t len)
{
	unsigned int v;

	if (hybs_parse_uint(buf, 1, &v))
		return -EINVAL;
	atomic_set(&hybs_enable, (int)v);
	if (v && hybs_memory_pressure_high())
		hybs_wake_swapd(0);
	return len;
}

ssize_t hybridswap_core_enable_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	return sysfs_emit(buf, "%d\n", atomic_read(&hybs_core_enable));
}

ssize_t hybridswap_core_enable_store(struct device *dev, struct device_attribute *attr,
				     const char *buf, size_t len)
{
	unsigned int v;

	if (hybs_parse_uint(buf, 1, &v))
		return -EINVAL;
	atomic_set(&hybs_core_enable, (int)v);
	return len;
}

ssize_t hybridswap_swapd_pause_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	return sysfs_emit(buf, "%d\n", atomic_read(&hybs_swapd_pause));
}

ssize_t hybridswap_swapd_pause_store(struct device *dev, struct device_attribute *attr,
				     const char *buf, size_t len)
{
	unsigned int v;

	if (hybs_parse_uint(buf, 1, &v))
		return -EINVAL;
	atomic_set(&hybs_swapd_pause, (int)v);
	return len;
}

ssize_t hybridswap_loop_device_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	ssize_t ret;

	mutex_lock(&hybs_loop_lock);
	ret = sysfs_emit(buf, "%s\n", hybs_loop_path);
	mutex_unlock(&hybs_loop_lock);
	return ret;
}

ssize_t hybridswap_loop_device_store(struct device *dev, struct device_attribute *attr,
				     const char *buf, size_t len)
{
	size_t n = min_t(size_t, len, HYB_PATH_MAX - 1);
	char *trimmed;

	mutex_lock(&hybs_loop_lock);
	memcpy(hybs_loop_path, buf, n);
	hybs_loop_path[n] = '\0';
	trimmed = strim(hybs_loop_path);
	if (trimmed != hybs_loop_path)
		memmove(hybs_loop_path, trimmed, strlen(trimmed) + 1);
	mutex_unlock(&hybs_loop_lock);
	return len;
}

ssize_t hybridswap_dev_life_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	return sysfs_emit(buf, "%d\n", atomic_read(&hybs_dev_life));
}

ssize_t hybridswap_dev_life_store(struct device *dev, struct device_attribute *attr,
				  const char *buf, size_t len)
{
	unsigned int v;

	if (hybs_parse_uint(buf, 100, &v))
		return -EINVAL;
	atomic_set(&hybs_dev_life, (int)v);
	return len;
}

ssize_t hybridswap_quota_day_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	return sysfs_emit(buf, "%lld\n", atomic64_read(&hybs_quota_day));
}

ssize_t hybridswap_quota_day_store(struct device *dev, struct device_attribute *attr,
				   const char *buf, size_t len)
{
	u64 v;

	if (kstrtou64(buf, 0, &v) || v > (64ULL << 30))
		return -EINVAL;
	atomic64_set(&hybs_quota_day, (s64)v);
	return len;
}

ssize_t hybridswap_loglevel_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	return sysfs_emit(buf, "%d\n", atomic_read(&hybs_loglevel));
}

ssize_t hybridswap_loglevel_store(struct device *dev, struct device_attribute *attr,
				  const char *buf, size_t len)
{
	unsigned int v;

	if (hybs_parse_uint(buf, 5, &v))
		return -EINVAL;
	atomic_set(&hybs_loglevel, (int)v);
	return len;
}

ssize_t hybridswap_stored_wm_ratio_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	return sysfs_emit(buf, "%d\n", atomic_read(&hybs_wm_ratio));
}

ssize_t hybridswap_stored_wm_ratio_store(struct device *dev, struct device_attribute *attr,
					 const char *buf, size_t len)
{
	unsigned int v;

	if (hybs_parse_uint(buf, 100, &v))
		return -EINVAL;
	atomic_set(&hybs_wm_ratio, (int)v);
	return len;
}

ssize_t hybridswap_zram_used_limit_mb_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	return sysfs_emit(buf, "%d\n", atomic_read(&hybs_zram_limit_mb));
}

ssize_t hybridswap_zram_used_limit_mb_store(struct device *dev, struct device_attribute *attr,
					    const char *buf, size_t len)
{
	unsigned int v;

	if (hybs_parse_uint(buf, 65536, &v))
		return -EINVAL;
	atomic_set(&hybs_zram_limit_mb, (int)v);
	return len;
}

ssize_t hybridswap_zram_increase_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	return sysfs_emit(buf, "%d\n", atomic_read(&hybs_zram_increase_mb));
}

ssize_t hybridswap_zram_increase_store(struct device *dev, struct device_attribute *attr,
				       const char *buf, size_t len)
{
	unsigned int v;

	if (hybs_parse_uint(buf, 16384, &v))
		return -EINVAL;
	atomic_set(&hybs_zram_increase_mb, (int)v);
	return len;
}

ssize_t hybridswap_psi_stat_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	return sysfs_emit(buf, "enable=%d pause=%d display_off=%d wakes=%lld reclaimed=%lld\n",
			  atomic_read(&hybs_enable),
			  atomic_read(&hybs_swapd_pause),
			  marble_osvelte_test_scene(MM_SCENE_DISPLAY_OFF) ? 1 : 0,
			  atomic64_read(&hybs_nodes[0].wakes),
			  atomic64_read(&hybs_nodes[0].reclaimed));
}

ssize_t hybridswap_stat_snap_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct zram *zram;
	u64 bd_cnt = 0, bd_rd = 0, bd_wr = 0;
	long long rin = atomic64_read(&hybs_reclaim_in);
	long long rout = atomic64_read(&hybs_reclaim_out);
	long long fin = atomic64_read(&hybs_fault_in);
	long long q_used = atomic64_read(&hybs_quota_used);

	mutex_lock(&hybs_zram_lock);
	zram = rcu_dereference_protected(g_hybs_zram, lockdep_is_held(&hybs_zram_lock));
#ifdef CONFIG_ZRAM_WRITEBACK
	if (zram) {
		bd_cnt = atomic64_read(&zram->stats.bd_count);
		bd_rd = atomic64_read(&zram->stats.bd_reads);
		bd_wr = atomic64_read(&zram->stats.bd_writes);
	}
#endif
	mutex_unlock(&hybs_zram_lock);
	return sysfs_emit(buf,
			  "%-32s %12lld\n"
			  "%-32s %12lld KB\n"
			  "%-32s %12lld KB\n"
			  "%-32s %12lld\n"
			  "%-32s %12lld\n"
			  "%-32s %12lld KB\n"
			  "%-32s %12lld\n"
			  "reclaim_in %lld\nreclaim_out %lld\nfault_in %lld\n"
			  "bd_count %llu\nbd_reads %llu\nbd_writes %llu\n"
			  "tracked_slots %lld\nquota_used %lld\n",
			  "reclaimin_cnt:", rin,
			  "reclaimin_bytes:", rin << (PAGE_SHIFT - 10),
			  "reclaimin_bytes_daily:", q_used >> 10,
			  "reclaimin_pages:", rin,
			  "batchout_cnt:", rout,
			  "batchout_bytes:", rout << (PAGE_SHIFT - 10),
			  "batchout_pages:", rout,
			  rin, rout, fin,
			  bd_cnt, bd_rd, bd_wr,
			  atomic64_read(&hybs_tracked_slots),
			  q_used);
}

ssize_t hybridswap_report_stat_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	return hybridswap_stat_snap_show(dev, attr, buf);
}

ssize_t hybridswap_report_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct hybs_err_entry snap[HYB_ERR_RING_SIZE];
	unsigned long flags;
	unsigned int cnt, start, i;
	ssize_t len = 0;

	spin_lock_irqsave(&hybs_err_lock, flags);
	cnt = hybs_err_count;
	start = (hybs_err_head + HYB_ERR_RING_SIZE - cnt) % HYB_ERR_RING_SIZE;
	for (i = 0; i < cnt; i++)
		snap[i] = hybs_err_ring[(start + i) % HYB_ERR_RING_SIZE];
	spin_unlock_irqrestore(&hybs_err_lock, flags);

	len += sysfs_emit_at(buf, len, "fail_record_num: %u\n", cnt);
	for (i = 0; i < cnt; i++) {
		len += sysfs_emit_at(buf, len,
				     "point[%u]time[%lld]taskname[%s]index[%u]ext_id[%d]\n",
				     snap[i].point,
				     ktime_us_delta(ktime_get(), snap[i].time),
				     snap[i].task_comm,
				     snap[i].index,
				     snap[i].ext_id);
	}
	return len;
}

ssize_t hybridswap_meminfo_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct zram *zram;
	unsigned long used, stored = 0, zram_total_kb = 0, zram_compr_kb = 0;
	unsigned long eswap_total_kb = 0, eswap_used_kb = 0;

	mutex_lock(&hybs_zram_lock);
	zram = rcu_dereference_protected(g_hybs_zram, lockdep_is_held(&hybs_zram_lock));
	used = hybs_zram_used_pages(zram);
	if (zram) {
		stored = (unsigned long)atomic64_read(&zram->stats.pages_stored);
		zram_total_kb = (unsigned long)(zram->disksize >> 10);
		zram_compr_kb = (unsigned long)(atomic64_read(&zram->stats.compr_data_size) >> 10);
#ifdef CONFIG_ZRAM_WRITEBACK
		if (zram->backing_dev) {
			eswap_total_kb = zram->nr_pages << (PAGE_SHIFT - 10);
			eswap_used_kb = (unsigned long)atomic64_read(&zram->stats.bd_count) <<
					(PAGE_SHIFT - 10);
		}
#endif
	}
	mutex_unlock(&hybs_zram_lock);
	return sysfs_emit(buf,
			  "%-32s %12lu KB\n"
			  "%-32s %12lu KB\n"
			  "%-32s %12lu KB\n"
			  "%-32s %12lu KB\n"
			  "%-32s %12lu KB\n"
			  "%-32s %12lu KB\n"
			  "zram_used_pages: %lu\npages_stored: %lu\ntracked_slots: %lld\n",
			  "EST:", eswap_total_kb,
			  "ESU_C:", eswap_used_kb,
			  "ESU_O:", eswap_used_kb,
			  "ZST:", zram_total_kb,
			  "ZSU_C:", zram_compr_kb,
			  "ZSU_O:", stored << (PAGE_SHIFT - 10),
			  used, stored, atomic64_read(&hybs_tracked_slots));
}

ssize_t hybridswap_vmstat_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	return sysfs_emit(buf,
			  "hybridswap_enable %d\nhybridswap_core_enable %d\n"
			  "swapd_wakes %lld\nswapd_reclaimed %lld\n"
			  "reclaim_in %lld\nreclaim_out %lld\nfault_in %lld\n",
			  atomic_read(&hybs_enable),
			  atomic_read(&hybs_core_enable),
			  atomic64_read(&hybs_nodes[0].wakes),
			  atomic64_read(&hybs_nodes[0].reclaimed),
			  atomic64_read(&hybs_reclaim_in),
			  atomic64_read(&hybs_reclaim_out),
			  atomic64_read(&hybs_fault_in));
}

/* ---------------- /proc/nandswap/ ---------------- */
static int ns_rw_show(struct seq_file *m, void *v)
{
	atomic_t *var = m->private;

	seq_printf(m, "%d\n", atomic_read(var));
	return 0;
}

static int ns_rw_open(struct inode *inode, struct file *file)
{
	return single_open(file, ns_rw_show, pde_data(inode));
}

static ssize_t ns_rw_write(struct file *file, const char __user *buf,
			   size_t count, loff_t *ppos)
{
	atomic_t *var = pde_data(file_inode(file));
	char kbuf[32];
	unsigned int val;

	if (!hybs_caller_allowed())
		return -EPERM;
	if (!count || count >= sizeof(kbuf))
		return -EINVAL;
	if (copy_from_user(kbuf, buf, count))
		return -EFAULT;
	if (memchr(kbuf, '\0', count))
		return -EINVAL;
	kbuf[count] = '\0';
	if (kstrtouint(strim(kbuf), 0, &val) ||
	    val > (var == &hybs_dev_life ? 100U : 1U))
		return -EINVAL;
	atomic_set(var, (int)val);
	if (var == &hybs_enable && val && hybs_memory_pressure_high())
		hybs_wake_swapd(0);
	return count;
}

static const struct proc_ops ns_rw_ops = {
	.proc_open	= ns_rw_open,
	.proc_read	= seq_read,
	.proc_write	= ns_rw_write,
	.proc_lseek	= seq_lseek,
	.proc_release	= single_release,
};

static int ns_stat_show(struct seq_file *m, void *v)
{
	struct zram *zram;
	unsigned long used;
	u64 bd_cnt = 0;

	mutex_lock(&hybs_zram_lock);
	zram = rcu_dereference_protected(g_hybs_zram, lockdep_is_held(&hybs_zram_lock));
	used = hybs_zram_used_pages(zram);
#ifdef CONFIG_ZRAM_WRITEBACK
	if (zram)
		bd_cnt = atomic64_read(&zram->stats.bd_count);
#endif
	mutex_unlock(&hybs_zram_lock);
	seq_printf(m,
		   "enable: %d\ncore_enable: %d\nfn_enable: %d\n"
		   "zram_used_pages: %lu\nbd_stored_pages: %llu\n"
		   "tracked_slots: %lld\nquota_day: %lld\nquota_used: %lld\n"
		   "dev_life: %d\nswapd_wakes: %lld\nswapd_reclaimed: %lld\n",
		   atomic_read(&hybs_enable),
		   atomic_read(&hybs_core_enable),
		   atomic_read(&hybs_fn_enable),
		   used,
		   bd_cnt,
		   atomic64_read(&hybs_tracked_slots),
		   atomic64_read(&hybs_quota_day),
		   atomic64_read(&hybs_quota_used),
		   atomic_read(&hybs_dev_life),
		   atomic64_read(&hybs_nodes[0].wakes),
		   atomic64_read(&hybs_nodes[0].reclaimed));
	return 0;
}

int hybridswap_pre_init(void)
{
	int ret;

	/* No SLAB_ACCOUNT: hybridswap_track runs under zram_slot_lock during swapout. */
	hybs_cache = kmem_cache_create("memcg_hybs", sizeof(struct memcg_hybs),
				       0, 0, NULL);
	if (!hybs_cache)
		return -ENOMEM;

	atomic_set(&hybs_pm_suspended, 0);
	if (!register_pm_notifier(&hybs_pm_nb))
		hybs_pm_registered = true;

	init_waitqueue_head(&hybs_nodes[0].wq);
	atomic_set(&hybs_nodes[0].wake_flag, 0);
	hybs_nodes[0].tsk = kthread_run(hybridswapd_fn, &hybs_nodes[0],
					"hybridswapd:0");
	if (IS_ERR(hybs_nodes[0].tsk)) {
		ret = PTR_ERR(hybs_nodes[0].tsk);
		hybs_nodes[0].tsk = NULL;
		goto err_cache;
	}

	ret = register_trace_android_vh_mem_cgroup_css_online(vh_memcg_online, NULL);
	if (ret)
		goto err_kth;
	ret = register_trace_android_vh_mem_cgroup_css_offline(vh_memcg_offline, NULL);
	if (ret)
		goto err_h1;
	ret = register_trace_android_vh_mem_cgroup_id_remove(vh_memcg_id_remove, NULL);
	if (ret)
		goto err_h2;
	ret = register_trace_android_vh_mem_cgroup_free(vh_memcg_free, NULL);
	if (ret)
		goto err_h3;
	ret = register_trace_android_vh_alloc_pages_slowpath_end(vh_slowpath_end, NULL);
	if (ret)
		goto err_h4;

	nandswap_dir = proc_mkdir("nandswap", NULL);
	if (nandswap_dir) {
		ns_swap_ctrl = proc_create_data("swap_ctrl", 0660, nandswap_dir,
						&ns_rw_ops, &hybs_enable);
		ns_fn_enable = proc_create_data("fn_enable", 0660, nandswap_dir,
						&ns_rw_ops, &hybs_fn_enable);
		ns_swap_stat = proc_create_single("swap_stat", 0444, nandswap_dir,
						  ns_stat_show);
		ns_life_protect = proc_create_data("life_protect", 0660, nandswap_dir,
						   &ns_rw_ops, &hybs_life_protect);
		ns_dev_life = proc_create_data("dev_life", 0444, nandswap_dir,
					       &ns_rw_ops, &hybs_dev_life);
		ns_ui_ctrl = proc_create_data("ui_ctrl", 0660, nandswap_dir,
					      &ns_rw_ops, &hybs_ui_ctrl);
		if (ns_swap_ctrl)
			proc_set_user(ns_swap_ctrl, GLOBAL_ROOT_UID, KGIDT_INIT(1000));
		if (ns_fn_enable)
			proc_set_user(ns_fn_enable, GLOBAL_ROOT_UID, KGIDT_INIT(1000));
		if (ns_life_protect)
			proc_set_user(ns_life_protect, GLOBAL_ROOT_UID, KGIDT_INIT(1000));
		if (ns_ui_ctrl)
			proc_set_user(ns_ui_ctrl, GLOBAL_ROOT_UID, KGIDT_INIT(1000));
	}

	atomic_set(&hybs_ready, 1);
	WRITE_ONCE(hybs_initialized, true);
	pr_info("HybridSwap 6.6 initialized (xarray memcg tracking, zero KABI change)\n");
	return 0;

err_h4:
	unregister_trace_android_vh_mem_cgroup_free(vh_memcg_free, NULL);
err_h3:
	unregister_trace_android_vh_mem_cgroup_id_remove(vh_memcg_id_remove, NULL);
err_h2:
	unregister_trace_android_vh_mem_cgroup_css_offline(vh_memcg_offline, NULL);
err_h1:
	unregister_trace_android_vh_mem_cgroup_css_online(vh_memcg_online, NULL);
	tracepoint_synchronize_unregister();
	if (hybs_nodes[0].tsk) {
		kthread_stop(hybs_nodes[0].tsk);
		hybs_nodes[0].tsk = NULL;
	}
	hybs_drain_xa();
	xa_destroy(&hybs_xa);
	rcu_barrier();
err_kth:
	if (hybs_nodes[0].tsk) {
		kthread_stop(hybs_nodes[0].tsk);
		hybs_nodes[0].tsk = NULL;
	}
err_cache:
	if (hybs_pm_registered) {
		unregister_pm_notifier(&hybs_pm_nb);
		hybs_pm_registered = false;
	}
	kmem_cache_destroy(hybs_cache);
	hybs_cache = NULL;
	return ret;
}

void hybridswap_exit(void)
{
	if (!READ_ONCE(hybs_initialized))
		return;
	WRITE_ONCE(hybs_initialized, false);

	if (hybs_pm_registered) {
		unregister_pm_notifier(&hybs_pm_nb);
		hybs_pm_registered = false;
	}

	proc_remove(ns_ui_ctrl);
	proc_remove(ns_dev_life);
	proc_remove(ns_life_protect);
	proc_remove(ns_swap_stat);
	proc_remove(ns_fn_enable);
	proc_remove(ns_swap_ctrl);
	proc_remove(nandswap_dir);
	nandswap_dir = NULL;

	atomic_set(&hybs_ready, 0);
	atomic_set(&hybs_enable, 0);
	atomic_set(&hybs_core_enable, 0);

	unregister_trace_android_vh_alloc_pages_slowpath_end(vh_slowpath_end, NULL);
	unregister_trace_android_vh_mem_cgroup_free(vh_memcg_free, NULL);
	unregister_trace_android_vh_mem_cgroup_id_remove(vh_memcg_id_remove, NULL);
	unregister_trace_android_vh_mem_cgroup_css_offline(vh_memcg_offline, NULL);
	unregister_trace_android_vh_mem_cgroup_css_online(vh_memcg_online, NULL);
	tracepoint_synchronize_unregister();

	if (hybs_nodes[0].tsk) {
		kthread_stop(hybs_nodes[0].tsk);
		hybs_nodes[0].tsk = NULL;
	}

	hybs_drain_xa();
	xa_destroy(&hybs_xa);

	rcu_barrier();
	kmem_cache_destroy(hybs_cache);
	hybs_cache = NULL;
}
