// SPDX-License-Identifier: GPL-2.0-only
/*
 * Marble ColorOS P4 async_reclaim_opt:
 *   - kshrink_lruvecd: async reclaim of folios whose rmap trylock contended
 *     using Linux 6.6 native android_vh_*_folio_trylock hooks and reserved
 *     page flags PG_oem_reserved_2 / PG_oem_reserved_3 (PG_oem_reserved_5 is
 *     used by mm/readahead.c, PG_oem_reserved_1 by oplus_bsp_memload_opt).
 *   - kshrink_slabd: async non-root/root slab shrinking via
 *     android_vh_shrink_slab_bypass (safe NULL/root memcg refcount handling).
 *   - pcppages_opt: selective order-0 PCP drain bypass via
 *     android_vh_drain_all_pages_bypass (never starves CMA/compaction/high-order).
 */
#define pr_fmt(fmt) "oplus_async_reclaim: " fmt

#include <linux/atomic.h>
#include <linux/cpufreq.h>
#include <linux/cpumask.h>
#include <linux/freezer.h>
#include <linux/notifier.h>
#include <linux/suspend.h>
#include <linux/gfp.h>
#include <linux/kernel.h>
#include <linux/kthread.h>
#include <linux/list.h>
#include <linux/marble_mm_osvelte.h>
#include <linux/memcontrol.h>
#include <linux/mm.h>
#include <linux/mm_inline.h>
#include <linux/mmzone.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/page-flags.h>
#include <linux/proc_fs.h>
#include <linux/rwsem.h>
#include <linux/seq_file.h>
#include <linux/sizes.h>
#include <linux/spinlock.h>
#include <linux/swap.h>
#include <linux/wait.h>
#include <linux/writeback.h>
#include <trace/hooks/mm.h>
#include <trace/hooks/vmscan.h>

#include "../internal.h"

extern unsigned long shrink_slab(gfp_t gfp_mask, int nid,
				 struct mem_cgroup *memcg, int priority);

#define SHRINK_LRUVECD_HIGH_PAGES	(SZ_16M >> PAGE_SHIFT)
#define SLAB_FILE_CACHE_LOW_PAGES	(SZ_256M >> PAGE_SHIFT)

/* Safe Android 6.6 GKI OEM-reserved folio flag bits (zero out-of-range shifts). */
static inline unsigned long *ar_folio_flags(struct folio *folio)
{
	return folio_flags(folio, 0);
}

static inline void ar_set_nolockdelay(struct folio *folio)
{
	set_bit(PG_oem_reserved_2, ar_folio_flags(folio));
}

static inline void ar_clear_nolockdelay(struct folio *folio)
{
	clear_bit(PG_oem_reserved_2, ar_folio_flags(folio));
}

static inline bool ar_test_clear_nolockdelay(struct folio *folio)
{
	return test_and_clear_bit(PG_oem_reserved_2, ar_folio_flags(folio));
}

static inline void ar_set_skipped_lock(struct folio *folio)
{
	set_bit(PG_oem_reserved_3, ar_folio_flags(folio));
}

static inline void ar_clear_skipped_lock(struct folio *folio)
{
	clear_bit(PG_oem_reserved_3, ar_folio_flags(folio));
}

static inline bool ar_test_skipped_lock(struct folio *folio)
{
	return test_bit(PG_oem_reserved_3, ar_folio_flags(folio));
}

static inline bool ar_test_clear_skipped_lock(struct folio *folio)
{
	return test_and_clear_bit(PG_oem_reserved_3, ar_folio_flags(folio));
}

static bool enable_lruvecd = true;
module_param(enable_lruvecd, bool, 0644);
static bool enable_slabd = true;
module_param(enable_slabd, bool, 0644);
static bool enable_pcp_opt = true;
module_param(enable_pcp_opt, bool, 0644);

/* ---------------- kshrink_lruvecd ---------------- */
static atomic_t lruvecd_ready = ATOMIC_INIT(0);
static atomic_t lruvecd_runnable = ATOMIC_INIT(0);
static struct task_struct *lruvecd_tsk;
static pid_t lruvecd_pid;
static DECLARE_WAIT_QUEUE_HEAD(lruvecd_wait);
static DEFINE_SPINLOCK(lru_inactive_lock);
static LIST_HEAD(lru_inactive_list);
static unsigned long lruvecd_queued_pages;
static unsigned long lruvecd_max_pages;
static unsigned long lruvecd_handled_pages;
static unsigned long lruvecd_reclaimed_pages;
static atomic64_t lruvecd_trylock_skips = ATOMIC64_INIT(0);

