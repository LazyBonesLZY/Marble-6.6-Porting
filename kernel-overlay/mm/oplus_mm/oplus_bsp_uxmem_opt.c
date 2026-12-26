// SPDX-License-Identifier: GPL-2.0-only
/*
 * Marble P2 OPlus uxmem_opt (reserved page pool for UX/RT/top-app/camera tasks).
 *
 * Linux 6.6 native port (ZERO kprobes, ZERO kallsyms):
 * - Calls Marble 6.6's exported prep_new_page() and prep_compound_page() directly.
 * - Fixes donor bugs: UXMEM_POOL_MAX_ORDER=1 (not get_order(2)==0), cpufreq_cpu_put
 *   refcount leak, kthread_should_stop() in wait_event_interruptible & inner loop,
 *   __GFP_ZERO clearing for pre-allocated pool pages, and clean pool drain on rmmod.
 */
#include <linux/cpufreq.h>
#include <linux/cred.h>
#include <linux/delay.h>
#include <linux/freezer.h>
#include <linux/gfp.h>
#include <linux/highmem.h>
#include <linux/irq_work.h>
#include <linux/kthread.h>
#include <linux/marble_mm_osvelte.h>
#include <linux/marble_sa.h>
#include <linux/mm.h>
#include <linux/mmzone.h>
#include <linux/module.h>
#include <linux/page-flags.h>
#include <linux/page_ref.h>
#include <linux/proc_fs.h>
#include <linux/sched/rt.h>
#include <linux/seq_file.h>
#include <linux/shrinker.h>
#include <linux/sizes.h>
#include <linux/swap.h>
#include <linux/slab.h>
#include <linux/spinlock.h>
#include <linux/uaccess.h>
#include <linux/vmstat.h>
#include <linux/wait.h>
#include <linux/workqueue.h>
#include <trace/hooks/mm.h>
#include "../internal.h"

extern void prep_new_page(struct page *page, unsigned int order, gfp_t gfp_flags,
			  unsigned int alloc_flags);

#define UXMEM_POOL_MAX_ORDER	1U
#define KMALLOC_MAX_PAGES	8U
#define NUM_ORDERS		2
#define UX_SHRINK_BACKOFF_MS	5000U
#define UX_MT_MAX_HIGH_ORDER0	(SZ_64M >> PAGE_SHIFT)
#define UX_MT_MAX_HIGH_ORDER1	((SZ_16M >> PAGE_SHIFT) >> 1)

enum pool_migratetype {
	POOL_MT_UNMOVABLE = 0,
	POOL_MT_MOVABLE = 1,
	POOL_MT_SIZE = 2,
};

struct ux_page_pool {
	int low[POOL_MT_SIZE];
	int high[POOL_MT_SIZE];
	int count[POOL_MT_SIZE];
	struct list_head items[POOL_MT_SIZE];
	spinlock_t lock;
	unsigned int order;
	gfp_t gfp_mask;
};

static const unsigned int pool_orders[NUM_ORDERS] = { 0, 1 };
/* Conservative Marble 8/12/16 GiB reserve: 48 MiB order-0 + 8 MiB order-1 */
static unsigned int pool_nr_pages[NUM_ORDERS] = {
	(SZ_32M + SZ_16M) >> PAGE_SHIFT,
	SZ_8M >> PAGE_SHIFT,
};

static struct ux_page_pool *pools[NUM_ORDERS];
static struct task_struct *fill_tsk;
static DECLARE_WAIT_QUEUE_HEAD(fill_wq);
static atomic_t fill_flag = ATOMIC_INIT(0);
static unsigned long fill_backoff_until;
static atomic_t ux_shrinking = ATOMIC_INIT(0);
static atomic_long_t ux_alloc_hits = ATOMIC_LONG_INIT(0);
static atomic_long_t ux_alloc_fails = ATOMIC_LONG_INIT(0);
static bool ux_pool_enabled;
static bool ux_inited;
static bool ux_shrinker_registered;
static bool fillthread_enabled = true;
static struct proc_dir_entry *ux_proc_entry;
static atomic_long_t ux_shrink_freed = ATOMIC_LONG_INIT(0);

