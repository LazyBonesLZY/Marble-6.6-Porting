// SPDX-License-Identifier: GPL-2.0-only
/*
 * Marble ColorOS P5 kcompressd: async zram bio write compression daemon.
 * Adapted cleanly to Linux 6.6.165 with safe teardown and zero proc collisions.
 */
#define pr_fmt(fmt) "kcompressd: " fmt

#include <linux/atomic.h>
#include <linux/bio.h>
#include <linux/cpufreq.h>
#include <linux/cpumask.h>
#include <linux/kfifo.h>
#include <linux/kthread.h>
#include <linux/marble_mm_osvelte.h>
#include <linux/mempool.h>
#include <linux/mm.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/proc_fs.h>
#include <linux/sched/mm.h>
#include <linux/seq_file.h>
#include <linux/slab.h>
#include <linux/spinlock.h>
#include <linux/suspend.h>
#include <linux/swap.h>
#include <linux/wait.h>
#include <trace/hooks/mm.h>

#include "kcompressd.h"

#define KCOMP_DEFAULT_QUEUE_SIZE	2048U
#define KCOMP_MAX_WORKERS		4U
#define KCOMP_BIO_POOL_MIN_NR		1024

struct kcomp_work {
	void *mem;
	struct bio *bio;
	kcompress_cb_t cb;
};

struct kcomp_worker {
	struct task_struct *tsk;
	DECLARE_KFIFO_PTR(fifo, struct kcomp_work);
	spinlock_t lock;
	wait_queue_head_t wq;
	atomic_t active;
};

static bool g_kcomp_enable = true;
module_param_named(kcompressd_enable, g_kcomp_enable, bool, 0644);
static unsigned int nr_kcompressd = 4;
module_param(nr_kcompressd, uint, 0444);
static unsigned int queue_size_per_kcompressd = KCOMP_DEFAULT_QUEUE_SIZE;
module_param(queue_size_per_kcompressd, uint, 0444);

static DEFINE_MUTEX(kcomp_ctrl_lock);
static struct kcomp_worker *kcomp_workers;
static unsigned int kcomp_worker_cnt;
static atomic_t kcomp_ready = ATOMIC_INIT(0);
static atomic_t kcomp_pending = ATOMIC_INIT(0);
static atomic_t kcomp_inflight = ATOMIC_INIT(0);
static atomic_t kcomp_pause_cnt = ATOMIC_INIT(0);
static DECLARE_WAIT_QUEUE_HEAD(kcomp_idle_wq);
static atomic_t kcomp_rr = ATOMIC_INIT(0);
static atomic64_t kcomp_queued = ATOMIC64_INIT(0);
static atomic64_t kcomp_done = ATOMIC64_INIT(0);
static atomic64_t kcomp_dropped = ATOMIC64_INIT(0);
static struct proc_dir_entry *kcomp_stat_entry;
static struct proc_dir_entry *kcomp_debug_entry;
static int kcomp_saved_bio_pool_min_nr;
static bool kcomp_pm_registered;
static bool kcomp_pm_quiesced;

int kcompressd_enabled(void)
{
	return atomic_read(&kcomp_ready) && !atomic_read(&kcomp_pause_cnt) &&
	       READ_ONCE(g_kcomp_enable) && READ_ONCE(kcomp_worker_cnt) > 0;
}
EXPORT_SYMBOL_GPL(kcompressd_enabled);

static void kcomp_complete(struct kcomp_work *item)
{
	if (item->bio)
		bio_put(item->bio);
	if (atomic_dec_and_test(&kcomp_pending))
		wake_up(&kcomp_idle_wq);
	atomic64_inc(&kcomp_done);
}

static void kcomp_drain_fifo(struct kcomp_worker *w)
{
	struct kcomp_work item;
	unsigned long flags;

	for (;;) {
		spin_lock_irqsave(&w->lock, flags);
		if (!kfifo_get(&w->fifo, &item)) {
			spin_unlock_irqrestore(&w->lock, flags);
			break;
		}
		spin_unlock_irqrestore(&w->lock, flags);
		if (item.cb) {
			unsigned int pflags = memalloc_noreclaim_save();

			item.cb(item.mem, item.bio);
			memalloc_noreclaim_restore(pflags);
		}
		kcomp_complete(&item);
	}
}