/* ---------------- kshrink_slabd ---------------- */
static atomic_t slabd_ready = ATOMIC_INIT(0);
static struct task_struct *slabd_tsk;
static pid_t slabd_pid;
static DECLARE_WAIT_QUEUE_HEAD(slabd_wait);
static DEFINE_MUTEX(slabd_mutex);
static struct {
	struct mem_cgroup *memcg;
	bool has_css_ref;
	gfp_t gfp_mask;
	int nid;
	int priority;
	int runnable;
} slabd_req;
static atomic64_t slabd_deferred = ATOMIC64_INIT(0);
static atomic64_t slabd_reclaimed = ATOMIC64_INIT(0);
static atomic64_t slabd_runs = ATOMIC64_INIT(0);

/* ---------------- pcppages_opt ---------------- */
static atomic64_t pcp_drain_bypassed = ATOMIC64_INIT(0);
static atomic64_t pcp_drain_allowed = ATOMIC64_INIT(0);

static struct proc_dir_entry *status_entry;
static struct proc_dir_entry *ext_status_entry;

static bool pin_kthread_little_cores(void)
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

static bool is_lruvecd_task(const struct task_struct *tsk)
{
	pid_t pid = READ_ONCE(lruvecd_pid);

	return pid > 0 && tsk->pid == pid;
}

static void vh_folio_trylock_set(void *unused, struct folio *folio)
{
	if (!atomic_read(&lruvecd_ready) || !READ_ONCE(enable_lruvecd))
		return;

	ar_clear_skipped_lock(folio);
	if (unlikely(is_lruvecd_task(current))) {
		ar_clear_nolockdelay(folio);
		return;
	}
	ar_set_nolockdelay(folio);
}

static void vh_folio_trylock_clear(void *unused, struct folio *folio)
{
	ar_clear_nolockdelay(folio);
	ar_clear_skipped_lock(folio);
}

static void vh_get_folio_trylock_result(void *unused, struct folio *folio,
					bool *trylock_failed)
{
	ar_clear_nolockdelay(folio);
	if (!atomic_read(&lruvecd_ready) || !READ_ONCE(enable_lruvecd) ||
	    unlikely(is_lruvecd_task(current)))
		return;

	if (ar_test_skipped_lock(folio))
		*trylock_failed = true;
}

static void vh_do_folio_trylock(void *unused, struct folio *folio,
				struct rw_semaphore *sem,
				bool *got_lock, bool *skip)
{
	*skip = false;
	if (!sem || !atomic_read(&lruvecd_ready) || !READ_ONCE(enable_lruvecd))
		return;

	if (ar_test_clear_nolockdelay(folio)) {
		*skip = true;
		if (down_read_trylock(sem)) {
			*got_lock = true;
		} else {
			ar_set_skipped_lock(folio);
			*got_lock = false;
			atomic64_inc(&lruvecd_trylock_skips);
		}
	}
}

static void vh_adjust_nr_reclaimed(void *unused, struct folio *folio,
				   unsigned int *nr_reclaimed)
{
	/*
	 * Ensure PG_oem_reserved_2 (nolockdelay) never leaks onto un-reclaimed
	 * folios leaving shrink_folio_list() under MGLRU, madvise(MADV_PAGEOUT),
	 * or CMA reclaim, where shrink_inactive_list() is bypassed.
	 */
	ar_clear_nolockdelay(folio);
}

static atomic_t ar_pm_suspending = ATOMIC_INIT(0);

static inline bool ar_suspend_or_freezing(void)
{
	return unlikely(atomic_read(&ar_pm_suspending) != 0 || freezing(current));
}

