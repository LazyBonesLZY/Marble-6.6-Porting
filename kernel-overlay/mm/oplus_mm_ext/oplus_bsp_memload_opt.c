// SPDX-License-Identifier: GPL-2.0-only
/*
 * Marble ColorOS P4 memload_opt:
 *   - look_around: classic-LRU neighbor PTE reference batching using reserved
 *     PG_oem_reserved_1 (skips when MGLRU is active so lru_gen_look_around sees
 *     young bits intact).
 *   - mapped_protect: multi-mapped and foreground/UX/camera page protection
 *     using Linux 6.6 folio vendor hooks and FOLIOREF_KEEP (never bool true ==
 *     FOLIOREF_RECLAIM_CLEAN!).
 *   - mglru_opt: native 6.6 MGLRU activation tuning via exported
 *     lru_gen_caps, folio_activate, __lru_cache_activate_folio, and
 *     deactivate_file_folio (ZERO kallsyms, ZERO kprobes).
 */
#define pr_fmt(fmt) "oplus_memload_opt: " fmt

#include <linux/atomic.h>
#include <linux/bitops.h>
#include <linux/cred.h>
#include <linux/jiffies.h>
#include <linux/kernel.h>
#include <linux/marble_mm_osvelte.h>
#include <linux/marble_sa.h>
#include <linux/memcontrol.h>
#include <linux/mm.h>
#include <linux/mm_inline.h>
#include <linux/mmzone.h>
#include <linux/module.h>
#include <linux/page-flags.h>
#include <linux/pagemap.h>
#include <linux/pgtable.h>
#include <linux/proc_fs.h>
#include <linux/rcupdate.h>
#include <linux/rmap.h>
#include <linux/sched/rt.h>
#include <linux/seq_file.h>
#include <linux/swap.h>
#include <linux/uaccess.h>
#include <asm/tlbflush.h>
#include <trace/hooks/mm.h>
#include <trace/hooks/vmscan.h>

#include "../internal.h"
#include "../oplus_reclaim.h"

/* Matches enum folio_references in mm/vmscan.c. */
enum oplus_folio_ref {
	OPLUS_FOLIOREF_RECLAIM = 0,
	OPLUS_FOLIOREF_RECLAIM_CLEAN = 1,
	OPLUS_FOLIOREF_KEEP = 2,
	OPLUS_FOLIOREF_ACTIVATE = 3,
};

#define LOOK_AROUND_MAX			8
#define MAPCOUNT_PROTECT_THRESHOLD	20
#define RETRY_GET_MAPCOUNT		3

static inline void set_lookaround_ref(struct folio *folio)
{
	set_bit(PG_oem_reserved_1, folio_flags(folio, 0));
}

static inline void clear_lookaround_ref(struct page *page)
{
	unsigned long *flags = folio_flags(page_folio(page), 0);

	if (likely(!test_bit(PG_oem_reserved_1, flags)))
		return;
	clear_bit(PG_oem_reserved_1, flags);
}

static inline bool test_clear_lookaround_ref(struct folio *folio)
{
	unsigned long *flags = folio_flags(folio, 0);

	if (likely(!test_bit(PG_oem_reserved_1, flags)))
		return false;
	return test_and_clear_bit(PG_oem_reserved_1, flags);
}

static bool look_around_enable = true;
module_param(look_around_enable, bool, 0644);
static bool mapped_protect_enable = true;
module_param(mapped_protect_enable, bool, 0644);
static bool mglru_opt_enable = true;
module_param(mglru_opt_enable, bool, 0644);
static bool mglru_cool_unmap_enable = true;
module_param(mglru_cool_unmap_enable, bool, 0644);
static unsigned int mapcount_threshold = MAPCOUNT_PROTECT_THRESHOLD;
module_param(mapcount_threshold, uint, 0644);
static bool fg_level_protect_enable = true;
module_param(fg_level_protect_enable, bool, 0644);

/* ---------------- look_around state ---------------- */
static atomic64_t lookaround_skip_rmap = ATOMIC64_INIT(0);
static atomic64_t lookaround_batches = ATOMIC64_INIT(0);

/* ---------------- mapped_protect state ---------------- */
static atomic_long_t nr_mapped_multiple[2];
static atomic_long_t nr_mapped_multiple_debug[2];
static atomic_long_t max_nr_mapped_multiple[2];
static atomic64_t fg_protected_hits = ATOMIC64_INIT(0);
static atomic64_t multi_protected_hits = ATOMIC64_INIT(0);
static unsigned long mapcount_protected_high[2];
static unsigned long memavail_noprotected;
static atomic_t mapcount_protect_ready = ATOMIC_INIT(0);

/* ---------------- mglru_opt state ---------------- */
static atomic64_t mglru_activate_ok = ATOMIC64_INIT(0);
static atomic64_t mglru_activate_skip = ATOMIC64_INIT(0);
static atomic64_t mglru_add_lru_bypass = ATOMIC64_INIT(0);
static atomic64_t mglru_cool_unmap = ATOMIC64_INIT(0);

static struct proc_dir_entry *look_around_entry;
static struct proc_dir_entry *mapped_protect_entry;
static struct proc_dir_entry *mglru_debug_entry;
static bool classic_lru_hooks_registered;