static bool kcomp_pin_little_cores(void)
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

static int kcompressd_fn(void *data)
{
	struct kcomp_worker *w = data;
	struct kcomp_work item;
	unsigned long flags;
	bool pinned;

	pinned = kcomp_pin_little_cores();

	/*
	 * Block I/O completion worker: must NOT be freezable, otherwise
	 * swap writeback BIOs submitted during freeze_kernel_threads() stall
	 * folio_wait_writeback() / kcompressd_quiesce(). Wrap item.cb() in
	 * memalloc_noreclaim_save() so zs_malloc never recurses into swapout.
	 */
	while (!kthread_should_stop()) {
		wait_event_interruptible(w->wq,
					 kthread_should_stop() ||
					 atomic_read(&w->active) != 0);
		if (kthread_should_stop())
			break;
		if (!pinned)
			pinned = kcomp_pin_little_cores();

		for (;;) {
			spin_lock_irqsave(&w->lock, flags);
			if (!kfifo_get(&w->fifo, &item)) {
				atomic_set(&w->active, 0);
				spin_unlock_irqrestore(&w->lock, flags);
				break;
			}
			spin_unlock_irqrestore(&w->lock, flags);
			if (item.cb) {
				unsigned int pflags = memalloc_noreclaim_save();

				item.cb(item.mem, item.bio);
				memalloc_noreclaim_restore(pflags);
			}
			kcomp_complete(&item);
		}
	}

	kcomp_drain_fifo(w);
	return 0;
}

int schedule_bio_write(void *mem, struct bio *bio, kcompress_cb_t cb)
{
	unsigned int cnt, start, tries;
	struct kcomp_worker *w = NULL;
	struct kcomp_work item;
	unsigned long flags;
	bool queued = false;
	int ret = 0;

	if (!bio || !cb)
		return -EINVAL;
	/*
	 * Match OPlus upstream kcompressd: only queue async kswapd swap-out BIOs
	 * for non-shmem folios; sync BIOs (submit_bio_wait) execute inline.
	 */
	if (!current_is_kswapd() || op_is_sync(bio->bi_opf) || !bio_has_data(bio))
		return -EAGAIN;
	{
		struct bio_vec bv = bio_iter_iovec(bio, bio->bi_iter);

		if (!bv.bv_page || !page_folio(bv.bv_page)->mapping)
			return -EAGAIN;
	}

	atomic_inc(&kcomp_inflight);
	smp_mb__after_atomic();
	cnt = READ_ONCE(kcomp_worker_cnt);
	if (!atomic_read(&kcomp_ready) || atomic_read(&kcomp_pause_cnt) ||
	    !cnt || !READ_ONCE(kcomp_workers)) {
		ret = -EAGAIN;
		goto out_inflight;
	}

	start = (unsigned int)atomic_inc_return(&kcomp_rr) % cnt;
	bio_get(bio);
	item.mem = mem;
	item.bio = bio;
	item.cb = cb;

	for (tries = 0; tries < cnt; tries++) {
		w = &kcomp_workers[(start + tries) % cnt];
		spin_lock_irqsave(&w->lock, flags);
		if (!atomic_read(&kcomp_ready) || atomic_read(&kcomp_pause_cnt)) {
			spin_unlock_irqrestore(&w->lock, flags);
			bio_put(bio);
			ret = -EAGAIN;
			goto out_inflight;
		}
		if (kfifo_put(&w->fifo, item)) {
			atomic_inc(&kcomp_pending);
			atomic_set(&w->active, 1);
			spin_unlock_irqrestore(&w->lock, flags);
			queued = true;
			break;
		}
		spin_unlock_irqrestore(&w->lock, flags);
	}
	if (!queued) {
		bio_put(bio);
		atomic64_inc(&kcomp_dropped);
		ret = -ENOSPC;
		goto out_inflight;
	}

	atomic64_inc(&kcomp_queued);
	wake_up_interruptible(&w->wq);

out_inflight:
	if (atomic_dec_and_test(&kcomp_inflight))
		wake_up(&kcomp_idle_wq);
	return ret;
}
EXPORT_SYMBOL_GPL(schedule_bio_write);