static void vh_evict_folios_bypass(void *unused, struct folio *folio,
				   bool *bypass)
{
	unsigned long flags;
	bool should_wake = false;

	ar_clear_nolockdelay(folio);
	if (!unlikely(ar_test_clear_skipped_lock(folio)))
		return;
	if (!atomic_read(&lruvecd_ready) || !READ_ONCE(enable_lruvecd) ||
	    ar_suspend_or_freezing() ||
	    READ_ONCE(lruvecd_queued_pages) >= SHRINK_LRUVECD_HIGH_PAGES)
		return;

	spin_lock_irqsave(&lru_inactive_lock, flags);
	if (lruvecd_queued_pages < SHRINK_LRUVECD_HIGH_PAGES) {
		unsigned long nr = folio_nr_pages(folio);

		folio_clear_active(folio);
		list_move_tail(&folio->lru, &lru_inactive_list);
		lruvecd_queued_pages += nr;
		if (lruvecd_queued_pages > lruvecd_max_pages)
			lruvecd_max_pages = lruvecd_queued_pages;
		should_wake = true;
		*bypass = true;
	}
	spin_unlock_irqrestore(&lru_inactive_lock, flags);

	if (should_wake && atomic_xchg(&lruvecd_runnable, 1) == 0)
		wake_up_interruptible(&lruvecd_wait);
}

static void vh_handle_trylock_failed_folio(void *unused, struct list_head *folio_list)
{
	struct folio *folio, *next;
	LIST_HEAD(tmp_list);
	unsigned long flags;
	bool should_wake = false;
	unsigned long queued;

	if (!atomic_read(&lruvecd_ready) || list_empty(folio_list))
		return;

	queued = READ_ONCE(lruvecd_queued_pages);
	list_for_each_entry_safe(folio, next, folio_list, lru) {
		ar_clear_nolockdelay(folio);
		if (unlikely(ar_test_clear_skipped_lock(folio))) {
			if (READ_ONCE(enable_lruvecd) &&
			    !ar_suspend_or_freezing() &&
			    queued < SHRINK_LRUVECD_HIGH_PAGES) {
				folio_clear_active(folio);
				list_move(&folio->lru, &tmp_list);
				queued += folio_nr_pages(folio);
			}
		}
	}

	if (list_empty(&tmp_list))
		return;

	spin_lock_irqsave(&lru_inactive_lock, flags);
	list_for_each_entry_safe(folio, next, &tmp_list, lru) {
		if (lruvecd_queued_pages < SHRINK_LRUVECD_HIGH_PAGES) {
			unsigned long nr = folio_nr_pages(folio);

			list_move_tail(&folio->lru, &lru_inactive_list);
			lruvecd_queued_pages += nr;
			if (lruvecd_queued_pages > lruvecd_max_pages)
				lruvecd_max_pages = lruvecd_queued_pages;
			should_wake = true;
		} else {
			/* Overflow: hand back to caller's folio_list for normal putback. */
			list_move(&folio->lru, folio_list);
		}
	}
	spin_unlock_irqrestore(&lru_inactive_lock, flags);

	if (should_wake && atomic_xchg(&lruvecd_runnable, 1) == 0)
		wake_up_interruptible(&lruvecd_wait);
}

/*
 * Return isolated folios to the LRU without triggering swapout or writeback I/O.
 * Matches mm/vmscan.c:reclaim_folio_list() -> folio_putback_lru(folio) using
 * exported folio_add_lru() + folio_put() (NR_ISOLATED_* was already settled by
 * shrink_inactive_list() / evict_folios() before queuing onto lru_inactive_list).
 */
static void putback_lruvecd_folios(struct list_head *list)
{
	struct folio *folio;

	while (!list_empty(list)) {
		folio = lru_to_folio(list);
		list_del(&folio->lru);
		ar_clear_nolockdelay(folio);
		ar_clear_skipped_lock(folio);
		if (unlikely(folio_test_lru(folio))) {
			folio_put(folio);
			continue;
		}
		if (unlikely(folio_test_unevictable(folio)))
			folio_clear_active(folio);
		folio_add_lru(folio);
		folio_put(folio);
	}
}

static void putback_lruvecd_queue(void)
{
	LIST_HEAD(local);
	unsigned long flags;

	spin_lock_irqsave(&lru_inactive_lock, flags);
	list_splice_init(&lru_inactive_list, &local);
	lruvecd_queued_pages = 0;
	atomic_set(&lruvecd_runnable, 0);
	spin_unlock_irqrestore(&lru_inactive_lock, flags);

	putback_lruvecd_folios(&local);
}

