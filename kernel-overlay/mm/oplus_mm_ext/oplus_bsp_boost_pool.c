// SPDX-License-Identifier: GPL-2.0-only
/*
 * Marble ColorOS P4 mm_boost_pool:
 *   - Reserved order-9/4/0 (arm64) DMA-BUF camera & SurfaceFlinger page pool with
 *     QCOM system_heap boost bridge, recycling via qcom_system_heap /
 *     android_vh_dmabuf_page_pool_free_bypass, and heap telemetry via
 *     android_vh_dma_heap_buffer_alloc_{start,end}.
 *   - Bounded non-secure CMA block recycle cache via
 *     android_vh_cma_{alloc_bypass,release_bypass,alloc_end} (skips secure/
 *     hyp/tz/modem/adsp/pil/wlan/ipa regions).
 *   - Linux 6.6 register_shrinker/unregister_shrinker and
 *     clean kthread_stop() + pool drain on rmmod.
 */
#define pr_fmt(fmt) "oplus_boost_pool: " fmt

#include <linux/atomic.h>
#include <linux/cma.h>
#include <linux/cpufreq.h>
#include <linux/cpumask.h>
#include <linux/cred.h>
#include <linux/freezer.h>
#include <linux/gfp.h>
#include <linux/highmem.h>
#include <linux/kernel.h>
#include <linux/kthread.h>
#include <linux/list.h>
#include <linux/marble_mm_osvelte.h>
#include <linux/mm.h>
#include <linux/mmzone.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/proc_fs.h>
#include <linux/qcom_dma_heap.h>
#include <linux/sched/signal.h>
#include <linux/seq_file.h>
#include <linux/shrinker.h>
#include <linux/sizes.h>
#include <linux/slab.h>
#include <linux/spinlock.h>
#include <linux/string.h>
#include <linux/uaccess.h>
#include <linux/wait.h>
#include <linux/workqueue.h>
#include <trace/hooks/dmabuf.h>
#include <trace/hooks/mm.h>

#include "../cma.h"

#define BP_NUM_ORDERS		3
#define BP_MAX_HIGH_PAGES	(1024U * 256U)
#define BP_LOWORDER_WMASK	(64 * 4)
#define BP_M(pages)		(((long)(pages) << (PAGE_SHIFT - 10)) >> 10)
#define BP_PAGES(bytes)		((bytes) >> PAGE_SHIFT)

#if defined(CONFIG_IOMMU_IO_PGTABLE_ARMV7S) && !defined(CONFIG_64BIT) && !defined(CONFIG_ARM_LPAE)
static const unsigned int bp_orders[BP_NUM_ORDERS] = { 8, 4, 0 };
#else
static const unsigned int bp_orders[BP_NUM_ORDERS] = { 9, 4, 0 };
#endif
static const gfp_t bp_order_gfp[BP_NUM_ORDERS] = {
	(GFP_HIGHUSER | __GFP_ZERO | __GFP_NOWARN | __GFP_NORETRY | __GFP_COMP) &
		~__GFP_RECLAIM,
	(GFP_HIGHUSER | __GFP_ZERO | __GFP_NOWARN | __GFP_NORETRY | __GFP_COMP) &
		~__GFP_RECLAIM,
	GFP_HIGHUSER | __GFP_ZERO | __GFP_NOWARN | __GFP_NORETRY,
};

static bool enable = true;
module_param(enable, bool, 0644);
static unsigned int sf_mb = 16;
module_param(sf_mb, uint, 0644);
static unsigned int camera_mb;
module_param(camera_mb, uint, 0644);
static bool cma_cache_enable;
module_param(cma_cache_enable, bool, 0644);
static unsigned int cma_pool_max_mb = 16;
module_param(cma_pool_max_mb, uint, 0644);
static unsigned int cma_max_block_pages = 256;
module_param(cma_max_block_pages, uint, 0644);

struct bp_page_pool {
	unsigned int order;
	gfp_t gfp_mask;
	spinlock_t lock;
	struct list_head items;
	unsigned int count;
};

struct bp_cma_entry {
	struct list_head list;
	struct cma *cma;
	struct page *pages;
	unsigned long count;
};

struct bp_state {
	const char *name;
	struct bp_page_pool *pools[BP_NUM_ORDERS];
	int sf_pages;
	int camera_pages;
	int camera_origin_pages;
	int origin;
	int low;
	int high;
	pid_t camera_pid;
	bool force_stop;
	bool prefill;
	atomic_t wait_flag;
	atomic_t prefill_wait_flag;
	wait_queue_head_t waitq;
	wait_queue_head_t prefill_waitq;
	struct mutex prefill_mutex;
	struct task_struct *fill_tsk;
	struct task_struct *prefill_tsk;
	struct shrinker shrinker;
	bool shrinker_registered;
	struct proc_dir_entry *root_dir;
	struct proc_dir_entry *proc_info;
	struct proc_dir_entry *proc_pages;
	struct proc_dir_entry *proc_stat;
	struct proc_dir_entry *proc_cpu;
	struct proc_dir_entry *proc_pid;
	struct proc_dir_entry *proc_cma_stat;
};

static struct bp_state *g_bp;
static atomic_t bp_active = ATOMIC_INIT(0);
static atomic_t cma_releasing_bypass = ATOMIC_INIT(0);
static atomic64_t bp_pool_pages = ATOMIC64_INIT(0);
static atomic64_t dmabuf_recycle_hits = ATOMIC64_INIT(0);
static atomic64_t dmabuf_recycle_skip = ATOMIC64_INIT(0);
static atomic64_t dmabuf_alloc_cnt = ATOMIC64_INIT(0);
static atomic64_t dmabuf_alloc_bytes = ATOMIC64_INIT(0);
static atomic64_t dmabuf_alloc_inflight = ATOMIC64_INIT(0);
static atomic64_t qcom_boost_alloc_hits = ATOMIC64_INIT(0);
static atomic64_t qcom_boost_alloc_misses = ATOMIC64_INIT(0);
static bool qcom_boost_ops_registered;
static bool bp_scene_cb_registered;
static atomic64_t bp_prefill_triggers = ATOMIC64_INIT(0);
static atomic64_t bp_emergency_shrinks = ATOMIC64_INIT(0);