static void vh_swap_writepage(void *unused, unsigned long *sis_flags,
			      struct page *page)
{
	(void)unused;
	if (!kcompressd_enabled() || !sis_flags || !page)
		return;
	/*
	 * kswapd carries PF_MEMALLOC | PF_KSWAPD: allow kswapd non-shmem anon
	 * swap-out to take swap_writepage_bdev_async() into kcompressd while
	 * keeping direct reclaim (!PF_KSWAPD) and shmem synchronous.
	 */
	if (!current_is_kswapd() || !page_folio(page)->mapping)
		return;
	*sis_flags &= ~SWP_SYNCHRONOUS_IO;
}

static int kcomp_stat_show(struct seq_file *m, void *v)
{
	seq_printf(m,
		   "enabled: %d\n"
		   "workers: %u\n"
		   "queue_size: %u\n"
		   "bio_pool_min_nr: %d\n"
		   "queued: %lld\n"
		   "done: %lld\n"
		   "dropped: %lld\n",
		   kcompressd_enabled(),
		   READ_ONCE(kcomp_worker_cnt),
		   READ_ONCE(queue_size_per_kcompressd),
		   READ_ONCE(fs_bio_set.bio_pool.min_nr),
		   atomic64_read(&kcomp_queued),
		   atomic64_read(&kcomp_done),
		   atomic64_read(&kcomp_dropped));
	return 0;
}

static int kcomp_pm_event(struct notifier_block *nb, unsigned long event,
			  void *unused)
{
	switch (event) {
	case PM_SUSPEND_PREPARE:
		if (!xchg(&kcomp_pm_quiesced, true))
			kcompressd_quiesce();
		break;
	case PM_POST_SUSPEND:
		if (xchg(&kcomp_pm_quiesced, false))
			kcompressd_resume();
		break;
	default:
		break;
	}
	return NOTIFY_DONE;
}

static struct notifier_block kcomp_pm_nb = {
	.notifier_call = kcomp_pm_event,
};

int kcompressd_init(void)
{
	unsigned int cnt, qsize, i;
	int ret;

	mutex_lock(&kcomp_ctrl_lock);
	cnt = clamp(nr_kcompressd, 1U, KCOMP_MAX_WORKERS);
	qsize = roundup_pow_of_two(clamp(queue_size_per_kcompressd, 64U, 16384U));
	kcomp_workers = kcalloc(cnt, sizeof(*kcomp_workers), GFP_KERNEL);
	if (!kcomp_workers) {
		ret = -ENOMEM;
		goto out_unlock;
	}

	for (i = 0; i < cnt; i++) {
		spin_lock_init(&kcomp_workers[i].lock);
		init_waitqueue_head(&kcomp_workers[i].wq);
		atomic_set(&kcomp_workers[i].active, 0);
		ret = kfifo_alloc(&kcomp_workers[i].fifo, qsize, GFP_KERNEL);
		if (ret)
			goto err_alloc;
		kcomp_workers[i].tsk = kthread_run(kcompressd_fn,
						   &kcomp_workers[i],
						   "kcompressd:%u", i);
		if (IS_ERR(kcomp_workers[i].tsk)) {
			ret = PTR_ERR(kcomp_workers[i].tsk);
			kcomp_workers[i].tsk = NULL;
			kfifo_free(&kcomp_workers[i].fifo);
			goto err_alloc;
		}
	}

	ret = register_trace_android_vh_swap_writepage(vh_swap_writepage, NULL);
	if (ret)
		goto err_alloc;

	{
		int cur_min_nr = READ_ONCE(fs_bio_set.bio_pool.min_nr);

		if (cur_min_nr > 0 && cur_min_nr < KCOMP_BIO_POOL_MIN_NR) {
			int mret = mempool_resize(&fs_bio_set.bio_pool,
						  KCOMP_BIO_POOL_MIN_NR);

			if (mret)
				pr_warn("mempool_resize(fs_bio_set.bio_pool, %d) failed: %d\n",
					KCOMP_BIO_POOL_MIN_NR, mret);
			else
				kcomp_saved_bio_pool_min_nr = cur_min_nr;
		}
	}

	WRITE_ONCE(kcomp_worker_cnt, cnt);
	atomic_set(&kcomp_pending, 0);
	atomic_set(&kcomp_inflight, 0);
	atomic_set(&kcomp_pause_cnt, 0);
	atomic_set(&kcomp_ready, 1);

	if (oplus_mem_proc_dir) {
		kcomp_stat_entry = proc_create_single("kcompressd_stat", 0444,
						      oplus_mem_proc_dir,
						      kcomp_stat_show);
		kcomp_debug_entry = proc_create_single("kcompressd_debug", 0444,
						       oplus_mem_proc_dir,
						       kcomp_stat_show);
	}
	mutex_unlock(&kcomp_ctrl_lock);
	if (!register_pm_notifier(&kcomp_pm_nb))
		kcomp_pm_registered = true;
	return 0;

err_alloc:
	while (i-- > 0) {
		if (kcomp_workers[i].tsk) {
			kthread_stop(kcomp_workers[i].tsk);
			kcomp_workers[i].tsk = NULL;
		}
		kcomp_drain_fifo(&kcomp_workers[i]);
		kfifo_free(&kcomp_workers[i].fifo);
	}
	kfree(kcomp_workers);
	kcomp_workers = NULL;
	WRITE_ONCE(kcomp_worker_cnt, 0);
	atomic_set(&kcomp_pause_cnt, 1);
out_unlock:
	mutex_unlock(&kcomp_ctrl_lock);
	return ret;
}