static bool enable = true;
module_param(enable, bool, 0644);

static inline int order_to_idx(unsigned int order)
{
	if (order == 0)
		return 0;
	if (order == 1)
		return 1;
	return -1;
}

static bool current_is_key_task(void)
{
	struct walt_task_struct *wts;
	struct pid *top;
	bool is_top = false;

	if (marble_sa_task_ux(current) || rt_task(current) || (current->flags & PF_WQ_WORKER))
		return true;
	if (READ_ONCE(marble_sa.scene) & MSA_CAMERA)
		return true;
	if (marble_osvelte_test_scene(MM_SCENE_CAMERA))
		return true;
	wts = marble_sa_wts(current);
	if (marble_sa_current(wts) &&
	    (READ_ONCE(wts->sa_im) &
	     (MSA_IM_SF | MSA_IM_RENDERENGINE | MSA_IM_CAMERA_HAL |
	      MSA_IM_AUDIO | MSA_IM_LAUNCHER | MSA_IM_RENDER_THREAD)))
		return true;
	rcu_read_lock();
	top = rcu_dereference(marble_sa.top);
	if (top && task_tgid(current) == top)
		is_top = true;
	rcu_read_unlock();
	return is_top;
}

static bool fill_in_backoff(void)
{
	unsigned long until = READ_ONCE(fill_backoff_until);

	return (until && time_before(jiffies, until)) ||
	       atomic_read(&ux_shrinking) > 0;
}

static bool ux_normal_zone_above_high(void)
{
	pg_data_t *pgdat;
	struct zone *zone;
	long free_pages;

	if (!node_online(0))
		return false;
	pgdat = NODE_DATA(0);
	if (!pgdat)
		return false;
	zone = &pgdat->node_zones[ZONE_NORMAL];
	if (!populated_zone(zone))
		return false;
	free_pages = (long)zone_page_state(zone, NR_FREE_PAGES) -
		     (long)READ_ONCE(zone->nr_reserved_highatomic);
	return free_pages > (long)high_wmark_pages(zone);
}

static void wakeup_fillthread(void)
{
	if (!READ_ONCE(ux_pool_enabled) || !READ_ONCE(fillthread_enabled) ||
	    fill_in_backoff())
		return;
	if (atomic_xchg(&fill_flag, 1) == 0)
		wake_up_interruptible(&fill_wq);
}

static void ux_wake_work_fn(struct work_struct *work)
{
	wakeup_fillthread();
}
static DECLARE_WORK(ux_wake_work, ux_wake_work_fn);

static void ux_wake_irq_fn(struct irq_work *work)
{
	if (READ_ONCE(ux_pool_enabled) && READ_ONCE(fillthread_enabled) &&
	    !fill_in_backoff())
		queue_work(system_power_efficient_wq, &ux_wake_work);
}
static DEFINE_IRQ_WORK(ux_wake_irq, ux_wake_irq_fn);

static void wakeup_fillthread_deferred(void)
{
	if (!READ_ONCE(ux_pool_enabled) || !READ_ONCE(fillthread_enabled))
		return;
	if (marble_osvelte_test_scene(MM_SCENE_DISPLAY_OFF) || fill_in_backoff())
		return;
	if (atomic_read(&fill_flag) == 0)
		irq_work_queue(&ux_wake_irq);
}

static void pool_add_page(struct ux_page_pool *pool, struct page *page, int mt)
{
	unsigned long flags;

	spin_lock_irqsave(&pool->lock, flags);
	list_add_tail(&page->lru, &pool->items[mt]);
	pool->count[mt]++;
	spin_unlock_irqrestore(&pool->lock, flags);
}