static DEFINE_SPINLOCK(cma_cache_lock);
static LIST_HEAD(cma_cache_list);
static LIST_HEAD(cma_drain_list);
static unsigned long cma_cached_pages;
static atomic64_t cma_cache_hits = ATOMIC64_INIT(0);
static atomic64_t cma_cache_misses = ATOMIC64_INIT(0);
static atomic64_t cma_cache_stores = ATOMIC64_INIT(0);
static atomic64_t cma_cache_rejected = ATOMIC64_INIT(0);
static atomic64_t cma_alloc_ok = ATOMIC64_INIT(0);
static atomic64_t cma_alloc_fail = ATOMIC64_INIT(0);

static bool bp_caller_allowed(void)
{
	return capable(CAP_SYS_ADMIN) ||
	       uid_eq(current_uid(), GLOBAL_ROOT_UID) ||
	       uid_eq(current_uid(), KUIDT_INIT(1000));
}

static bool bp_cma_name_allowed(const char *name)
{
	static const char *const deny[] = {
		"secure", "hyp", "tz", "qsee", "adsp", "cdsp",
		"modem", "mpss", "slpi", "pil", "cnss", "wlan",
		"ipa", "trust",
	};
	size_t i;

	if (!name || !name[0])
		return false;
	for (i = 0; i < ARRAY_SIZE(deny); i++) {
		if (strnstr(name, deny[i], CMA_MAX_NAME))
			return false;
	}
	return true;
}

static long bp_total_pages(struct bp_state *bp)
{
	if (!bp)
		return 0;
	return atomic64_read(&bp_pool_pages);
}

static bool bp_mem_emergency(void)
{
	/* Drop pool floor when MemAvailable falls below 128 MiB so shrinker prevents OOM. */
	return si_mem_available() <= (long)BP_PAGES(SZ_128M);
}

static int bp_effective_wm(struct bp_state *bp)
{
	int cam = READ_ONCE(bp->camera_pages);

	if (marble_osvelte_test_scene(MM_SCENE_CAMERA) ||
	    marble_osvelte_test_scene(MM_SCENE_CAMERA_PREOPEN))
		cam = max(cam, READ_ONCE(bp->camera_origin_pages));
	else if (marble_osvelte_test_scene(MM_SCENE_DISPLAY_OFF))
		return 0;
	return READ_ONCE(bp->sf_pages) + cam;
}

static void bp_pool_add_page(struct bp_page_pool *pool, struct page *page)
{
	unsigned long flags;

	spin_lock_irqsave(&pool->lock, flags);
	list_add_tail(&page->lru, &pool->items);
	pool->count++;
	atomic64_add(1UL << pool->order, &bp_pool_pages);
	spin_unlock_irqrestore(&pool->lock, flags);
}

static struct page *bp_pool_pop_page(struct bp_page_pool *pool)
{
	struct page *page;
	unsigned long flags;

	spin_lock_irqsave(&pool->lock, flags);
	page = list_first_entry_or_null(&pool->items, struct page, lru);
	if (page) {
		list_del_init(&page->lru);
		pool->count--;
		atomic64_sub(1UL << pool->order, &bp_pool_pages);
	}
	spin_unlock_irqrestore(&pool->lock, flags);
	return page;
}

static inline bool bp_page_poolable(struct page *page)
{
	return page && !PageHighMem(page) &&
	       !unlikely(PageHWPoison(page) || PageReserved(page)) &&
	       zone_idx(page_zone(page)) == ZONE_NORMAL &&
	       !is_migrate_cma_page(page);
}

static int bp_refill_one(struct bp_page_pool *pool)
{
	struct page *page;

	page = alloc_pages(pool->gfp_mask, pool->order);
	if (!page)
		return -ENOMEM;
	if (!bp_page_poolable(page)) {
		__free_pages(page, pool->order);
		return -ENOMEM;
	}
	bp_pool_add_page(pool, page);
	return 0;
}

static unsigned long bp_shrink_one_pool(struct bp_page_pool *pool,
					unsigned long nr_to_scan)
{
	unsigned long freed = 0;

	while (freed < nr_to_scan) {
		struct page *page = bp_pool_pop_page(pool);

		if (!page)
			break;
		__free_pages(page, pool->order);
		freed += 1UL << pool->order;
	}
	return freed;
}

static void bp_drain_all_pools(struct bp_state *bp)
{
	int i;

	for (i = 0; i < BP_NUM_ORDERS; i++) {
		if (!bp->pools[i])
			continue;
		bp_shrink_one_pool(bp->pools[i], ULONG_MAX);
		kfree(bp->pools[i]);
		bp->pools[i] = NULL;
	}
}

static unsigned long bp_shrink_cma_cache(unsigned long nr_to_scan)
{
	LIST_HEAD(free_list);
	struct bp_cma_entry *entry, *tmp;
	unsigned long flags, freed = 0;

	spin_lock_irqsave(&cma_cache_lock, flags);
	list_for_each_entry_safe(entry, tmp, &cma_cache_list, list) {
		if (freed >= nr_to_scan)
			break;
		list_move_tail(&entry->list, &free_list);
		if (cma_cached_pages >= entry->count)
			cma_cached_pages -= entry->count;
		else
			cma_cached_pages = 0;
		freed += entry->count;
	}
	spin_unlock_irqrestore(&cma_cache_lock, flags);

	if (list_empty(&free_list))
		return 0;

	atomic_inc(&cma_releasing_bypass);
	list_for_each_entry_safe(entry, tmp, &free_list, list) {
		list_del(&entry->list);
		cma_release(entry->cma, entry->pages, entry->count);
		kfree(entry);
	}
	atomic_dec(&cma_releasing_bypass);
	return freed;
}

static void bp_wakeup_fill(struct bp_state *bp)
{
	if (!atomic_read(&bp_active) || READ_ONCE(bp->force_stop) ||
	    READ_ONCE(bp->prefill) || bp_mem_emergency())
		return;
	if (marble_osvelte_test_scene(MM_SCENE_DISPLAY_OFF) &&
	    !marble_osvelte_test_scene(MM_SCENE_CAMERA) &&
	    !marble_osvelte_test_scene(MM_SCENE_CAMERA_PREOPEN))
		return;
	atomic_set(&bp->wait_flag, 1);
	wake_up_interruptible(&bp->waitq);
}