static inline void atomic_long_dec_floor0(atomic_long_t *v)
{
	long cur = atomic_long_read(v);

	while (cur > 0 && !atomic_long_try_cmpxchg(v, &cur, cur - 1))
		;
}

static inline void atomic_long_sub_floor0(atomic_long_t *v, long delta)
{
	long cur = atomic_long_read(v);

	if (delta <= 0)
		return;
	while (cur > 0) {
		long next = cur > delta ? cur - delta : 0;

		if (atomic_long_try_cmpxchg(v, &cur, next))
			break;
	}
}

static inline void record_max(atomic_long_t *max_v, long val)
{
	long cur = atomic_long_read(max_v);

	while (val > cur && !atomic_long_try_cmpxchg(max_v, &cur, val))
		;
}

static bool current_is_fg_or_ux(void)
{
	struct pid *top;
	bool is_top = false;

	if (marble_sa_task_ux(current) || rt_task(current))
		return true;
	if (marble_osvelte_test_scene(MM_SCENE_CAMERA))
		return true;
	rcu_read_lock();
	top = rcu_dereference(marble_sa.top);
	if (top && task_tgid(current) == top)
		is_top = true;
	rcu_read_unlock();
	return is_top;
}

/* ---------------- look_around hooks ---------------- */
static void page_referenced_look_around(struct page_vma_mapped_walk *pvmw,
					struct folio *base_folio)
{
	int i;
	pte_t *pte;
	unsigned long start, end, addr;
	unsigned long look_pages = LOOK_AROUND_MAX;
	struct pglist_data *pgdat = folio_pgdat(base_folio);
	struct mem_cgroup *base_memcg = folio_memcg(base_folio);

	if (pvmw->ptl && spin_is_contended(pvmw->ptl))
		return;

	start = max(pvmw->address & PMD_MASK, pvmw->vma->vm_start);
	end = pmd_addr_end(pvmw->address, pvmw->vma->vm_end);

	if (end - start > look_pages * 2 * PAGE_SIZE) {
		if (pvmw->address - start < look_pages * PAGE_SIZE)
			end = start + look_pages * 2 * PAGE_SIZE;
		else if (end - pvmw->address < look_pages * PAGE_SIZE)
			start = end - look_pages * 2 * PAGE_SIZE;
		else {
			start = pvmw->address - look_pages * PAGE_SIZE;
			end = pvmw->address + look_pages * PAGE_SIZE;
		}
	}

	pte = pvmw->pte - (pvmw->address - start) / PAGE_SIZE;
	arch_enter_lazy_mmu_mode();
	rcu_read_lock();

	for (i = 0, addr = start; addr != end && i < (int)(look_pages * 2);
	     i++, addr += PAGE_SIZE) {
		pte_t pteval = ptep_get(pte + i);
		unsigned long pfn;
		struct folio *folio;

		if (!pte_present(pteval))
			continue;
		pfn = pte_pfn(pteval);
		if (is_zero_pfn(pfn) || pte_devmap(pteval) || pte_special(pteval))
			continue;
		if (!pte_young(pteval) || !pfn_valid(pfn))
			continue;
		if (pfn < pgdat->node_start_pfn || pfn >= pgdat_end_pfn(pgdat))
			continue;

		folio = pfn_folio(pfn);
		if (folio_is_zone_device(folio) || folio_test_reserved(folio) ||
		    folio_test_slab(folio) || !folio_test_lru(folio))
			continue;
		if (folio_nid(folio) != pgdat->node_id ||
		    folio_memcg_rcu(folio) != base_memcg)
			continue;
		/*
		 * Only clear the PTE accessed/young bit; never call
		 * folio_mark_dirty() under pvmw->ptl (requires memcg lock
		 * stabilization). Leaving the PTE dirty bit intact allows
		 * normal unmap/rmap to propagate dirty safely.
		 */
		if (!ptep_test_and_clear_young(pvmw->vma, addr, pte + i))
			continue;

		set_lookaround_ref(folio);
		if (pvmw->vma->vm_flags & VM_EXEC)
			folio_set_referenced(folio);
	}

	rcu_read_unlock();
	arch_leave_lazy_mmu_mode();
	atomic64_inc(&lookaround_batches);
}

static void vh_look_around(void *unused, struct page_vma_mapped_walk *pvmw,
			   struct folio *folio, struct vm_area_struct *vma,
			   int *referenced)
{
	/*
	 * Under MGLRU, mm/rmap.c invokes lru_gen_look_around() immediately
	 * after this hook; clearing PTE young here would blind MGLRU aging.
	 */
	if (lru_gen_enabled() || !READ_ONCE(look_around_enable))
		return;
	if (!pvmw || !pvmw->pte || !vma || !folio)
		return;
	if (vma->vm_flags & (VM_SPECIAL | VM_SEQ_READ | VM_RAND_READ))
		return;
	if (pte_young(ptep_get(pvmw->pte))) {
		page_referenced_look_around(pvmw, folio);
		*referenced += 1;
	}
}