static struct page *pool_remove_page_ex(struct ux_page_pool *pool, int mt,
					bool allow_fallback, bool defer_wake)
{
	struct page *page;
	unsigned long flags;
	bool need_wake = false;

	spin_lock_irqsave(&pool->lock, flags);
	page = list_first_entry_or_null(&pool->items[mt], struct page, lru);
	if (!page && allow_fallback) {
		mt = (mt + 1) % POOL_MT_SIZE;
		page = list_first_entry_or_null(&pool->items[mt], struct page, lru);
	}
	if (page) {
		pool->count[mt]--;
		list_del_init(&page->lru);
	}
	if (pool->count[mt] < pool->low[mt] &&
	    (!page || (pool->count[mt] & 15) == 0))
		need_wake = true;
	spin_unlock_irqrestore(&pool->lock, flags);

	if (need_wake) {
		if (defer_wake)
			wakeup_fillthread_deferred();
		else
			wakeup_fillthread();
	}
	return page;
}

static struct page *pool_remove_page(struct ux_page_pool *pool, int mt)
{
	return pool_remove_page_ex(pool, mt, true, false);
}

static int pool_fill_one(struct ux_page_pool *pool, int mt)
{
	struct page *page;

	page = alloc_pages(pool->gfp_mask, pool->order);
	if (!page)
		return -ENOMEM;
	/* Never cache non-ZONE_NORMAL (e.g. DMA32) or CMA pages. */
	if (zone_idx(page_zone(page)) != ZONE_NORMAL ||
	    is_migrate_cma_page(page)) {
		__free_pages(page, pool->order);
		return -ENOMEM;
	}
	pool_add_page(pool, page, mt);
	return 0;
}

static bool pin_fillthread_little_cores(void)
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

static int ux_fillthread_fn(void *unused)
{
	bool pinned;
	int i, j;

	pinned = pin_fillthread_little_cores();
	set_freezable();
	while (!kthread_should_stop()) {
		wait_event_freezable(fill_wq,
				     kthread_should_stop() || atomic_read(&fill_flag) != 0);
		if (kthread_should_stop())
			break;
		if (!pinned)
			pinned = pin_fillthread_little_cores();
		atomic_set(&fill_flag, 0);
		if (!READ_ONCE(ux_pool_enabled) || !READ_ONCE(fillthread_enabled) ||
		    marble_osvelte_test_scene(MM_SCENE_DISPLAY_OFF))
			continue;

		for (i = 0; i < NUM_ORDERS && !kthread_should_stop(); i++) {
			struct ux_page_pool *pool = pools[i];

			for (j = 0; j < POOL_MT_SIZE && !kthread_should_stop(); j++) {
				while (READ_ONCE(pool->count[j]) < READ_ONCE(pool->high[j]) &&
				       READ_ONCE(fillthread_enabled) &&
				       !fill_in_backoff() &&
				       ux_normal_zone_above_high() &&
				       !marble_osvelte_test_scene(MM_SCENE_DISPLAY_OFF) &&
				       !kthread_should_stop() && !freezing(current)) {
					if (pool_fill_one(pool, j) < 0) {
						WRITE_ONCE(fill_backoff_until,
							   jiffies + msecs_to_jiffies(250));
						msleep_interruptible(20);
						try_to_freeze();
						break;
					}
					cond_resched();
				}
			}
		}
	}
	return 0;
}

static struct page *ux_alloc_from_pool(unsigned int order, int migratetype)
{
	int idx = order_to_idx(order);
	struct page *page;

	if (!READ_ONCE(ux_pool_enabled) || idx < 0 ||
	    migratetype < 0 || migratetype >= POOL_MT_SIZE)
		return NULL;
	page = pool_remove_page_ex(pools[idx], migratetype, false, true);
	if (page)
		atomic_long_inc(&ux_alloc_hits);
	else
		atomic_long_inc(&ux_alloc_fails);
	return page;
}

static void vh_alloc_pages_reclaim_bypass(void *unused, gfp_t gfp_mask, int order,
					  int alloc_flags, int migratetype,
					  struct page **p_page)
{
	struct page *page;

	if (*p_page || (gfp_mask & (__GFP_DMA | __GFP_DMA32)) ||
	    order < 0 || order > (int)UXMEM_POOL_MAX_ORDER)
		return;
	if (unlikely(in_interrupt() && order > 0 && (gfp_mask & __GFP_ZERO)))
		return;
	if (!current_is_key_task())
		return;

	page = ux_alloc_from_pool((unsigned int)order, migratetype);
	if (!page)
		return;