static void bp_wakeup_prefill(struct bp_state *bp)
{
	int target;

	if (!bp || !atomic_read(&bp_active) || READ_ONCE(bp->force_stop) ||
	    bp_mem_emergency())
		return;
	target = bp_effective_wm(bp);
	if (bp_total_pages(bp) >= target)
		return;
	WRITE_ONCE(bp->high, max(READ_ONCE(bp->high), target));
	WRITE_ONCE(bp->prefill, true);
	atomic64_inc(&bp_prefill_triggers);
	atomic_set(&bp->prefill_wait_flag, 1);
	wake_up_interruptible(&bp->prefill_waitq);
}

static void bp_on_scene_change(enum oplus_mm_scene_bit scene, bool on)
{
	struct bp_state *bp = READ_ONCE(g_bp);

	if (!bp || !atomic_read(&bp_active))
		return;
	if (on) {
		if (scene == MM_SCENE_CAMERA_PREOPEN)
			bp_wakeup_prefill(bp);
		else if (scene == MM_SCENE_CAMERA)
			bp_wakeup_fill(bp);
	} else if ((scene == MM_SCENE_CAMERA ||
		    scene == MM_SCENE_CAMERA_PREOPEN) &&
		   !marble_osvelte_test_scene(MM_SCENE_CAMERA) &&
		   !marble_osvelte_test_scene(MM_SCENE_CAMERA_PREOPEN)) {
		/* Release camera prefill ceiling once camera/preopen exits. */
		WRITE_ONCE(bp->high, max(READ_ONCE(bp->low), bp_effective_wm(bp)));
	}
}

static bool bp_pin_little_cores(void)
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

static int bp_fill_fn(void *data)
{
	struct bp_state *bp = data;
	bool pinned;
	int i;

	pinned = bp_pin_little_cores();
	set_freezable();

	while (!kthread_should_stop()) {
		wait_event_freezable(bp->waitq,
				     kthread_should_stop() ||
				     atomic_read(&bp->wait_flag) != 0);
		if (kthread_should_stop())
			break;
		if (!pinned)
			pinned = bp_pin_little_cores();
		atomic_set(&bp->wait_flag, 0);

		/* Refill orders 4 and 0 proactively; accept top order (9/8) via recycle. */
		for (i = 1; i < BP_NUM_ORDERS && !kthread_should_stop(); i++) {
			int target = bp_effective_wm(bp);

			while (!READ_ONCE(bp->force_stop) &&
			       !kthread_should_stop() &&
			       !freezing(current) &&
			       !bp_mem_emergency() &&
			       bp_total_pages(bp) < target) {
				if (bp_refill_one(bp->pools[i]) < 0)
					break;
				cond_resched();
			}
		}
	}
	return 0;
}

static int bp_prefill_fn(void *data)
{
	struct bp_state *bp = data;
	bool pinned;
	int i;

	pinned = bp_pin_little_cores();
	set_freezable();

	while (!kthread_should_stop()) {
		u64 deadline;

		wait_event_freezable(bp->prefill_waitq,
				     kthread_should_stop() ||
				     atomic_read(&bp->prefill_wait_flag) != 0);
		if (kthread_should_stop())
			break;
		if (!pinned)
			pinned = bp_pin_little_cores();
		atomic_set(&bp->prefill_wait_flag, 0);

		mutex_lock(&bp->prefill_mutex);
		deadline = get_jiffies_64() + 2 * HZ;
		for (i = 1; i < BP_NUM_ORDERS && !kthread_should_stop(); i++) {
			while (!READ_ONCE(bp->force_stop) &&
			       !kthread_should_stop() &&
			       !freezing(current) &&
			       !bp_mem_emergency() &&
			       bp_total_pages(bp) < READ_ONCE(bp->high)) {
				if (time_after64(get_jiffies_64(), deadline))
					break;
				if (bp_refill_one(bp->pools[i]) < 0)
					break;
				cond_resched();
			}
		}
		if (marble_osvelte_test_scene(MM_SCENE_CAMERA) ||
		    marble_osvelte_test_scene(MM_SCENE_CAMERA_PREOPEN))
			WRITE_ONCE(bp->high, max_t(int, (int)bp_total_pages(bp),
						   READ_ONCE(bp->low)));
		else
			WRITE_ONCE(bp->high, max(READ_ONCE(bp->low),
						 bp_effective_wm(bp)));
		WRITE_ONCE(bp->prefill, false);
		mutex_unlock(&bp->prefill_mutex);
	}
	return 0;
}

static unsigned long bp_shrink_count(struct shrinker *s,
				     struct shrink_control *sc)
{
	struct bp_state *bp = g_bp;
	unsigned long total = 0;
	int wm;
	long cur, reserve, surplus;

	if (!bp || !atomic_read(&bp_active))
		return 0;
	cur = (long)bp_total_pages(bp);
	if (cur > 0) {
		if (bp_mem_emergency()) {
			reserve = 0;
		} else {
			wm = bp_effective_wm(bp);
			reserve = wm > 0 ? (wm + BP_LOWORDER_WMASK) : 0;
		}
		surplus = cur - reserve;
		total = (surplus > 0 ? (unsigned long)surplus : 0);
	}
	if ((sc->gfp_mask & __GFP_FS) && gfpflags_allow_blocking(sc->gfp_mask))
		total += READ_ONCE(cma_cached_pages);
	return total;
}

static unsigned long bp_shrink_scan(struct shrinker *s,
				    struct shrink_control *sc)
{
	struct bp_state *bp = g_bp;
	unsigned long to_scan = sc->nr_to_scan;
	unsigned long freed = 0;
	int wm;
	long reserve, surplus;
	int i;

	if (!bp || !atomic_read(&bp_active) || !to_scan)
		return 0;
	if ((bp->fill_tsk && current == bp->fill_tsk) ||
	    (bp->prefill_tsk && current == bp->prefill_tsk))
		return 0;

	/* Free CMA recycle cache only when caller permits blocking FS/mutex locks. */
	if ((sc->gfp_mask & __GFP_FS) && gfpflags_allow_blocking(sc->gfp_mask)) {
		freed += bp_shrink_cma_cache(to_scan);
		if (freed >= to_scan)
			return freed;
	}