static void drain_lruvecd_queue(void)
{
	LIST_HEAD(local);
	struct folio *folio, *next;
	unsigned long flags;
	unsigned long reclaimed;

	for (;;) {
		unsigned long batch_pages = 0;

		if (unlikely(ar_suspend_or_freezing())) {
			putback_lruvecd_queue();
			break;
		}

		spin_lock_irqsave(&lru_inactive_lock, flags);
		if (list_empty(&lru_inactive_list)) {
			atomic_set(&lruvecd_runnable, 0);
			spin_unlock_irqrestore(&lru_inactive_lock, flags);
			break;
		}
		list_for_each_entry_safe(folio, next, &lru_inactive_list, lru) {
			unsigned long nr = folio_nr_pages(folio);

			list_move_tail(&folio->lru, &local);
			if (lruvecd_queued_pages >= nr)
				lruvecd_queued_pages -= nr;
			else
				lruvecd_queued_pages = 0;
			batch_pages += nr;
		}
		lruvecd_handled_pages += batch_pages;
		spin_unlock_irqrestore(&lru_inactive_lock, flags);

		if (unlikely(ar_suspend_or_freezing())) {
			putback_lruvecd_folios(&local);
			putback_lruvecd_queue();
			break;
		}

		/*
		 * reclaim_pages() handles both reclaimed folios and calling
		 * folio_putback_lru() on every folio left un-reclaimed.
		 */
		reclaimed = reclaim_pages(&local, false);

		spin_lock_irqsave(&lru_inactive_lock, flags);
		lruvecd_reclaimed_pages += reclaimed;
		spin_unlock_irqrestore(&lru_inactive_lock, flags);
	}
}

static int kshrink_lruvecd_fn(void *unused)
{
	bool pinned;

	pinned = pin_kthread_little_cores();
	/* Never set PF_KSWAPD on non-kswapd kthreads under MGLRU. */
	current->flags |= PF_MEMALLOC;
	set_freezable();

	while (!kthread_should_stop()) {
		if (unlikely(ar_suspend_or_freezing()))
			putback_lruvecd_queue();
		wait_event_freezable(lruvecd_wait,
				     kthread_should_stop() ||
				     atomic_read(&lruvecd_runnable) != 0);
		if (kthread_should_stop())
			break;
		if (!pinned)
			pinned = pin_kthread_little_cores();
		if (unlikely(ar_suspend_or_freezing()))
			putback_lruvecd_queue();
		else
			drain_lruvecd_queue();
	}

	/* Return any remaining isolated folios cleanly without blocking stop on I/O. */
	putback_lruvecd_queue();
	current->flags &= ~PF_MEMALLOC;
	return 0;
}

static bool is_slabd_task(const struct task_struct *tsk)
{
	pid_t pid = READ_ONCE(slabd_pid);

	return pid > 0 && tsk->pid == pid;
}

static bool file_cache_is_low(void)
{
	long nr_file = global_node_page_state(NR_ACTIVE_FILE) +
		       global_node_page_state(NR_INACTIVE_FILE);

	return nr_file < SLAB_FILE_CACHE_LOW_PAGES;
}

static void vh_shrink_slab_bypass(void *unused, gfp_t gfp_mask, int nid,
				  struct mem_cgroup *memcg, int priority,
				  bool *bypass)
{
	bool is_root;
	bool has_ref = false;

	if (*bypass || !atomic_read(&slabd_ready) || !READ_ONCE(enable_slabd))
		return;
	if (is_slabd_task(current) || file_cache_is_low())
		return;
	/* Never defer urgent/OOM-adjacent passes, NOFS callers, suspend, or NULL memcg. */
	if (!memcg || priority <= 2 || !(gfp_mask & __GFP_FS) ||
	    !gfpflags_allow_blocking(gfp_mask) || ar_suspend_or_freezing())
		return;
	/* If slabd is busy or contended, fall back to synchronous slab reclaim. */
	if (!mutex_trylock(&slabd_mutex))
		return;
	if (slabd_req.runnable) {
		mutex_unlock(&slabd_mutex);
		return;
	}

	is_root = mem_cgroup_is_root(memcg);
	if (!is_root) {
		if (!css_tryget(&memcg->css)) {
			mutex_unlock(&slabd_mutex);
			return;
		}
		has_ref = true;
	}

	slabd_req.memcg = memcg;
	slabd_req.has_css_ref = has_ref;
	slabd_req.gfp_mask = gfp_mask;
	slabd_req.nid = nid;
	slabd_req.priority = priority;
	slabd_req.runnable = 1;
	mutex_unlock(&slabd_mutex);

	atomic64_inc(&slabd_deferred);
	wake_up_interruptible(&slabd_wait);
	*bypass = true;
}