static void vh_check_folio_look_around_ref(void *unused, struct folio *folio,
					   int *skip)
{
	if (!folio)
		return;
	if (test_clear_lookaround_ref(folio)) {
		atomic64_inc(&lookaround_skip_rmap);
		if (!*skip) {
			if (folio_test_referenced(folio)) {
				*skip = OPLUS_FOLIOREF_ACTIVATE;
			} else {
				folio_set_referenced(folio);
				*skip = OPLUS_FOLIOREF_KEEP;
			}
		}
	}
}

static void vh_test_clear_look_around_ref(void *unused, struct page *page)
{
	if (page)
		clear_lookaround_ref(page);
}

static void vh_look_around_migrate_folio(void *unused, struct folio *old_folio,
					 struct folio *new_folio)
{
	if (old_folio && new_folio && test_clear_lookaround_ref(old_folio))
		folio_set_referenced(new_folio);
}

/* ---------------- mapped_protect hooks ---------------- */
static bool folio_evictable_safe(struct folio *folio)
{
	bool ret;

	rcu_read_lock();
	ret = !mapping_unevictable(folio_mapping(folio)) &&
	      !folio_test_mlocked(folio);
	rcu_read_unlock();
	return ret;
}

static bool mapped_protected_full(int file)
{
	return (unsigned long)atomic_long_read(&nr_mapped_multiple[file]) >
	       READ_ONCE(mapcount_protected_high[file]);
}

static bool mem_available_low(void)
{
	static unsigned long last_jiffies;
	static bool last_low;
	unsigned long now = jiffies;
	unsigned long prev = smp_load_acquire(&last_jiffies);
	bool low;

	if (prev && time_before(now, prev + HZ / 10))
		return READ_ONCE(last_low);
	low = si_mem_available() < (long)READ_ONCE(memavail_noprotected);
	WRITE_ONCE(last_low, low);
	smp_store_release(&last_jiffies, now ? now : 1UL);
	return low;
}

static void vh_page_referenced_check_bypass(void *unused, struct folio *folio,
					    unsigned long nr_to_scan, int lru,
					    bool *bypass)
{
	unsigned int thr;

	if (*bypass || lru_gen_enabled() || !READ_ONCE(mapped_protect_enable) ||
	    !folio)
		return;
	if (!folio_evictable_safe(folio) || folio_test_unevictable(folio) ||
	    folio_test_referenced(folio))
		return;
	thr = READ_ONCE(mapcount_threshold);
	if (thr && folio_mapcount(folio) >= (int)thr && !mem_available_low()) {
		*bypass = true;
		atomic64_inc(&multi_protected_hits);
	}
}

static void vh_page_should_be_protected(void *unused, struct folio *folio,
					unsigned long nr_scanned, s8 priority,
					u64 *ext, int *should_protect)
{
	unsigned int thr;
	int file;

	if (*should_protect || !atomic_read(&mapcount_protect_ready) ||
	    !READ_ONCE(mapped_protect_enable) || !folio)
		return;

	/* Never protect under critical reclaim priority or low MemAvailable. */
	if (priority <= 2 || mem_available_low())
		return;

	if (!folio_evictable_safe(folio) || folio_test_unevictable(folio))
		return;

	file = folio_is_file_lru(folio) ? 1 : 0;
	thr = READ_ONCE(mapcount_threshold);
	if (thr && READ_ONCE(fg_level_protect_enable)) {
		/*
		 * OPlus multi-tier priority scaling:
		 *   priority >= 8 (light scan): protect shared .so/APEX at 75% threshold
		 *   priority 5..7 (moderate):   protect at configured threshold
		 *   priority 3..4 (heavy):      require 2x mapcount before keeping
		 */
		if (priority >= 8)
			thr = max(4U, (thr * 3U) / 4U);
		else if (priority <= 4)
			thr = min(256U, thr * 2U);
	}

	if (thr && folio_mapcount(folio) >= (int)thr) {
		if (!mapped_protected_full(file)) {
			*should_protect = OPLUS_FOLIOREF_KEEP;
			atomic64_inc(&multi_protected_hits);
		}
		return;
	}

	/* Gentle foreground/UX/camera executable file protection. */
	if (file && folio_test_referenced(folio) && current_is_fg_or_ux() &&
	    !mapped_protected_full(file)) {
		*should_protect = OPLUS_FOLIOREF_KEEP;
		atomic64_inc(&fg_protected_hits);
	}
}

static void vh_mark_page_accessed(void *unused, struct folio *folio)
{
	unsigned int thr;
	int file;

	if (!atomic_read(&mapcount_protect_ready) ||
	    !READ_ONCE(mapped_protect_enable) || !folio)
		return;
	if (lru_gen_enabled())
		return;

	thr = READ_ONCE(mapcount_threshold);
	if (!thr || folio_mapcount(folio) < (int)thr)
		return;
	if (!folio_test_lru(folio) || folio_test_unevictable(folio))
		return;

	file = folio_is_file_lru(folio) ? 1 : 0;
	if (!mapped_protected_full(file))
		folio_set_referenced(folio);
}