	if (bp_mem_emergency()) {
		reserve = 0;
		atomic64_inc(&bp_emergency_shrinks);
	} else {
		wm = bp_effective_wm(bp);
		reserve = wm > 0 ? (wm + BP_LOWORDER_WMASK) : 0;
	}
	surplus = bp_total_pages(bp) - reserve;
	if (surplus <= 0)
		return freed;

	to_scan = min_t(unsigned long, to_scan - freed, (unsigned long)surplus);
	/* Shrink order-0/4 surplus before shattering recycled order-9 (2 MiB) blocks. */
	for (i = BP_NUM_ORDERS - 1; i >= 0 && to_scan > 0; i--) {
		unsigned long got = bp_shrink_one_pool(bp->pools[i], to_scan);

		freed += got;
		to_scan -= min(to_scan, got);
	}
	return freed;
}

/* ---------------- QCOM system_heap boost bridge ---------------- */
static struct page *bp_qcom_alloc_page(unsigned int order)
{
	struct bp_state *bp = g_bp;
	struct page *page = NULL;
	int i;

	if (!bp || !atomic_read(&bp_active))
		return NULL;
	for (i = 0; i < BP_NUM_ORDERS; i++) {
		if (bp_orders[i] == order) {
			page = bp_pool_pop_page(bp->pools[i]);
			break;
		}
	}
	if (page) {
		atomic64_inc(&qcom_boost_alloc_hits);
		if (bp_total_pages(bp) < bp_effective_wm(bp))
			bp_wakeup_fill(bp);
	} else {
		atomic64_inc(&qcom_boost_alloc_misses);
	}
	return page;
}

static bool bp_qcom_free_page(struct page *page, unsigned int order)
{
	struct bp_state *bp = g_bp;
	int i, wm, target;

	if (!bp || !atomic_read(&bp_active) || !page)
		return false;
	if (!bp_page_poolable(page) || page_count(page) != 1) {
		atomic64_inc(&dmabuf_recycle_skip);
		return false;
	}
	wm = bp_effective_wm(bp);
	target = wm > 0 ? max(wm, READ_ONCE(bp->high)) : 0;
	if (bp_total_pages(bp) + (1L << order) > target) {
		atomic64_inc(&dmabuf_recycle_skip);
		return false;
	}
	for (i = 0; i < BP_NUM_ORDERS; i++) {
		if (bp_orders[i] == order) {
			bp_pool_add_page(bp->pools[i], page);
			atomic64_inc(&dmabuf_recycle_hits);
			return true;
		}
	}
	atomic64_inc(&dmabuf_recycle_skip);
	return false;
}

static const struct qcom_sys_heap_boost_ops bp_qcom_ops = {
	.pop_page = bp_qcom_alloc_page,
	.push_page = bp_qcom_free_page,
};

/* ---------------- Vendor hooks ---------------- */
static void vh_dmabuf_page_pool_free_bypass(void *unused, struct page *page,
					    bool *bypass)
{
	struct bp_state *bp = g_bp;
	unsigned int order;
	int i, target;

	if (*bypass || !bp || !atomic_read(&bp_active) || !page)
		return;
	if (!bp_page_poolable(page) || page_count(page) != 1) {
		atomic64_inc(&dmabuf_recycle_skip);
		return;
	}

	order = compound_order(page);
	i = bp_effective_wm(bp);
	target = i > 0 ? max(i, READ_ONCE(bp->high)) : 0;
	if (bp_total_pages(bp) + (1L << order) > target) {
		atomic64_inc(&dmabuf_recycle_skip);
		return;
	}

	for (i = 0; i < BP_NUM_ORDERS; i++) {
		if (bp_orders[i] == order) {
			bp_pool_add_page(bp->pools[i], page);
			*bypass = true;
			atomic64_inc(&dmabuf_recycle_hits);
			return;
		}
	}
	atomic64_inc(&dmabuf_recycle_skip);
}

static void vh_dma_heap_buffer_alloc_start(void *unused, const char *name,
					   size_t len, u32 fd_flags,
					   u64 heap_flags)
{
	atomic64_inc(&dmabuf_alloc_cnt);
	atomic64_inc(&dmabuf_alloc_inflight);
	atomic64_add(len, &dmabuf_alloc_bytes);
}

static void vh_dma_heap_buffer_alloc_end(void *unused, const char *name,
					 size_t len)
{
	atomic64_dec(&dmabuf_alloc_inflight);
}

static void bp_cma_drain_work_fn(struct work_struct *work)
{
	LIST_HEAD(free_list);
	struct bp_cma_entry *entry, *tmp;
	unsigned long flags;

	spin_lock_irqsave(&cma_cache_lock, flags);
	list_splice_init(&cma_drain_list, &free_list);
	spin_unlock_irqrestore(&cma_cache_lock, flags);

	if (list_empty(&free_list))
		return;

	atomic_inc(&cma_releasing_bypass);
	list_for_each_entry_safe(entry, tmp, &free_list, list) {
		list_del(&entry->list);
		cma_release(entry->cma, entry->pages, entry->count);
		kfree(entry);
	}
	atomic_dec(&cma_releasing_bypass);
}
static DECLARE_WORK(cma_drain_work, bp_cma_drain_work_fn);

static void bp_drain_cma_for_deferred(struct cma *target)
{
	struct bp_cma_entry *entry, *tmp;
	unsigned long flags;
	bool queued = false;

	spin_lock_irqsave(&cma_cache_lock, flags);
	list_for_each_entry_safe(entry, tmp, &cma_cache_list, list) {
		if (entry->cma != target)
			continue;
		list_move_tail(&entry->list, &cma_drain_list);
		if (cma_cached_pages >= entry->count)
			cma_cached_pages -= entry->count;
		else
			cma_cached_pages = 0;
		queued = true;
	}
	spin_unlock_irqrestore(&cma_cache_lock, flags);

	if (queued)
		queue_work(system_wq, &cma_drain_work);
}