static bool ar_pm_nb_registered;

static int ar_pm_notify(struct notifier_block *nb, unsigned long mode, void *unused)
{
	switch (mode) {
	case PM_HIBERNATION_PREPARE:
	case PM_SUSPEND_PREPARE:
	case PM_RESTORE_PREPARE:
		atomic_set(&ar_pm_suspending, 1);
		putback_lruvecd_queue();
		break;
	case PM_POST_HIBERNATION:
	case PM_POST_SUSPEND:
	case PM_POST_RESTORE:
		atomic_set(&ar_pm_suspending, 0);
		break;
	default:
		break;
	}
	return NOTIFY_DONE;
}

static struct notifier_block ar_pm_nb = {
	.notifier_call = ar_pm_notify,
};

static void release_slabd_req(struct mem_cgroup *memcg, bool has_css_ref)
{
	if (memcg && has_css_ref)
		css_put(&memcg->css);
}

static int kshrink_slabd_fn(void *unused)
{
	struct reclaim_state rs = { .reclaimed = 0 };
	bool pinned;

	pinned = pin_kthread_little_cores();
	/* Never set PF_KSWAPD on non-kswapd kthreads under MGLRU. */
	current->flags |= PF_MEMALLOC;
	set_freezable();

	while (!kthread_should_stop()) {
		struct mem_cgroup *memcg = NULL;
		bool has_ref = false;
		gfp_t gfp_mask = 0;
		int nid = 0, priority = DEF_PRIORITY;
		unsigned long freed;

		wait_event_freezable(slabd_wait,
				     kthread_should_stop() ||
				     READ_ONCE(slabd_req.runnable) != 0);
		if (kthread_should_stop())
			break;
		if (!pinned)
			pinned = pin_kthread_little_cores();

		mutex_lock(&slabd_mutex);
		if (!slabd_req.runnable) {
			mutex_unlock(&slabd_mutex);
			continue;
		}
		memcg = slabd_req.memcg;
		has_ref = slabd_req.has_css_ref;
		gfp_mask = slabd_req.gfp_mask;
		nid = slabd_req.nid;
		priority = slabd_req.priority;
		slabd_req.memcg = NULL;
		slabd_req.has_css_ref = false;
		slabd_req.runnable = 0;
		mutex_unlock(&slabd_mutex);

		rs.reclaimed = 0;
		current->reclaim_state = &rs;
		freed = shrink_slab(gfp_mask, nid, memcg, priority);
		current->reclaim_state = NULL;
		release_slabd_req(memcg, has_ref);

		atomic64_inc(&slabd_runs);
		atomic64_add(freed + rs.reclaimed, &slabd_reclaimed);
	}

	mutex_lock(&slabd_mutex);
	release_slabd_req(slabd_req.memcg, slabd_req.has_css_ref);
	slabd_req.memcg = NULL;
	slabd_req.has_css_ref = false;
	slabd_req.runnable = 0;
	mutex_unlock(&slabd_mutex);

	current->reclaim_state = NULL;
	current->flags &= ~PF_MEMALLOC;
	return 0;
}

static void vh_drain_all_pages_bypass(void *unused, gfp_t gfp_mask,
				      unsigned int order,
				      unsigned long alloc_flags,
				      int migratetype,
				      unsigned long did_some_progress,
				      bool *bypass)
{
	static unsigned long last_pcp_drain_jiffies;
	unsigned long now = jiffies;
	unsigned long prev;

	if (*bypass || !READ_ONCE(enable_pcp_opt))
		return;
	/*
	 * Rate-limit cross-CPU PCP drain bypass on order-0 paths that are
	 * making reclaim progress; never bypass when reclaim made zero progress
	 * or when the cooldown has expired, preventing premature OOMs.
	 */
	prev = READ_ONCE(last_pcp_drain_jiffies);
	if (order == 0 && did_some_progress > 0 &&
	    migratetype != MIGRATE_CMA &&
	    !(alloc_flags & ALLOC_RESERVES) && !(gfp_mask & __GFP_NOFAIL) &&
	    prev && time_before(now, prev + HZ / 10)) {
		*bypass = true;
		atomic64_inc(&pcp_drain_bypassed);
	} else {
		WRITE_ONCE(last_pcp_drain_jiffies, now ? now : 1UL);
		atomic64_inc(&pcp_drain_allowed);
	}
}