	{
		unsigned int nr = 1U << order;
		unsigned int i;

		if ((gfp_mask & __GFP_ZERO) && !want_init_on_alloc(0) && !want_init_on_free()) {
			for (i = 0; i < nr; i++)
				clear_highpage(page + i);
		}
		if (order && (gfp_mask & __GFP_COMP) && !PageCompound(page))
			prep_compound_page(page, order);
	}
	*p_page = page;
}

static void vh_free_unref_page_bypass(void *unused, struct page *page, int order,
				      int migratetype, bool *bypass)
{
	struct zone *zone;
	int idx;
	long free_pages;

	if (*bypass || in_interrupt() || !READ_ONCE(ux_pool_enabled) || fill_in_backoff() ||
	    migratetype < 0 || migratetype >= POOL_MT_SIZE)
		return;
	/*
	 * Never hijack pages freed by kswapd/direct reclaim/shrinkers or while
	 * the screen is off; only recycle surplus pages when ZONE_NORMAL is
	 * comfortably above WMARK_HIGH so refill never fights kswapd reclaim.
	 */
	if (current_is_kswapd() || (current->flags & PF_MEMALLOC) ||
	    current->reclaim_state || marble_osvelte_test_scene(MM_SCENE_DISPLAY_OFF))
		return;
	if (unlikely(PageHWPoison(page) || PageReserved(page) ||
		     page_count(page) != 0 || PageCompound(page)))
		return;
	idx = order_to_idx(order);
	if (idx < 0)
		return;
	zone = page_zone(page);
	if (zone_idx(zone) != ZONE_NORMAL || is_migrate_cma_page(page))
		return;
	free_pages = (long)zone_page_state(zone, NR_FREE_PAGES) -
		     (long)READ_ONCE(zone->nr_reserved_highatomic);
	if (free_pages <= (long)high_wmark_pages(zone))
		return;
	if (READ_ONCE(pools[idx]->count[migratetype]) >= READ_ONCE(pools[idx]->high[migratetype]))
		return;
	/* Normalize every pooled page to refcount == 1 with valid post_alloc state. */
	prep_new_page(page, order,
		      pools[idx]->gfp_mask & ~(__GFP_ZERO | __GFP_DIRECT_RECLAIM), 0);
	pool_add_page(pools[idx], page, migratetype);
	*bypass = true;
}

static void vh_adjust_kvmalloc_flags(void *unused, unsigned int order, gfp_t *alloc_flags)
{
	if (order > UXMEM_POOL_MAX_ORDER && marble_sa_task_ux(current))
		*alloc_flags &= ~__GFP_DIRECT_RECLAIM;
}

static void vh_kvmalloc_use_vmalloc(void *unused, size_t size,
				    gfp_t *kmalloc_flags, bool *use_vmalloc)
{
	if (size >= KMALLOC_MAX_PAGES * PAGE_SIZE &&
	    gfpflags_allow_blocking(*kmalloc_flags) && !marble_sa_task_ux(current))
		*use_vmalloc = true;
}

static void vh_should_alloc_pages_retry(void *unused, gfp_t gfp_mask, int order,
					int *alloc_flags, int migratetype,
					struct zone *preferred_zone,
					struct page **p_page, bool *should_retry)
{
	if (!should_retry)
		return;
	/*
	 * mm/page_alloc.c initializes should_alloc_retry once before retry:.
	 * Always reset it here so a failed ALLOC_NON_BLOCK retry never spins
	 * forever in __alloc_pages_slowpath().
	 */
	*should_retry = false;

	if (unlikely(marble_sa_task_ux(current)) && !in_interrupt() &&
	    order >= 0 && order <= (int)UXMEM_POOL_MAX_ORDER &&
	    preferred_zone && (!p_page || !*p_page) &&
	    preferred_zone->nr_reserved_highatomic >= (SZ_8M >> PAGE_SHIFT) &&
	    !(*alloc_flags & (ALLOC_RESERVES | ALLOC_NO_WATERMARKS | ALLOC_NON_BLOCK)) &&
	    !(gfp_mask & (__GFP_NORETRY | __GFP_MEMALLOC))) {
		*alloc_flags |= ALLOC_MIN_RESERVE | ALLOC_NON_BLOCK;
		*should_retry = true;
	}
}