static void vh_cma_alloc_bypass(void *unused, struct cma *cma,
				unsigned long count, unsigned int align,
				gfp_t gfp_mask, struct page **page,
				bool *bypass)
{
	struct bp_cma_entry *entry, *tmp;
	unsigned long flags;
	unsigned long align_pages;

	if (*bypass || !atomic_read(&bp_active) || !READ_ONCE(cma_cache_enable))
		return;
	if (!cma || !count || count > READ_ONCE(cma_max_block_pages) ||
	    ((gfp_mask & __GFP_ZERO) && count > 16) ||
	    !bp_cma_name_allowed(cma->name) || align >= BITS_PER_LONG)
		return;

	align_pages = 1UL << align;
	spin_lock_irqsave(&cma_cache_lock, flags);
	list_for_each_entry_safe(entry, tmp, &cma_cache_list, list) {
		if (entry->cma == cma && entry->count == count &&
		    IS_ALIGNED(page_to_pfn(entry->pages), align_pages)) {
			list_del(&entry->list);
			if (cma_cached_pages >= entry->count)
				cma_cached_pages -= entry->count;
			else
				cma_cached_pages = 0;
			spin_unlock_irqrestore(&cma_cache_lock, flags);

			if (gfp_mask & __GFP_ZERO) {
				unsigned long i;

				for (i = 0; i < count; i++)
					clear_highpage(nth_page(entry->pages, i));
			}
			*page = entry->pages;
			*bypass = true;
			kfree(entry);
			atomic64_inc(&cma_cache_hits);
			return;
		}
	}
	spin_unlock_irqrestore(&cma_cache_lock, flags);
	/*
	 * DECLARE_HOOK runs with preemption disabled; never call cma_release()
	 * (which takes cma_mutex) inline here. Defer the drain to system_wq.
	 */
	if (READ_ONCE(cma_cached_pages))
		bp_drain_cma_for_deferred(cma);
	atomic64_inc(&cma_cache_misses);
}

static void vh_cma_release_bypass(void *unused, struct cma *cma,
				  const struct page *pages, unsigned long count,
				  bool *bypass)
{
	struct bp_cma_entry *entry;
	unsigned long flags, max_pages;

	if (*bypass || !atomic_read(&bp_active) || !READ_ONCE(cma_cache_enable))
		return;
	if (atomic_read(&cma_releasing_bypass) > 0)
		return;
	if (!cma || !pages || !count || count > READ_ONCE(cma_max_block_pages))
		return;
	if (!bp_cma_name_allowed(cma->name)) {
		atomic64_inc(&cma_cache_rejected);
		return;
	}

	max_pages = BP_PAGES((unsigned long)READ_ONCE(cma_pool_max_mb) << 20);
	if (READ_ONCE(cma_cached_pages) + count > max_pages)
		return;

	entry = kmalloc(sizeof(*entry), GFP_ATOMIC | __GFP_NOWARN);
	if (!entry)
		return;
	entry->cma = cma;
	entry->pages = (struct page *)pages;
	entry->count = count;

	spin_lock_irqsave(&cma_cache_lock, flags);
	if (cma_cached_pages + count > max_pages) {
		spin_unlock_irqrestore(&cma_cache_lock, flags);
		kfree(entry);
		return;
	}
	list_add_tail(&entry->list, &cma_cache_list);
	cma_cached_pages += count;
	spin_unlock_irqrestore(&cma_cache_lock, flags);

	*bypass = true;
	atomic64_inc(&cma_cache_stores);
}

static void vh_cma_alloc_end(void *unused, struct cma *cma, unsigned long pfn,
			     const struct page *pages, unsigned long count,
			     unsigned int align, int ret)
{
	if (ret == 0 && pages)
		atomic64_inc(&cma_alloc_ok);
	else
		atomic64_inc(&cma_alloc_fail);
}

static void vh_si_mem_available_adjust(void *unused, unsigned long *available)
{
	struct bp_state *bp = g_bp;
	long delta;

	if (!available || !bp || !atomic_read(&bp_active))
		return;
	delta = bp_total_pages(bp) - bp_effective_wm(bp);
	if (delta > 0)
		*available += (unsigned long)delta;
}

/* ---------------- procfs (/proc/boost_pool/) ---------------- */
static int bp_read_int_buf(const char __user *buf, size_t count, int *out)
{
	char kbuf[32];

	if (!bp_caller_allowed())
		return -EPERM;
	if (!count || count >= sizeof(kbuf))
		return -EINVAL;
	if (copy_from_user(kbuf, buf, count))
		return -EFAULT;
	if (memchr(kbuf, '\0', count))
		return -EINVAL;
	kbuf[count] = '\0';
	return kstrtoint(strim(kbuf), 0, out);
}

static int bp_info_show(struct seq_file *m, void *unused)
{
	struct bp_state *bp = m->private;
	int i;

	seq_printf(m, "Name:%s: %ldMib, prefill: %d origin: %ldMib low: %ldMib high: %ldMib\n",
		   bp->name, BP_M(bp_total_pages(bp)),
		   READ_ONCE(bp->prefill) ? 1 : 0,
		   BP_M(READ_ONCE(bp->origin)),
		   BP_M(READ_ONCE(bp->low)),
		   BP_M(READ_ONCE(bp->high)));
	for (i = 0; i < BP_NUM_ORDERS; i++) {
		struct bp_page_pool *p = bp->pools[i];
		unsigned int cnt = READ_ONCE(p->count);

		seq_printf(m, "%u order %u lowmem pages in boost pool = %lu total\n",
			   cnt, p->order, (PAGE_SIZE << p->order) * cnt);
	}
	return 0;
}

static int bp_info_open(struct inode *inode, struct file *file)
{
	return single_open(file, bp_info_show, pde_data(inode));
}

static ssize_t bp_info_write(struct file *file, const char __user *buf,
			     size_t count, loff_t *ppos)
{
	struct bp_state *bp = pde_data(file_inode(file));
	int nr_pages, ret;

	ret = bp_read_int_buf(buf, count, &nr_pages);
	if (ret)
		return ret;

	if (nr_pages == 0) {
		WRITE_ONCE(bp->force_stop, false);
		WRITE_ONCE(bp->low, READ_ONCE(bp->origin));
		WRITE_ONCE(bp->high, READ_ONCE(bp->origin));
		return count;
	}
	if (nr_pages == -1) {
		WRITE_ONCE(bp->force_stop, true);
		return count;
	}
	if (nr_pages < 0 || nr_pages > (int)BP_MAX_HIGH_PAGES ||
	    nr_pages <= READ_ONCE(bp->low))
		return -EINVAL;
	if ((unsigned long)nr_pages > si_mem_available() / 2)
		return -ENOMEM;

	if (!mutex_trylock(&bp->prefill_mutex))
		return -EBUSY;
	WRITE_ONCE(bp->prefill, true);
	WRITE_ONCE(bp->force_stop, false);
	WRITE_ONCE(bp->high, nr_pages);
	atomic_set(&bp->prefill_wait_flag, 1);
	wake_up_interruptible(&bp->prefill_waitq);
	mutex_unlock(&bp->prefill_mutex);
	return count;
}