static int async_status_show(struct seq_file *m, void *unused)
{
	unsigned long flags, queued, handled, max_q, reclaimed;

	spin_lock_irqsave(&lru_inactive_lock, flags);
	queued = lruvecd_queued_pages;
	handled = lruvecd_handled_pages;
	max_q = lruvecd_max_pages;
	reclaimed = lruvecd_reclaimed_pages;
	spin_unlock_irqrestore(&lru_inactive_lock, flags);

	seq_printf(m,
		   "kshrink_lruvecd_setup:     %s\n"
		   "shrink_lruvec_pages:     %lu\n"
		   "shrink_lruvec_handle_pages:     %lu\n"
		   "shrink_lruvec_pages_max:     %lu\n"
		   "shrink_lruvec_reclaimed_pages:     %lu\n"
		   "shrink_lruvec_trylock_skips:     %lld\n"
		   "kshrink_slabd_setup:     %s\n"
		   "kshrink_slabd_deferred:     %lld\n"
		   "kshrink_slabd_runs:     %lld\n"
		   "kshrink_slabd_reclaimed:     %lld\n"
		   "pcppages_opt_enable:     %d\n"
		   "pcp_drain_bypassed:     %lld\n"
		   "pcp_drain_allowed:     %lld\n",
		   (atomic_read(&lruvecd_ready) && READ_ONCE(enable_lruvecd)) ? "enable" : "disable",
		   queued, handled, max_q, reclaimed,
		   atomic64_read(&lruvecd_trylock_skips),
		   (atomic_read(&slabd_ready) && READ_ONCE(enable_slabd)) ? "enable" : "disable",
		   atomic64_read(&slabd_deferred),
		   atomic64_read(&slabd_runs),
		   atomic64_read(&slabd_reclaimed),
		   READ_ONCE(enable_pcp_opt) ? 1 : 0,
		   atomic64_read(&pcp_drain_bypassed),
		   atomic64_read(&pcp_drain_allowed));
	return 0;
}

static int __init oplus_async_reclaim_init(void)
{
	int ret;

	lruvecd_tsk = kthread_run(kshrink_lruvecd_fn, NULL, "kshrink_lruvecd");
	if (IS_ERR(lruvecd_tsk)) {
		ret = PTR_ERR(lruvecd_tsk);
		lruvecd_tsk = NULL;
		return ret;
	}
	WRITE_ONCE(lruvecd_pid, lruvecd_tsk->pid);

	slabd_tsk = kthread_run(kshrink_slabd_fn, NULL, "kshrink_slabd");
	if (IS_ERR(slabd_tsk)) {
		ret = PTR_ERR(slabd_tsk);
		slabd_tsk = NULL;
		goto err_lru_kth;
	}
	WRITE_ONCE(slabd_pid, slabd_tsk->pid);

	ret = register_trace_android_vh_folio_trylock_set(vh_folio_trylock_set, NULL);
	if (ret)
		goto err_slab_kth;
	ret = register_trace_android_vh_folio_trylock_clear(vh_folio_trylock_clear, NULL);
	if (ret)
		goto err_h1;
	ret = register_trace_android_vh_get_folio_trylock_result(vh_get_folio_trylock_result, NULL);
	if (ret)
		goto err_h2;
	ret = register_trace_android_vh_do_folio_trylock(vh_do_folio_trylock, NULL);
	if (ret)
		goto err_h3;
	ret = register_trace_android_vh_handle_trylock_failed_folio(vh_handle_trylock_failed_folio, NULL);
	if (ret)
		goto err_h4;
	ret = register_trace_android_vh_adjust_nr_reclaimed(vh_adjust_nr_reclaimed, NULL);
	if (ret)
		goto err_h5;
	ret = register_trace_android_vh_evict_folios_bypass(vh_evict_folios_bypass, NULL);
	if (ret)
		goto err_h5b;
	ret = register_trace_android_vh_shrink_slab_bypass(vh_shrink_slab_bypass, NULL);
	if (ret)
		goto err_h5c;
	ret = register_trace_android_vh_drain_all_pages_bypass(vh_drain_all_pages_bypass, NULL);
	if (ret)
		goto err_h6;

	atomic_set(&lruvecd_ready, 1);
	atomic_set(&slabd_ready, 1);
	if (!register_pm_notifier(&ar_pm_nb))
		ar_pm_nb_registered = true;

	status_entry = proc_create_single("kshrink_lruvecd_status", 0444, NULL,
					  async_status_show);
	if (oplus_mem_proc_dir)
		ext_status_entry = proc_create_single("async_reclaim_stat", 0444,
						      oplus_mem_proc_dir,
						      async_status_show);

	pr_info("initialized (lruvecd=%d slabd=%d pcp_opt=%d)\n",
		lruvecd_pid, slabd_pid, enable_pcp_opt);
	return 0;

err_h6:
	unregister_trace_android_vh_shrink_slab_bypass(vh_shrink_slab_bypass, NULL);
err_h5c:
	unregister_trace_android_vh_evict_folios_bypass(vh_evict_folios_bypass, NULL);
err_h5b:
	unregister_trace_android_vh_adjust_nr_reclaimed(vh_adjust_nr_reclaimed, NULL);
err_h5:
	unregister_trace_android_vh_handle_trylock_failed_folio(vh_handle_trylock_failed_folio, NULL);
err_h4:
	unregister_trace_android_vh_do_folio_trylock(vh_do_folio_trylock, NULL);
err_h3:
	unregister_trace_android_vh_get_folio_trylock_result(vh_get_folio_trylock_result, NULL);
err_h2:
	unregister_trace_android_vh_folio_trylock_clear(vh_folio_trylock_clear, NULL);
err_h1:
	unregister_trace_android_vh_folio_trylock_set(vh_folio_trylock_set, NULL);
	tracepoint_synchronize_unregister();
err_slab_kth:
	WRITE_ONCE(slabd_pid, 0);
	kthread_stop(slabd_tsk);
	slabd_tsk = NULL;
err_lru_kth:
	WRITE_ONCE(lruvecd_pid, 0);
	kthread_stop(lruvecd_tsk);
	lruvecd_tsk = NULL;
	return ret;
}