static void vh_update_page_mapcount(void *unused, struct page *page,
				    bool inc_size, bool compound,
				    int *first_mapping, bool *success)
{
	int mapcount, file;
	unsigned int thr;
	struct folio *folio;

	/*
	 * Always clear *success before any early return: mm/rmap.c reuses the
	 * same local bool across subpage iterations of a large folio.
	 */
	*success = false;
	if (lru_gen_enabled() || !atomic_read(&mapcount_protect_ready))
		return;

	*success = true;
	if (inc_size) {
		mapcount = atomic_inc_return(&page->_mapcount);
		if (first_mapping)
			*first_mapping = (mapcount == 0);
	} else {
		mapcount = atomic_add_return(-1, &page->_mapcount);
		if (first_mapping)
			*first_mapping = (mapcount < 0);
	}

	thr = READ_ONCE(mapcount_threshold);
	if (!thr || (mapcount + (inc_size ? 1 : 2)) != (int)thr)
		return;

	folio = page_folio(page);
	if (!folio_test_lru(folio) || folio_test_unevictable(folio))
		return;
#ifdef CONFIG_LRU_GEN
	if (folio_lru_gen(folio) >= 0)
		return;
#endif

	file = folio_is_file_lru(folio) ? 1 : 0;
	if (inc_size) {
		long v = atomic_long_inc_return(&nr_mapped_multiple[file]);

		record_max(&max_nr_mapped_multiple[file], v);
	} else {
		atomic_long_dec_floor0(&nr_mapped_multiple[file]);
	}
}

/*
 * Linux 6.6 mm/rmap.c skips android_vh_update_page_mapcount for order-0
 * folios (!folio_test_large). Track order-0 non-anon (file & shmem) threshold
 * crossings symmetrically via folio_add_file_rmap / folio_remove_rmap so
 * nr_mapped_multiple stays accurate after MGLRU is disabled at runtime.
 */
static void vh_folio_add_file_rmap(void *unused, struct folio *folio,
				   struct page *page, int nr_pages, int level)
{
	unsigned int thr;
	int file;
	long v;

	if (lru_gen_enabled() || !atomic_read(&mapcount_protect_ready) || !folio)
		return;
	if (folio_test_large(folio) || !folio_test_lru(folio) ||
	    folio_test_unevictable(folio))
		return;
#ifdef CONFIG_LRU_GEN
	if (folio_lru_gen(folio) >= 0)
		return;
#endif
	thr = READ_ONCE(mapcount_threshold);
	if (!thr || folio_mapcount(folio) != (int)thr - 1)
		return;
	file = folio_is_file_lru(folio) ? 1 : 0;
	v = atomic_long_inc_return(&nr_mapped_multiple[file]);
	record_max(&max_nr_mapped_multiple[file], v);
}

static void vh_folio_remove_rmap(void *unused, struct folio *folio,
				 struct page *page, int nr_pages, int level)
{
	unsigned int thr;
	int file;

	if (lru_gen_enabled() || !atomic_read(&mapcount_protect_ready) || !folio)
		return;
	if (folio_test_large(folio) || folio_test_anon(folio) ||
	    !folio_test_lru(folio) || folio_test_unevictable(folio))
		return;
#ifdef CONFIG_LRU_GEN
	if (folio_lru_gen(folio) >= 0)
		return;
#endif
	thr = READ_ONCE(mapcount_threshold);
	if (!thr || folio_mapcount(folio) != (int)thr - 1)
		return;
	file = folio_is_file_lru(folio) ? 1 : 0;
	atomic_long_dec_floor0(&nr_mapped_multiple[file]);
}

static void vh_add_page_to_lrulist(void *unused, struct folio *folio,
				   bool compound, enum lru_list lru)
{
	unsigned int thr;
	int file;
	long v;

	/*
	 * mm_inline.h invokes this only for classic LRU lists (after
	 * lru_gen_add_folio() returns false), including drain_evictable() when
	 * MGLRU turns off at runtime. Do not skip on lru_gen_enabled() so
	 * ON->OFF and OFF->ON migrations remain paired with vh_del_page_from_lrulist.
	 */
	if (!atomic_read(&mapcount_protect_ready) || !folio ||
	    lru == LRU_UNEVICTABLE)
		return;
	thr = READ_ONCE(mapcount_threshold);
	if (!thr || folio_mapcount(folio) < (int)thr)
		return;
	file = folio_is_file_lru(folio) ? 1 : 0;
	v = atomic_long_add_return(folio_nr_pages(folio),
				   &nr_mapped_multiple[file]);
	record_max(&max_nr_mapped_multiple[file], v);
}

static void vh_del_page_from_lrulist(void *unused, struct folio *folio,
				     bool compound, enum lru_list lru)
{
	unsigned int thr;
	int file;

	/*
	 * Invoked only for classic LRU removals (including fill_evictable()
	 * after lru_gen_enabled() flips true); always decrement so OFF->ON
	 * drains nr_mapped_multiple cleanly back to zero.
	 */
	if (!atomic_read(&mapcount_protect_ready) || !folio ||
	    lru == LRU_UNEVICTABLE)
		return;
	thr = READ_ONCE(mapcount_threshold);
	if (!thr || folio_mapcount(folio) < (int)thr)
		return;
	file = folio_is_file_lru(folio) ? 1 : 0;
	atomic_long_sub_floor0(&nr_mapped_multiple[file],
			       folio_nr_pages(folio));
}