static const struct proc_ops bp_info_ops = {
	.proc_open = bp_info_open,
	.proc_read = seq_read,
	.proc_write = bp_info_write,
	.proc_lseek = seq_lseek,
	.proc_release = single_release,
};

static int bp_pages_show(struct seq_file *m, void *unused)
{
	struct bp_state *bp = m->private;
	int eff = bp_effective_wm(bp);
	int sf = READ_ONCE(bp->sf_pages);

	seq_printf(m, "camera %ldMib.\n", BP_M(READ_ONCE(bp->camera_pages)));
	seq_printf(m, "camera_origin %ldMib.\n",
		   BP_M(READ_ONCE(bp->camera_origin_pages)));
	seq_printf(m, "dyn_camera %ldMib.\n",
		   BP_M(eff > sf ? eff - sf : 0));
	seq_printf(m, "avail_delta %ldMib.\n", BP_M(bp_total_pages(bp) - eff));
	return 0;
}

static int bp_pages_open(struct inode *inode, struct file *file)
{
	return single_open(file, bp_pages_show, pde_data(inode));
}

static ssize_t bp_pages_write(struct file *file, const char __user *buf,
			      size_t count, loff_t *ppos)
{
	struct bp_state *bp = pde_data(file_inode(file));
	int nr_pages, total, ret;

	ret = bp_read_int_buf(buf, count, &nr_pages);
	if (ret)
		return ret;
	if (nr_pages < 0 || nr_pages > (int)BP_MAX_HIGH_PAGES)
		return -EINVAL;

	WRITE_ONCE(bp->camera_origin_pages, nr_pages);
	WRITE_ONCE(bp->camera_pages, nr_pages);
	total = nr_pages + READ_ONCE(bp->sf_pages);
	WRITE_ONCE(bp->origin, total);
	WRITE_ONCE(bp->low, total);
	WRITE_ONCE(bp->high, total);
	bp_wakeup_fill(bp);
	return count;
}

static const struct proc_ops bp_pages_ops = {
	.proc_open = bp_pages_open,
	.proc_read = seq_read,
	.proc_write = bp_pages_write,
	.proc_lseek = seq_lseek,
	.proc_release = single_release,
};

static int bp_stat_show(struct seq_file *m, void *unused)
{
	struct bp_state *bp = m->private;

	seq_printf(m, "%ld,%d,%ld\n",
		   BP_M(bp_total_pages(bp)),
		   READ_ONCE(bp->prefill) ? 1 : 0,
		   BP_M(si_mem_available()));
	return 0;
}

static int bp_stat_open(struct inode *inode, struct file *file)
{
	return single_open(file, bp_stat_show, pde_data(inode));
}

static const struct proc_ops bp_stat_ops = {
	.proc_open = bp_stat_open,
	.proc_read = seq_read,
	.proc_lseek = seq_lseek,
	.proc_release = single_release,
};

static int bp_cpu_show(struct seq_file *m, void *unused)
{
	struct bp_state *bp = m->private;

	if (bp->prefill_tsk)
		seq_printf(m, "%*pbl\n", cpumask_pr_args(bp->prefill_tsk->cpus_ptr));
	else
		seq_puts(m, "0\n");
	return 0;
}

static int bp_cpu_open(struct inode *inode, struct file *file)
{
	return single_open(file, bp_cpu_show, pde_data(inode));
}

static ssize_t bp_cpu_write(struct file *file, const char __user *buf,
			    size_t count, loff_t *ppos)
{
	struct bp_state *bp = pde_data(file_inode(file));
	struct cpumask mask;
	int end_cpu, i, ret;

	ret = bp_read_int_buf(buf, count, &end_cpu);
	if (ret)
		return ret;
	if (end_cpu < 0 || end_cpu >= nr_cpu_ids)
		return -EINVAL;

	cpumask_clear(&mask);
	for (i = 0; i <= end_cpu; i++) {
		if (cpu_possible(i))
			cpumask_set_cpu(i, &mask);
	}
	if (cpumask_empty(&mask))
		return -EINVAL;
	if (bp->prefill_tsk)
		set_cpus_allowed_ptr(bp->prefill_tsk, &mask);
	return count;
}

static const struct proc_ops bp_cpu_ops = {
	.proc_open = bp_cpu_open,
	.proc_read = seq_read,
	.proc_write = bp_cpu_write,
	.proc_lseek = seq_lseek,
	.proc_release = single_release,
};

static int bp_pid_show(struct seq_file *m, void *unused)
{
	struct bp_state *bp = m->private;

	seq_printf(m, "%d\n", READ_ONCE(bp->camera_pid));
	return 0;
}

static int bp_pid_open(struct inode *inode, struct file *file)
{
	return single_open(file, bp_pid_show, pde_data(inode));
}

static ssize_t bp_pid_write(struct file *file, const char __user *buf,
			    size_t count, loff_t *ppos)
{
	struct bp_state *bp = pde_data(file_inode(file));
	struct task_struct *task;
	int pid, ret;

	ret = bp_read_int_buf(buf, count, &pid);
	if (ret)
		return ret;
	if (pid == 0) {
		WRITE_ONCE(bp->camera_pid, 0);
		return count;
	}
	if (pid < 0)
		return -EINVAL;

	rcu_read_lock();
	task = find_task_by_vpid(pid);
	if (task)
		WRITE_ONCE(bp->camera_pid, task->tgid);
	rcu_read_unlock();
	if (!task)
		return -ESRCH;
	return count;
}

static const struct proc_ops bp_pid_ops = {
	.proc_open = bp_pid_open,
	.proc_read = seq_read,
	.proc_write = bp_pid_write,
	.proc_lseek = seq_lseek,
	.proc_release = single_release,
};