static void vh_unreserve_highatomic_bypass(void *unused, bool force, struct zone *zone,
					   bool *skip_unreserve)
{
	unsigned long reserved;
	long free_pages;

	if (force || !zone || !skip_unreserve)
		return;
	reserved = READ_ONCE(zone->nr_reserved_highatomic);
	if (reserved > (SZ_8M >> PAGE_SHIFT))
		return;
	free_pages = (long)zone_page_state(zone, NR_FREE_PAGES) - (long)reserved;
	if (free_pages <= (long)min_wmark_pages(zone))
		return;
	*skip_unreserve = true;
}

static unsigned long ux_total_pool_pages(void)
{
	unsigned long total = 0;
	int i, j;

	if (!READ_ONCE(ux_pool_enabled))
		return 0;
	for (i = 0; i < NUM_ORDERS; i++) {
		if (!pools[i])
			continue;
		for (j = 0; j < POOL_MT_SIZE; j++)
			total += (unsigned long)READ_ONCE(pools[i]->count[j]) << pool_orders[i];
	}
	return total;
}

static bool ux_mem_pressure_critical(void)
{
	return si_mem_available() <= (long)(SZ_256M >> PAGE_SHIFT);
}

static unsigned long ux_shrink_count(struct shrinker *s,
				     struct shrink_control *sc)
{
	bool critical;
	unsigned long reclaimable = 0;
	int i, j;

	if (!READ_ONCE(ux_pool_enabled) || !ux_total_pool_pages())
		return 0;
	critical = ux_mem_pressure_critical();
	for (i = 0; i < NUM_ORDERS; i++) {
		if (!pools[i])
			continue;
		for (j = 0; j < POOL_MT_SIZE; j++) {
			int cnt = READ_ONCE(pools[i]->count[j]);
			int floor = critical ? 0 : READ_ONCE(pools[i]->low[j]);

			if (cnt > floor)
				reclaimable += (unsigned long)(cnt - floor) << pool_orders[i];
		}
	}
	return reclaimable;
}

static unsigned long ux_shrink_scan(struct shrinker *s,
				    struct shrink_control *sc)
{
	unsigned long to_scan = sc->nr_to_scan;
	unsigned long freed = 0;
	bool critical;
	int i, j;

	if (!READ_ONCE(ux_pool_enabled) || !to_scan)
		return 0;
	if (fill_tsk && current == fill_tsk)
		return 0;

	/* Pause background/free-bypass refill so reclaim never fights refill. */
	atomic_inc(&ux_shrinking);
	WRITE_ONCE(fill_backoff_until, jiffies + msecs_to_jiffies(UX_SHRINK_BACKOFF_MS));
	critical = ux_mem_pressure_critical();

	for (i = NUM_ORDERS - 1; i >= 0 && freed < to_scan; i--) {
		struct ux_page_pool *pool = pools[i];
		unsigned int step;

		if (!pool)
			continue;
		step = 1U << pool->order;
		for (j = 0; j < POOL_MT_SIZE && freed < to_scan; j++) {
			int floor = critical ? 0 : READ_ONCE(pool->low[j]);

			while (freed < to_scan && READ_ONCE(pool->count[j]) > floor) {
				struct page *page = NULL;
				unsigned long flags;

				spin_lock_irqsave(&pool->lock, flags);
				if (pool->count[j] > floor) {
					page = list_first_entry_or_null(&pool->items[j],
									struct page, lru);
					if (page) {
						pool->count[j]--;
						list_del_init(&page->lru);
					}
				}
				spin_unlock_irqrestore(&pool->lock, flags);

				if (!page)
					break;
				__free_pages(page, pool->order);
				freed += step;
			}
		}
	}
	atomic_dec(&ux_shrinking);
	if (freed)
		atomic_long_add(freed, &ux_shrink_freed);
	return freed;
}

static struct shrinker ux_pool_shrinker = {
	.count_objects = ux_shrink_count,
	.scan_objects = ux_shrink_scan,
	.seeks = DEFAULT_SEEKS,
};