static void vh_do_traversal_lruvec(void *unused, struct lruvec *lruvec)
{
	unsigned int thr = READ_ONCE(mapcount_threshold);
	struct folio *folio;
	unsigned long flags;
	int lru;

	/* Under MGLRU, lruvec->lists[] are unused; avoid touching them. */
	if (!lruvec || lru_gen_enabled() || !thr)
		return;

	spin_lock_irqsave(&lruvec->lru_lock, flags);
	for_each_evictable_lru(lru) {
		int file = is_file_lru(lru) ? 1 : 0;

		list_for_each_entry(folio, &lruvec->lists[lru], lru) {
			if (folio_mapcount(folio) >= (int)thr)
				atomic_long_add(folio_nr_pages(folio),
						&nr_mapped_multiple_debug[file]);
		}
	}
	spin_unlock_irqrestore(&lruvec->lru_lock, flags);
}

static void vh_show_mapcount_pages(void *unused, void *arg)
{
	pr_info("multi_mapped0:%ld multi_mapped1:%ld max0:%ld max1:%ld fg_hits:%lld multi_hits:%lld\n",
		atomic_long_read(&nr_mapped_multiple[0]),
		atomic_long_read(&nr_mapped_multiple[1]),
		atomic_long_read(&max_nr_mapped_multiple[0]),
		atomic_long_read(&max_nr_mapped_multiple[1]),
		atomic64_read(&fg_protected_hits),
		atomic64_read(&multi_protected_hits));
}

/* ---------------- mglru_opt hooks ---------------- */
static void vh_folio_add_lru_folio_activate(void *unused, struct folio *folio,
					    bool *bypass)
{
	if (!READ_ONCE(mglru_opt_enable) || !lru_gen_enabled())
		return;
	*bypass = true;
	atomic64_inc(&mglru_add_lru_bypass);
}

/*
 * Called from android_vh_filemap_fault_pre_folio_locked (outside PTE lock and
 * RCU read lock), so folio_activate() is safe here. Never register this on
 * android_vh_filemap_folio_mapped (runs under vmf->ptl + rcu_read_lock) or
 * deactivate_file_folio() on android_vh_folio_remove_rmap_ptes (runs under
 * PTE spinlock): taking lruvec->lru_lock or calling folio_put() inside ptl
 * causes ABBA lock inversion with vmscan/try_to_unmap. Cold-file cooling on
 * unmap is handled safely outside ptl by patches/kernel/oplus-mglru-cool-unmap.patch.
 */
static void vh_filemap_fault_folio_activate(void *unused, struct folio *folio)
{
	if (!READ_ONCE(mglru_opt_enable) || !lru_gen_enabled() || !folio)
		return;
	if (!lru_gen_in_fault() || (current->flags & PF_MEMALLOC))
		return;
	if (folio_test_active(folio) || folio_test_unevictable(folio)) {
		atomic64_inc(&mglru_activate_skip);
		return;
	}
	if (folio_test_lru(folio))
		folio_activate(folio);
	else
		__lru_cache_activate_folio(folio);
	atomic64_inc(&mglru_activate_ok);
}

static inline bool oplus_mglru_inc_refs_lockless(struct folio *folio)
{
#ifdef CONFIG_LRU_GEN
	unsigned long new_flags, old_flags = READ_ONCE(folio->flags);

	if (folio_test_unevictable(folio) || !(old_flags & BIT(PG_lru)))
		return false;
	if (!(old_flags & BIT(PG_referenced))) {
		folio_set_referenced(folio);
		return true;
	}
	if (!(old_flags & BIT(PG_workingset))) {
		folio_set_workingset(folio);
		return true;
	}
	do {
		if (!(old_flags & BIT(PG_lru)) ||
		    (old_flags & BIT(PG_unevictable)) ||
		    !(old_flags & BIT(PG_workingset)))
			return false;
		new_flags = old_flags & LRU_REFS_MASK;
		if (new_flags == LRU_REFS_MASK)
			return false;
		new_flags += BIT(LRU_REFS_PGOFF);
		new_flags |= old_flags & ~LRU_REFS_MASK;
	} while (!try_cmpxchg(&folio->flags, &old_flags, new_flags));
	return true;
#else
	(void)folio;
	return false;
#endif
}

static void vh_filemap_folio_mapped_lockless(void *unused, struct folio *folio)
{
	unsigned int thr;

	if (!READ_ONCE(mglru_opt_enable) || !lru_gen_enabled() || !folio)
		return;
	if (!lru_gen_in_fault() || (current->flags & PF_MEMALLOC))
		return;
	if (folio_test_active(folio) || folio_test_unevictable(folio)) {
		atomic64_inc(&mglru_activate_skip);
		return;
	}
	/*
	 * Under vmf->ptl + rcu_read_lock: NEVER call folio_activate() or
	 * folio_mark_accessed() (which could enter folio_activate() if
	 * lru_gen_enabled() flips 1->0 concurrently). Open-coded lockless
	 * oplus_mglru_inc_refs_lockless() touches only folio->flags so MGLRU
	 * sort_folio() grants +1 gen tier protection while cold libraries age.
	 */
	if (!folio_test_lru(folio)) {
		__lru_cache_activate_folio(folio);
		atomic64_inc(&mglru_activate_ok);
		return;
	}
	if (!READ_ONCE(mapped_protect_enable) || mem_available_low())
		return;
	thr = READ_ONCE(mapcount_threshold);
	if (thr && folio_mapcount(folio) >= (int)thr) {
		if (oplus_mglru_inc_refs_lockless(folio))
			atomic64_inc(&multi_protected_hits);
	} else if (current_is_fg_or_ux()) {
		if (oplus_mglru_inc_refs_lockless(folio))
			atomic64_inc(&fg_protected_hits);
	}
}