static int bp_cma_stat_show(struct seq_file *m, void *unused)
{
	seq_printf(m,
		   "pool_pages: %ld\n"
		   "dmabuf_recycle_hits: %lld\n"
		   "dmabuf_recycle_skip: %lld\n"
		   "dmabuf_alloc_cnt: %lld\n"
		   "dmabuf_alloc_inflight: %lld\n"
		   "dmabuf_alloc_bytes: %lld\n"
		   "qcom_boost_alloc_hits: %lld\n"
		   "qcom_boost_alloc_misses: %lld\n"
		   "cma_cache_enable: %d\n"
		   "cma_cached_pages: %lu\n"
		   "cma_cache_hits: %lld\n"
		   "cma_cache_misses: %lld\n"
		   "cma_cache_stores: %lld\n"
		   "cma_cache_rejected: %lld\n"
		   "cma_alloc_ok: %lld\n"
		   "cma_alloc_fail: %lld\n"
		   "scene_camera: %d\n"
		   "scene_display_off: %d\n",
		   bp_total_pages(g_bp),
		   atomic64_read(&dmabuf_recycle_hits),
		   atomic64_read(&dmabuf_recycle_skip),
		   atomic64_read(&dmabuf_alloc_cnt),
		   atomic64_read(&dmabuf_alloc_inflight),
		   atomic64_read(&dmabuf_alloc_bytes),
		   atomic64_read(&qcom_boost_alloc_hits),
		   atomic64_read(&qcom_boost_alloc_misses),
		   READ_ONCE(cma_cache_enable) ? 1 : 0,
		   READ_ONCE(cma_cached_pages),
		   atomic64_read(&cma_cache_hits),
		   atomic64_read(&cma_cache_misses),
		   atomic64_read(&cma_cache_stores),
		   atomic64_read(&cma_cache_rejected),
		   atomic64_read(&cma_alloc_ok),
		   atomic64_read(&cma_alloc_fail),
		   marble_osvelte_test_scene(MM_SCENE_CAMERA) ? 1 : 0,
		   marble_osvelte_test_scene(MM_SCENE_DISPLAY_OFF) ? 1 : 0);
	return 0;
}

static void bp_set_sys_owner(struct proc_dir_entry *e)
{
	if (e)
		proc_set_user(e, GLOBAL_ROOT_UID, KGIDT_INIT(1000));
}

static int __init oplus_boost_pool_init(void)
{
	struct bp_state *bp;
	int i, ret;

	if (!enable)
		return 0;

	bp = kzalloc(sizeof(*bp), GFP_KERNEL);
	if (!bp)
		return -ENOMEM;

	bp->name = "camera";
	mutex_init(&bp->prefill_mutex);
	init_waitqueue_head(&bp->waitq);
	init_waitqueue_head(&bp->prefill_waitq);
	atomic_set(&bp->wait_flag, 0);
	atomic_set(&bp->prefill_wait_flag, 0);

	bp->sf_pages = (int)BP_PAGES((unsigned long)min(sf_mb, 128U) << 20);
	bp->camera_pages = (int)BP_PAGES((unsigned long)min(camera_mb, 256U) << 20);
	bp->camera_origin_pages = (int)BP_PAGES(SZ_64M);
	if (totalram_pages() <= BP_PAGES(SZ_4G)) {
		bp->sf_pages = min_t(int, bp->sf_pages, (int)BP_PAGES(SZ_16M));
		bp->camera_origin_pages = (int)BP_PAGES(SZ_32M);
	}
	bp->origin = bp->sf_pages + bp->camera_pages;
	bp->low = bp->origin;
	bp->high = bp->origin;

	for (i = 0; i < BP_NUM_ORDERS; i++) {
		struct bp_page_pool *p = kzalloc(sizeof(*p), GFP_KERNEL);

		if (!p) {
			ret = -ENOMEM;
			goto err_pools;
		}
		p->order = bp_orders[i];
		p->gfp_mask = bp_order_gfp[i];
		spin_lock_init(&p->lock);
		INIT_LIST_HEAD(&p->items);
		bp->pools[i] = p;
	}

	bp->shrinker.count_objects = bp_shrink_count;
	bp->shrinker.scan_objects = bp_shrink_scan;
	bp->shrinker.seeks = DEFAULT_SEEKS;
	ret = register_shrinker(&bp->shrinker, "oplus_boost_pool_shrinker");
	if (ret)
		goto err_pools;
	bp->shrinker_registered = true;

	g_bp = bp;
	atomic_set(&bp_active, 1);

	bp->fill_tsk = kthread_run(bp_fill_fn, bp, "bp_camera");
	if (IS_ERR(bp->fill_tsk)) {
		ret = PTR_ERR(bp->fill_tsk);
		bp->fill_tsk = NULL;
		goto err_shrinker;
	}

	bp->prefill_tsk = kthread_run(bp_prefill_fn, bp, "bp_prefill_camera");
	if (IS_ERR(bp->prefill_tsk)) {
		ret = PTR_ERR(bp->prefill_tsk);
		bp->prefill_tsk = NULL;
		goto err_fill_kth;
	}

	ret = register_trace_android_vh_dmabuf_page_pool_free_bypass(
		vh_dmabuf_page_pool_free_bypass, NULL);
	if (ret)
		goto err_prefill_kth;
	ret = register_trace_android_vh_dma_heap_buffer_alloc_start(
		vh_dma_heap_buffer_alloc_start, NULL);
	if (ret)
		goto err_h1;
	ret = register_trace_android_vh_dma_heap_buffer_alloc_end(
		vh_dma_heap_buffer_alloc_end, NULL);
	if (ret)
		goto err_h2;
	ret = register_trace_android_vh_cma_alloc_bypass(
		vh_cma_alloc_bypass, NULL);
	if (ret)
		goto err_h3;
	ret = register_trace_android_vh_cma_release_bypass(
		vh_cma_release_bypass, NULL);
	if (ret)
		goto err_h4;
	ret = register_trace_android_vh_cma_alloc_end(
		vh_cma_alloc_end, NULL);
	if (ret)
		goto err_h5;
	ret = register_trace_android_vh_si_mem_available_adjust(
		vh_si_mem_available_adjust, NULL);
	if (ret)
		goto err_h6;

	bp->root_dir = proc_mkdir("boost_pool", NULL);
	if (!bp->root_dir) {
		ret = -ENOMEM;
		goto err_h7;
	}
	bp->proc_info = proc_create_data("camera", 0660, bp->root_dir,
					 &bp_info_ops, bp);
	bp->proc_pages = proc_create_data("camera_pages", 0660, bp->root_dir,
					  &bp_pages_ops, bp);
	bp->proc_stat = proc_create_data("camera_stat", 0444, bp->root_dir,
					 &bp_stat_ops, bp);
	bp->proc_cpu = proc_create_data("camera_cpu", 0660, bp->root_dir,
					&bp_cpu_ops, bp);
	bp->proc_pid = proc_create_data("camera_pid", 0660, bp->root_dir,
					&bp_pid_ops, bp);
	bp->proc_cma_stat = proc_create_single("cma_stat", 0444, bp->root_dir,
					       bp_cma_stat_show);
	if (!bp->proc_info || !bp->proc_pages || !bp->proc_stat ||
	    !bp->proc_cpu || !bp->proc_pid || !bp->proc_cma_stat) {
		ret = -ENOMEM;
		goto err_proc;
	}
	bp_set_sys_owner(bp->proc_info);
	bp_set_sys_owner(bp->proc_pages);
	bp_set_sys_owner(bp->proc_cpu);
	bp_set_sys_owner(bp->proc_pid);

	if (!qcom_sys_heap_register_boost_ops(&bp_qcom_ops))
		qcom_boost_ops_registered = true;
	if (!marble_osvelte_register_scene_cb(bp_on_scene_change))
		bp_scene_cb_registered = true;

	if (marble_osvelte_test_scene(MM_SCENE_CAMERA_PREOPEN))
		bp_wakeup_prefill(bp);
	else
		bp_wakeup_fill(bp);
	pr_info("initialized (sf=%uMiB cam=%uMiB cma_cache=%uMiB qcom_bridge=%d)\n",
		sf_mb, camera_mb, cma_pool_max_mb, qcom_boost_ops_registered ? 1 : 0);
	return 0;

err_proc:
	proc_remove(bp->root_dir);
	bp->root_dir = NULL;
err_h7:
	unregister_trace_android_vh_si_mem_available_adjust(
		vh_si_mem_available_adjust, NULL);
err_h6:
	unregister_trace_android_vh_cma_alloc_end(vh_cma_alloc_end, NULL);
err_h5:
	unregister_trace_android_vh_cma_release_bypass(
		vh_cma_release_bypass, NULL);
err_h4:
	unregister_trace_android_vh_cma_alloc_bypass(vh_cma_alloc_bypass, NULL);
err_h3:
	unregister_trace_android_vh_dma_heap_buffer_alloc_end(
		vh_dma_heap_buffer_alloc_end, NULL);
err_h2:
	unregister_trace_android_vh_dma_heap_buffer_alloc_start(
		vh_dma_heap_buffer_alloc_start, NULL);
err_h1:
	unregister_trace_android_vh_dmabuf_page_pool_free_bypass(
		vh_dmabuf_page_pool_free_bypass, NULL);
	tracepoint_synchronize_unregister();
err_prefill_kth:
	kthread_stop(bp->prefill_tsk);
	bp->prefill_tsk = NULL;
err_fill_kth:
	kthread_stop(bp->fill_tsk);
	bp->fill_tsk = NULL;
err_shrinker:
	atomic_set(&bp_active, 0);
	if (bp->shrinker_registered) {
		unregister_shrinker(&bp->shrinker);
		bp->shrinker_registered = false;
	}
	g_bp = NULL;
err_pools:
	flush_work(&cma_drain_work);
	bp_shrink_cma_cache(ULONG_MAX);
	bp_drain_all_pools(bp);
	kfree(bp);
	return ret;
}