static void vh_si_meminfo_adjust(void *unused, unsigned long *totalram, unsigned long *freeram)
{
	if (freeram && totalram)
		*freeram += ux_total_pool_pages();
}

static void vh_si_mem_available_adjust(void *unused, unsigned long *available)
{
	if (available)
		*available += ux_total_pool_pages();
}

static int ux_proc_show(struct seq_file *m, void *unused)
{
	int i, j;

	for (i = 0; i < NUM_ORDERS; i++)
		for (j = 0; j < POOL_MT_SIZE; j++)
			seq_printf(m, "order:%u migratetype:%d low:%d high:%d count:%d\n",
				   pools[i]->order, j,
				   READ_ONCE(pools[i]->low[j]),
				   READ_ONCE(pools[i]->high[j]),
				   READ_ONCE(pools[i]->count[j]));
	seq_printf(m, "hits:%ld fails:%ld shrunk:%ld fillthread:%s\n",
		   atomic_long_read(&ux_alloc_hits),
		   atomic_long_read(&ux_alloc_fails),
		   atomic_long_read(&ux_shrink_freed),
		   READ_ONCE(fillthread_enabled) ? "running" : "paused");
	return 0;
}

static int ux_proc_open(struct inode *inode, struct file *file)
{
	return single_open(file, ux_proc_show, NULL);
}

static int ux_parse_pool_write(const char *str, int *mt_out, int *h0_out, int *h1_out)
{
	int mt, h0, h1;
	char trailing;

	if (sscanf(str, "%d %d %d %c", &mt, &h0, &h1, &trailing) == 3) {
		if (mt < 0 || mt >= POOL_MT_SIZE || h0 < 0 || h1 < 0)
			return -EINVAL;
		*mt_out = mt;
		*h0_out = clamp(h0, 0, (int)UX_MT_MAX_HIGH_ORDER0);
		*h1_out = clamp(h1, 0, (int)UX_MT_MAX_HIGH_ORDER1);
		return 3;
	}
	if (sscanf(str, "%d %d %c", &h0, &h1, &trailing) == 2) {
		*mt_out = -1;
		*h0_out = clamp(h0, 0, (int)(SZ_128M >> PAGE_SHIFT));
		*h1_out = clamp(h1, 0, (int)(SZ_32M >> PAGE_SHIFT));
		return 2;
	}
	return -EINVAL;
}

static ssize_t ux_proc_write(struct file *file, const char __user *buf, size_t count, loff_t *pos)
{
	char text[64];
	char *trimmed;
	int mt, h0, h1, parsed, i;
	unsigned long flags;

	if (!uid_eq(current_uid(), GLOBAL_ROOT_UID) &&
	    !uid_eq(current_uid(), KUIDT_INIT(1000)) &&
	    !capable(CAP_SYS_ADMIN))
		return -EPERM;
	if (!count || count >= sizeof(text))
		return -EINVAL;
	if (copy_from_user(text, buf, count))
		return -EFAULT;
	if (memchr(text, '\0', count))
		return -EINVAL;
	text[count] = '\0';

	trimmed = strim(text);
	if (strstr(trimmed, "fillthread_pause")) {
		WRITE_ONCE(fillthread_enabled, false);
		return count;
	}
	if (strstr(trimmed, "fillthread_resume")) {
		WRITE_ONCE(fillthread_enabled, true);
		wakeup_fillthread();
		return count;
	}

	parsed = ux_parse_pool_write(trimmed, &mt, &h0, &h1);
	if (parsed == 3) {
		if (!pools[0] || !pools[1])
			return -EINVAL;
		spin_lock_irqsave(&pools[0]->lock, flags);
		pools[0]->high[mt] = h0;
		pools[0]->low[mt] = pools[0]->high[mt] / 2;
		spin_unlock_irqrestore(&pools[0]->lock, flags);

		spin_lock_irqsave(&pools[1]->lock, flags);
		pools[1]->high[mt] = h1;
		pools[1]->low[mt] = pools[1]->high[mt] / 2;
		spin_unlock_irqrestore(&pools[1]->lock, flags);
		return count;
	}
	if (parsed == 2) {
		if (!pools[0] || !pools[1])
			return -EINVAL;
		for (i = 0; i < POOL_MT_SIZE; i++) {
			spin_lock_irqsave(&pools[0]->lock, flags);
			pools[0]->high[i] = h0 / POOL_MT_SIZE;
			pools[0]->low[i] = pools[0]->high[i] / 2;
			spin_unlock_irqrestore(&pools[0]->lock, flags);

			spin_lock_irqsave(&pools[1]->lock, flags);
			pools[1]->high[i] = (h1 / POOL_MT_SIZE) >> 1;
			pools[1]->low[i] = pools[1]->high[i] / 2;
			spin_unlock_irqrestore(&pools[1]->lock, flags);
		}
		return count;
	}
	return -EINVAL;
}