/* ---------------- procfs interfaces ---------------- */
static int look_around_show(struct seq_file *m, void *unused)
{
	seq_printf(m, "look_around pages:  %d \n", LOOK_AROUND_MAX * 2);
	seq_printf(m, "rmap_skip:  %lld \n", atomic64_read(&lookaround_skip_rmap));
	seq_printf(m, "batches:  %lld \n", atomic64_read(&lookaround_batches));
	seq_printf(m, "mglru_active:  %d \n", lru_gen_enabled() ? 1 : 0);
	return 0;
}

static int mapped_protect_show(struct seq_file *m, void *unused)
{
	atomic_long_set(&nr_mapped_multiple_debug[0], 0);
	atomic_long_set(&nr_mapped_multiple_debug[1], 0);
	if (!lru_gen_enabled())
		do_traversal_all_lruvec();

	seq_printf(m,
		   "now_anon_nr_mapped:     %ld\n"
		   "now_file_nr_mapped:     %ld\n"
		   "nr_anon_mapped_multiple:     %ld\n"
		   "nr_file_mapped_multiple:     %ld\n"
		   "max_nr_anon_mapped_multiple:     %ld\n"
		   "max_nr_file_mapped_multiple:     %ld\n"
		   "nr_anon_mapped_high:     %lu\n"
		   "nr_file_mapped_high:     %lu\n"
		   "memavail_noprotected:     %lu\n"
		   "fg_protected_hits:     %lld\n"
		   "multi_protected_hits:     %lld\n"
		   "mapcount_threshold:     %u\n",
		   atomic_long_read(&nr_mapped_multiple_debug[0]),
		   atomic_long_read(&nr_mapped_multiple_debug[1]),
		   atomic_long_read(&nr_mapped_multiple[0]),
		   atomic_long_read(&nr_mapped_multiple[1]),
		   atomic_long_read(&max_nr_mapped_multiple[0]),
		   atomic_long_read(&max_nr_mapped_multiple[1]),
		   READ_ONCE(mapcount_protected_high[0]),
		   READ_ONCE(mapcount_protected_high[1]),
		   READ_ONCE(memavail_noprotected),
		   atomic64_read(&fg_protected_hits),
		   atomic64_read(&multi_protected_hits),
		   READ_ONCE(mapcount_threshold));
	return 0;
}

static int mglru_debug_show(struct seq_file *m, void *unused)
{
	seq_printf(m, "mglru_opt_enabled %d\n",
		   (READ_ONCE(mglru_opt_enable) && lru_gen_enabled()) ? 1 : 0);
	seq_printf(m, "lru_gen_enabled %d\n", lru_gen_enabled() ? 1 : 0);
	seq_printf(m, "cool_unmap_enabled %d\n",
		   READ_ONCE(mglru_cool_unmap_enable) ? 1 : 0);
	seq_printf(m, "success_count %lld\n", atomic64_read(&mglru_activate_ok));
	seq_printf(m, "fail_count %lld\n", atomic64_read(&mglru_activate_skip));
	seq_printf(m, "add_lru_bypass %lld\n", atomic64_read(&mglru_add_lru_bypass));
	seq_printf(m, "cool_unmap_count %lld\n", atomic64_read(&mglru_cool_unmap));
	return 0;
}

static int mglru_debug_open(struct inode *inode, struct file *file)
{
	return single_open(file, mglru_debug_show, NULL);
}

static ssize_t mglru_debug_write(struct file *file, const char __user *buf,
				 size_t count, loff_t *ppos)
{
	char kbuf[32];
	unsigned int val;

	if (!capable(CAP_SYS_ADMIN) && !uid_eq(current_uid(), KUIDT_INIT(1000)))
		return -EPERM;
	if (!count || count >= sizeof(kbuf))
		return -EINVAL;
	if (copy_from_user(kbuf, buf, count))
		return -EFAULT;
	if (memchr(kbuf, '\0', count))
		return -EINVAL;
	kbuf[count] = '\0';

	if (kstrtouint(strim(kbuf), 10, &val) || val > 1)
		return -EINVAL;
	WRITE_ONCE(mglru_opt_enable, !!val);
	return count;
}

static const struct proc_ops mglru_debug_ops = {
	.proc_open = mglru_debug_open,
	.proc_read = seq_read,
	.proc_write = mglru_debug_write,
	.proc_lseek = seq_lseek,
	.proc_release = single_release,
};