static void __exit oplus_boost_pool_exit(void)
{
	struct bp_state *bp = g_bp;

	if (!bp)
		return;

	proc_remove(bp->root_dir);
	bp->root_dir = NULL;

	atomic_set(&bp_active, 0);
	if (bp_scene_cb_registered) {
		marble_osvelte_unregister_scene_cb(bp_on_scene_change);
		bp_scene_cb_registered = false;
	}
	if (qcom_boost_ops_registered) {
		qcom_sys_heap_unregister_boost_ops(&bp_qcom_ops);
		qcom_boost_ops_registered = false;
	}
	unregister_trace_android_vh_si_mem_available_adjust(
		vh_si_mem_available_adjust, NULL);
	unregister_trace_android_vh_cma_alloc_end(vh_cma_alloc_end, NULL);
	unregister_trace_android_vh_cma_release_bypass(
		vh_cma_release_bypass, NULL);
	unregister_trace_android_vh_cma_alloc_bypass(vh_cma_alloc_bypass, NULL);
	unregister_trace_android_vh_dma_heap_buffer_alloc_end(
		vh_dma_heap_buffer_alloc_end, NULL);
	unregister_trace_android_vh_dma_heap_buffer_alloc_start(
		vh_dma_heap_buffer_alloc_start, NULL);
	unregister_trace_android_vh_dmabuf_page_pool_free_bypass(
		vh_dmabuf_page_pool_free_bypass, NULL);
	tracepoint_synchronize_unregister();

	if (bp->prefill_tsk) {
		kthread_stop(bp->prefill_tsk);
		bp->prefill_tsk = NULL;
	}
	if (bp->fill_tsk) {
		kthread_stop(bp->fill_tsk);
		bp->fill_tsk = NULL;
	}

	if (bp->shrinker_registered) {
		unregister_shrinker(&bp->shrinker);
		bp->shrinker_registered = false;
	}

	flush_work(&cma_drain_work);
	bp_shrink_cma_cache(ULONG_MAX);
	bp_drain_all_pools(bp);
	g_bp = NULL;
	kfree(bp);
	pr_info("exited cleanly\n");
}

module_init(oplus_boost_pool_init);
module_exit(oplus_boost_pool_exit);
MODULE_SOFTDEP("pre: oplus_bsp_mm_osvelte qcom_dma_heaps");
MODULE_LICENSE("GPL v2");
MODULE_DESCRIPTION("Marble ColorOS DMA-BUF/CMA camera and display boost page pool");