void kcompressd_quiesce(void)
{
	mutex_lock(&kcomp_ctrl_lock);
	atomic_inc(&kcomp_pause_cnt);
	atomic_set(&kcomp_ready, 0);
	smp_mb();
	mutex_unlock(&kcomp_ctrl_lock);
	wait_event(kcomp_idle_wq,
		   atomic_read(&kcomp_inflight) == 0 &&
		   atomic_read(&kcomp_pending) == 0);
}
EXPORT_SYMBOL_GPL(kcompressd_quiesce);

void kcompressd_resume(void)
{
	mutex_lock(&kcomp_ctrl_lock);
	if (atomic_dec_if_positive(&kcomp_pause_cnt) == 0 &&
	    READ_ONCE(kcomp_worker_cnt))
		atomic_set(&kcomp_ready, 1);
	mutex_unlock(&kcomp_ctrl_lock);
}
EXPORT_SYMBOL_GPL(kcompressd_resume);

void kcompressd_exit(void)
{
	unsigned int i, cnt;

	if (kcomp_pm_registered) {
		unregister_pm_notifier(&kcomp_pm_nb);
		kcomp_pm_registered = false;
	}
	if (xchg(&kcomp_pm_quiesced, false))
		kcompressd_resume();

	kcompressd_quiesce();
	mutex_lock(&kcomp_ctrl_lock);
	proc_remove(kcomp_debug_entry);
	kcomp_debug_entry = NULL;
	proc_remove(kcomp_stat_entry);
	kcomp_stat_entry = NULL;

	cnt = READ_ONCE(kcomp_worker_cnt);
	WRITE_ONCE(kcomp_worker_cnt, 0);

	if (kcomp_workers) {
		unregister_trace_android_vh_swap_writepage(vh_swap_writepage, NULL);
		tracepoint_synchronize_unregister();
		for (i = 0; i < cnt; i++) {
			if (kcomp_workers[i].tsk) {
				kthread_stop(kcomp_workers[i].tsk);
				kcomp_workers[i].tsk = NULL;
			}
			kcomp_drain_fifo(&kcomp_workers[i]);
			kfifo_free(&kcomp_workers[i].fifo);
		}
		kfree(kcomp_workers);
		kcomp_workers = NULL;
	}
	if (kcomp_saved_bio_pool_min_nr > 0) {
		if (READ_ONCE(fs_bio_set.bio_pool.min_nr) == KCOMP_BIO_POOL_MIN_NR)
			mempool_resize(&fs_bio_set.bio_pool,
				       kcomp_saved_bio_pool_min_nr);
		kcomp_saved_bio_pool_min_nr = 0;
	}
	atomic_set(&kcomp_pause_cnt, 1);
	mutex_unlock(&kcomp_ctrl_lock);
}