static const struct proc_ops ux_proc_ops = {
	.proc_open = ux_proc_open,
	.proc_read = seq_read,
	.proc_write = ux_proc_write,
	.proc_lseek = seq_lseek,
	.proc_release = single_release,
};

static void ux_drain_pools(void)
{
	int i, j;

	for (i = 0; i < NUM_ORDERS; i++) {
		if (!pools[i])
			continue;
		for (j = 0; j < POOL_MT_SIZE; j++) {
			struct page *page;

			while ((page = pool_remove_page(pools[i], j)) != NULL)
				__free_pages(page, pools[i]->order);
		}
		kfree(pools[i]);
		pools[i] = NULL;
	}
}

static int __init marble_uxmem_init(void)
{
	int i, j, ret;

	if (!enable)
		return 0;

	for (i = 0; i < NUM_ORDERS; i++) {
		pools[i] = kzalloc(sizeof(*pools[i]), GFP_KERNEL);
		if (!pools[i]) {
			ret = -ENOMEM;
			goto err_pools;
		}
		spin_lock_init(&pools[i]->lock);
		pools[i]->order = pool_orders[i];
		/* Match donor SM8850: GFP_HIGHUSER (non-MOVABLE) never touches CMA. */
		pools[i]->gfp_mask = (GFP_HIGHUSER | __GFP_ZERO | __GFP_NOWARN |
				      __GFP_NORETRY) & ~__GFP_RECLAIM;
		for (j = 0; j < POOL_MT_SIZE; j++) {
			INIT_LIST_HEAD(&pools[i]->items[j]);
			pools[i]->high[j] = (pool_nr_pages[i] / POOL_MT_SIZE) >> pool_orders[i];
			pools[i]->low[j] = pools[i]->high[j] / 2;
		}
	}

	WRITE_ONCE(ux_pool_enabled, true);
	fill_tsk = kthread_run(ux_fillthread_fn, NULL, "ux_page_pool_fillthread");
	if (IS_ERR(fill_tsk)) {
		ret = PTR_ERR(fill_tsk);
		fill_tsk = NULL;
		goto err_pools;
	}

	ret = register_trace_android_vh_alloc_pages_reclaim_bypass(vh_alloc_pages_reclaim_bypass, NULL);
	if (ret)
		goto err_kth;
	ret = register_trace_android_vh_free_unref_page_bypass(vh_free_unref_page_bypass, NULL);
	if (ret)
		goto err_h1;
	ret = register_trace_android_vh_adjust_kvmalloc_flags(vh_adjust_kvmalloc_flags, NULL);
	if (ret)
		goto err_h2;
	ret = register_trace_android_vh_kvmalloc_node_use_vmalloc(vh_kvmalloc_use_vmalloc, NULL);
	if (ret)
		goto err_h3;
	ret = register_trace_android_vh_should_alloc_pages_retry(vh_should_alloc_pages_retry, NULL);
	if (ret)
		goto err_h4;
	ret = register_trace_android_vh_unreserve_highatomic_bypass(vh_unreserve_highatomic_bypass, NULL);
	if (ret)
		goto err_h5;
	ret = register_trace_android_vh_si_meminfo_adjust(vh_si_meminfo_adjust, NULL);
	if (ret)
		goto err_h6;
	ret = register_trace_android_vh_si_mem_available_adjust(vh_si_mem_available_adjust, NULL);
	if (ret)
		goto err_h7;
	ret = register_shrinker(&ux_pool_shrinker, "oplus_uxmem_pool_shrinker");
	if (ret)
		goto err_h8;
	ux_shrinker_registered = true;

	if (oplus_mem_proc_dir) {
		ux_proc_entry = proc_create("ux_page_pool", 0660, oplus_mem_proc_dir, &ux_proc_ops);
		if (ux_proc_entry)
			proc_set_user(ux_proc_entry, GLOBAL_ROOT_UID, KGIDT_INIT(1000));
	}
	ux_inited = true;
	wakeup_fillthread();
	return 0;

err_h8:
	unregister_trace_android_vh_si_mem_available_adjust(vh_si_mem_available_adjust, NULL);
err_h7:
	unregister_trace_android_vh_si_meminfo_adjust(vh_si_meminfo_adjust, NULL);
err_h6:
	unregister_trace_android_vh_unreserve_highatomic_bypass(vh_unreserve_highatomic_bypass, NULL);
err_h5:
	unregister_trace_android_vh_should_alloc_pages_retry(vh_should_alloc_pages_retry, NULL);
err_h4:
	unregister_trace_android_vh_kvmalloc_node_use_vmalloc(vh_kvmalloc_use_vmalloc, NULL);
err_h3:
	unregister_trace_android_vh_adjust_kvmalloc_flags(vh_adjust_kvmalloc_flags, NULL);
err_h2:
	unregister_trace_android_vh_free_unref_page_bypass(vh_free_unref_page_bypass, NULL);
err_h1:
	unregister_trace_android_vh_alloc_pages_reclaim_bypass(vh_alloc_pages_reclaim_bypass, NULL);
	tracepoint_synchronize_unregister();
err_kth:
	WRITE_ONCE(ux_pool_enabled, false);
	irq_work_sync(&ux_wake_irq);
	cancel_work_sync(&ux_wake_work);
	kthread_stop(fill_tsk);
	fill_tsk = NULL;
err_pools:
	WRITE_ONCE(ux_pool_enabled, false);
	ux_drain_pools();
	return ret;
}