static int __init register_classic_lru_hooks(void)
{
	int ret;

	/* look_around hooks */
	ret = register_trace_android_vh_look_around(vh_look_around, NULL);
	if (ret)
		return ret;
	ret = register_trace_android_vh_check_folio_look_around_ref(
		vh_check_folio_look_around_ref, NULL);
	if (ret)
		goto err_la1;
	ret = register_trace_android_vh_test_clear_look_around_ref(
		vh_test_clear_look_around_ref, NULL);
	if (ret)
		goto err_la2;
	ret = register_trace_android_vh_look_around_migrate_folio(
		vh_look_around_migrate_folio, NULL);
	if (ret)
		goto err_la3;

	/* mapped_protect classic-LRU hooks */
	ret = register_trace_android_vh_page_referenced_check_bypass(
		vh_page_referenced_check_bypass, NULL);
	if (ret)
		goto err_la4;
	ret = register_trace_android_vh_update_page_mapcount(
		vh_update_page_mapcount, NULL);
	if (ret)
		goto err_mp1;
	ret = register_trace_android_vh_folio_add_file_rmap(
		vh_folio_add_file_rmap, NULL);
	if (ret)
		goto err_mp1a;
	ret = register_trace_android_vh_folio_remove_rmap(
		vh_folio_remove_rmap, NULL);
	if (ret)
		goto err_mp1b;
	ret = register_trace_android_vh_add_page_to_lrulist(
		vh_add_page_to_lrulist, NULL);
	if (ret)
		goto err_mp2;
	ret = register_trace_android_vh_del_page_from_lrulist(
		vh_del_page_from_lrulist, NULL);
	if (ret)
		goto err_mp3;
	ret = register_trace_android_vh_mark_page_accessed(
		vh_mark_page_accessed, NULL);
	if (ret)
		goto err_mp4;

	classic_lru_hooks_registered = true;
	return 0;

err_mp4:
	unregister_trace_android_vh_del_page_from_lrulist(
		vh_del_page_from_lrulist, NULL);
err_mp3:
	unregister_trace_android_vh_add_page_to_lrulist(
		vh_add_page_to_lrulist, NULL);
err_mp2:
	unregister_trace_android_vh_folio_remove_rmap(
		vh_folio_remove_rmap, NULL);
err_mp1b:
	unregister_trace_android_vh_folio_add_file_rmap(
		vh_folio_add_file_rmap, NULL);
err_mp1a:
	unregister_trace_android_vh_update_page_mapcount(
		vh_update_page_mapcount, NULL);
err_mp1:
	unregister_trace_android_vh_page_referenced_check_bypass(
		vh_page_referenced_check_bypass, NULL);
err_la4:
	unregister_trace_android_vh_look_around_migrate_folio(
		vh_look_around_migrate_folio, NULL);
err_la3:
	unregister_trace_android_vh_test_clear_look_around_ref(
		vh_test_clear_look_around_ref, NULL);
err_la2:
	unregister_trace_android_vh_check_folio_look_around_ref(
		vh_check_folio_look_around_ref, NULL);
err_la1:
	unregister_trace_android_vh_look_around(vh_look_around, NULL);
	tracepoint_synchronize_unregister();
	return ret;
}

static void unregister_classic_lru_hooks(void)
{
	if (!classic_lru_hooks_registered)
		return;
	classic_lru_hooks_registered = false;

	unregister_trace_android_vh_mark_page_accessed(
		vh_mark_page_accessed, NULL);
	unregister_trace_android_vh_del_page_from_lrulist(
		vh_del_page_from_lrulist, NULL);
	unregister_trace_android_vh_add_page_to_lrulist(
		vh_add_page_to_lrulist, NULL);
	unregister_trace_android_vh_folio_remove_rmap(
		vh_folio_remove_rmap, NULL);
	unregister_trace_android_vh_folio_add_file_rmap(
		vh_folio_add_file_rmap, NULL);
	unregister_trace_android_vh_update_page_mapcount(
		vh_update_page_mapcount, NULL);
	unregister_trace_android_vh_page_referenced_check_bypass(
		vh_page_referenced_check_bypass, NULL);

	unregister_trace_android_vh_look_around_migrate_folio(
		vh_look_around_migrate_folio, NULL);
	unregister_trace_android_vh_test_clear_look_around_ref(
		vh_test_clear_look_around_ref, NULL);
	unregister_trace_android_vh_check_folio_look_around_ref(
		vh_check_folio_look_around_ref, NULL);
	unregister_trace_android_vh_look_around(vh_look_around, NULL);
}