static void __exit oplus_async_reclaim_exit(void)
{
	proc_remove(ext_status_entry);
	ext_status_entry = NULL;
	proc_remove(status_entry);
	status_entry = NULL;

	atomic_set(&slabd_ready, 0);
	if (ar_pm_nb_registered) {
		unregister_pm_notifier(&ar_pm_nb);
		ar_pm_nb_registered = false;
	}
	atomic_set(&lruvecd_ready, 0);

	unregister_trace_android_vh_drain_all_pages_bypass(vh_drain_all_pages_bypass, NULL);
	unregister_trace_android_vh_shrink_slab_bypass(vh_shrink_slab_bypass, NULL);
	unregister_trace_android_vh_evict_folios_bypass(vh_evict_folios_bypass, NULL);
	unregister_trace_android_vh_adjust_nr_reclaimed(vh_adjust_nr_reclaimed, NULL);
	unregister_trace_android_vh_handle_trylock_failed_folio(vh_handle_trylock_failed_folio, NULL);
	unregister_trace_android_vh_do_folio_trylock(vh_do_folio_trylock, NULL);
	unregister_trace_android_vh_get_folio_trylock_result(vh_get_folio_trylock_result, NULL);
	unregister_trace_android_vh_folio_trylock_clear(vh_folio_trylock_clear, NULL);
	unregister_trace_android_vh_folio_trylock_set(vh_folio_trylock_set, NULL);
	tracepoint_synchronize_unregister();

	if (slabd_tsk) {
		kthread_stop(slabd_tsk);
		slabd_tsk = NULL;
	}
	WRITE_ONCE(slabd_pid, 0);

	if (lruvecd_tsk) {
		kthread_stop(lruvecd_tsk);
		lruvecd_tsk = NULL;
	}
	WRITE_ONCE(lruvecd_pid, 0);

	putback_lruvecd_queue();
	pr_info("exited cleanly\n");
}

module_init(oplus_async_reclaim_init);
module_exit(oplus_async_reclaim_exit);
MODULE_SOFTDEP("pre: oplus_bsp_mm_osvelte");
MODULE_LICENSE("GPL v2");
MODULE_DESCRIPTION("Marble ColorOS async reclaim (kshrink_lruvecd, kshrink_slabd, pcppages_opt)");