static void __exit marble_uxmem_exit(void)
{
	if (!ux_inited)
		return;
	ux_inited = false;
	proc_remove(ux_proc_entry);
	ux_proc_entry = NULL;
	WRITE_ONCE(ux_pool_enabled, false);
	if (ux_shrinker_registered) {
		unregister_shrinker(&ux_pool_shrinker);
		ux_shrinker_registered = false;
	}
	unregister_trace_android_vh_si_mem_available_adjust(vh_si_mem_available_adjust, NULL);
	unregister_trace_android_vh_si_meminfo_adjust(vh_si_meminfo_adjust, NULL);
	unregister_trace_android_vh_unreserve_highatomic_bypass(vh_unreserve_highatomic_bypass, NULL);
	unregister_trace_android_vh_should_alloc_pages_retry(vh_should_alloc_pages_retry, NULL);
	unregister_trace_android_vh_kvmalloc_node_use_vmalloc(vh_kvmalloc_use_vmalloc, NULL);
	unregister_trace_android_vh_adjust_kvmalloc_flags(vh_adjust_kvmalloc_flags, NULL);
	unregister_trace_android_vh_free_unref_page_bypass(vh_free_unref_page_bypass, NULL);
	unregister_trace_android_vh_alloc_pages_reclaim_bypass(vh_alloc_pages_reclaim_bypass, NULL);
	tracepoint_synchronize_unregister();
	irq_work_sync(&ux_wake_irq);
	cancel_work_sync(&ux_wake_work);
	if (fill_tsk) {
		kthread_stop(fill_tsk);
		fill_tsk = NULL;
	}
	ux_drain_pools();
}

module_init(marble_uxmem_init);
module_exit(marble_uxmem_exit);
MODULE_SOFTDEP("pre: oplus_bsp_sched_assist oplus_bsp_mm_osvelte");
MODULE_LICENSE("GPL v2");
MODULE_DESCRIPTION("Marble ColorOS UX reserved page pool (native 6.6)");