static int __init oplus_memload_opt_init(void)
{
	int ret, retry = 0;
	unsigned long total = totalram_pages();

	WRITE_ONCE(memavail_noprotected, total / 10);
	WRITE_ONCE(mapcount_protected_high[0], (total / 10) >> 1);
	WRITE_ONCE(mapcount_protected_high[1], (total / 10) >> 1);

	/*
	 * Always register classic-LRU hooks: ColorOS init.oplus.nandswap.sh
	 * disables MGLRU at runtime after module init. Every classic hook
	 * early-returns while lru_gen_enabled() is true (or is only invoked
	 * for classic LRU lists by mm_inline.h).
	 */
	ret = register_classic_lru_hooks();
	if (ret)
		return ret;

	/* mapped_protect shared/debug hooks */
	ret = register_trace_android_vh_page_should_be_protected(
		vh_page_should_be_protected, NULL);
	if (ret)
		goto err_classic;
	ret = register_trace_android_vh_do_traversal_lruvec(
		vh_do_traversal_lruvec, NULL);
	if (ret)
		goto err_mp5;
	ret = register_trace_android_vh_show_mapcount_pages(
		vh_show_mapcount_pages, NULL);
	if (ret)
		goto err_mp6;

	/* mglru_opt hooks */
	ret = register_trace_android_vh_folio_add_lru_folio_activate(
		vh_folio_add_lru_folio_activate, NULL);
	if (ret)
		goto err_mp7;
	ret = register_trace_android_vh_filemap_fault_pre_folio_locked(
		vh_filemap_fault_folio_activate, NULL);
	if (ret)
		goto err_mg1;
	ret = register_trace_android_vh_filemap_folio_mapped(
		vh_filemap_folio_mapped_lockless, NULL);
	if (ret)
		goto err_mg2;

	if (!lru_gen_enabled()) {
		do {
			long v0, v1;

			atomic_long_set(&nr_mapped_multiple_debug[0], 0);
			atomic_long_set(&nr_mapped_multiple_debug[1], 0);
			do_traversal_all_lruvec();
			v0 = atomic_long_read(&nr_mapped_multiple_debug[0]);
			v1 = atomic_long_read(&nr_mapped_multiple_debug[1]);
			atomic_long_set(&nr_mapped_multiple[0], v0);
			atomic_long_set(&nr_mapped_multiple[1], v1);
			record_max(&max_nr_mapped_multiple[0], v0);
			record_max(&max_nr_mapped_multiple[1], v1);
		} while (++retry < RETRY_GET_MAPCOUNT &&
			 (atomic_long_read(&nr_mapped_multiple[0]) == 0 &&
			  atomic_long_read(&nr_mapped_multiple[1]) == 0));
	}

	atomic_set(&mapcount_protect_ready, 1);

	look_around_entry = proc_create_single("look_around_stat", 0444, NULL,
					       look_around_show);
	mapped_protect_entry = proc_create_single("mapped_protect_show", 0444,
						  NULL, mapped_protect_show);
	if (oplus_mem_proc_dir) {
		mglru_debug_entry = proc_create("mglru_opt_debug", 0640,
						oplus_mem_proc_dir,
						&mglru_debug_ops);
		if (mglru_debug_entry)
			proc_set_user(mglru_debug_entry, GLOBAL_ROOT_UID,
				      KGIDT_INIT(1000));
	}

	pr_info("initialized (lru_gen=%d mglru_opt=%d look_around=%d mapped_protect=%d)\n",
		lru_gen_enabled() ? 1 : 0, mglru_opt_enable,
		look_around_enable, mapped_protect_enable);
	return 0;

err_mg2:
	unregister_trace_android_vh_filemap_fault_pre_folio_locked(
		vh_filemap_fault_folio_activate, NULL);
err_mg1:
	unregister_trace_android_vh_folio_add_lru_folio_activate(
		vh_folio_add_lru_folio_activate, NULL);
err_mp7:
	unregister_trace_android_vh_show_mapcount_pages(
		vh_show_mapcount_pages, NULL);
err_mp6:
	unregister_trace_android_vh_do_traversal_lruvec(
		vh_do_traversal_lruvec, NULL);
err_mp5:
	unregister_trace_android_vh_page_should_be_protected(
		vh_page_should_be_protected, NULL);
err_classic:
	unregister_classic_lru_hooks();
	tracepoint_synchronize_unregister();
	return ret;
}

static void __exit oplus_memload_opt_exit(void)
{
	proc_remove(mglru_debug_entry);
	mglru_debug_entry = NULL;
	proc_remove(mapped_protect_entry);
	mapped_protect_entry = NULL;
	proc_remove(look_around_entry);
	look_around_entry = NULL;

	atomic_set(&mapcount_protect_ready, 0);

	unregister_trace_android_vh_filemap_folio_mapped(
		vh_filemap_folio_mapped_lockless, NULL);
	unregister_trace_android_vh_filemap_fault_pre_folio_locked(
		vh_filemap_fault_folio_activate, NULL);
	unregister_trace_android_vh_folio_add_lru_folio_activate(
		vh_folio_add_lru_folio_activate, NULL);

	unregister_trace_android_vh_show_mapcount_pages(
		vh_show_mapcount_pages, NULL);
	unregister_trace_android_vh_do_traversal_lruvec(
		vh_do_traversal_lruvec, NULL);
	unregister_trace_android_vh_page_should_be_protected(
		vh_page_should_be_protected, NULL);

	unregister_classic_lru_hooks();

	tracepoint_synchronize_unregister();
	pr_info("exited cleanly\n");
}

module_init(oplus_memload_opt_init);
module_exit(oplus_memload_opt_exit);
MODULE_SOFTDEP("pre: oplus_bsp_sched_assist oplus_bsp_mm_osvelte");
MODULE_LICENSE("GPL v2");
MODULE_DESCRIPTION("Marble ColorOS memload_opt (look_around, mapped_protect, mglru_opt)");
