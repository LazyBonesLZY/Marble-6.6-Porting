// SPDX-License-Identifier: GPL-2.0-only
/*
 * Marble ColorOS P5 kswapd_opt delta module.
 * Does NOT duplicate /proc/oplus_mem/{alloc_adjust_ctrl,kswapd_load_stat,
 * kswapd_debug,kswapd_nice} owned by mm/oplus_reclaim.c.
 * Adds only the missing donor controls:
 *   - /proc/oplus_mem/costly_alloc_mask_reclaim
 *   - /proc/oplus_mem/mask_kswapd_reclaim
 *   - /proc/oplus_mem/kswapd_slowpath_orders
 */
#define pr_fmt(fmt) "oplus_kswapd_opt: " fmt

#include <linux/atomic.h>
#include <linux/cpufreq.h>
#include <linux/cpumask.h>
#include <linux/cred.h>
#include <linux/gfp.h>
#include <linux/jump_label.h>
#include <linux/kernel.h>
#include <linux/marble_mm_osvelte.h>
#include <linux/memory_hotplug.h>
#include <linux/mmzone.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/proc_fs.h>
#include <linux/sched/topology.h>
#include <linux/sched/task.h>
#include <linux/seq_file.h>
#include <linux/uaccess.h>
#include <trace/hooks/mm.h>

#define ALLOC_MASK_KSWAPD_RECLAIM_ORDER	3U

/* 0=all node CPUs, 1=LITTLE min-freq cluster, 2=non-prime CPUs (default). */
static unsigned int kswapd_cpu_mode = 2;
module_param(kswapd_cpu_mode, uint, 0644);

static DEFINE_MUTEX(mask_reclaim_lock);
static DEFINE_STATIC_KEY_FALSE(costly_alloc_mask_reclaim);
static bool g_mask_reclaim_enabled;
static bool gfp_hook_registered;
static bool kopt_exiting;
static int g_mask_kswapd_reclaim_status;
static atomic64_t slowpath_orders[NR_PAGE_ORDERS];
static atomic64_t masked_reclaim_cnt = ATOMIC64_INIT(0);
static atomic64_t masked_kswapd_cnt = ATOMIC64_INIT(0);

static struct proc_dir_entry *mask_reclaim_entry;
static struct proc_dir_entry *mask_kswapd_entry;
static struct proc_dir_entry *slowpath_entry;
static struct proc_dir_entry *cpu_mode_entry;

static bool kopt_allowed(void)
{
	return capable(CAP_SYS_ADMIN) || uid_eq(current_uid(), KUIDT_INIT(1000));
}

static int parse_int_user(const char __user *buf, size_t count, int *out)
{
	char kbuf[32];

	if (!kopt_allowed())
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

static void vh_customize_alloc_gfp(void *unused, gfp_t *alloc_gfp,
				   unsigned int order)
{
	const unsigned int restricted = PF_MEMALLOC | PF_MEMALLOC_NOIO |
					PF_MEMALLOC_NOFS | PF_MEMALLOC_PIN;

	if (!static_branch_unlikely(&costly_alloc_mask_reclaim) || !alloc_gfp)
		return;
	if ((*alloc_gfp & __GFP_NOFAIL) || (current->flags & restricted))
		return;
	if (READ_ONCE(g_mask_kswapd_reclaim_status) > 0 &&
	    order == ALLOC_MASK_KSWAPD_RECLAIM_ORDER &&
	    !(*alloc_gfp & __GFP_DMA32)) {
		*alloc_gfp &= ~__GFP_KSWAPD_RECLAIM;
		atomic64_inc(&masked_kswapd_cnt);
	}
	if (likely(order <= PAGE_ALLOC_COSTLY_ORDER) ||
	    !(*alloc_gfp & __GFP_NORETRY))
		return;
	*alloc_gfp &= ~__GFP_RECLAIM;
	atomic64_inc(&masked_reclaim_cnt);
}

static void vh_alloc_pages_slowpath_end(void *unused, gfp_t *gfp_mask,
					unsigned int order,
					unsigned long alloc_start,
					u64 stime,
					unsigned long did_some_progress,
					unsigned long pages_reclaimed,
					int retry_loop_count)
{
	if (!gfp_mask || !(*gfp_mask & __GFP_KSWAPD_RECLAIM))
		return;
	if (order >= NR_PAGE_ORDERS)
		return;
	atomic64_inc(&slowpath_orders[order]);
}

static int mask_reclaim_show(struct seq_file *m, void *v)
{
	seq_printf(m, "%d\n", READ_ONCE(g_mask_reclaim_enabled) ? 1 : 0);
	return 0;
}

static int mask_reclaim_open(struct inode *inode, struct file *file)
{
	return single_open(file, mask_reclaim_show, NULL);
}

static ssize_t mask_reclaim_write(struct file *file, const char __user *buf,
				  size_t count, loff_t *ppos)
{
	int val, ret;

	ret = parse_int_user(buf, count, &val);
	if (ret)
		return ret;
	if (val != 0 && val != 1)
		return -EINVAL;
	mutex_lock(&mask_reclaim_lock);
	if (kopt_exiting) {
		mutex_unlock(&mask_reclaim_lock);
		return -ENODEV;
	}
	if (val) {
		if (!gfp_hook_registered) {
			ret = register_trace_android_vh_customize_alloc_gfp(
				vh_customize_alloc_gfp, NULL);
			if (ret) {
				mutex_unlock(&mask_reclaim_lock);
				return ret;
			}
			gfp_hook_registered = true;
		}
		WRITE_ONCE(g_mask_reclaim_enabled, true);
		static_branch_enable(&costly_alloc_mask_reclaim);
	} else {
		WRITE_ONCE(g_mask_reclaim_enabled, false);
		static_branch_disable(&costly_alloc_mask_reclaim);
		if (gfp_hook_registered) {
			gfp_hook_registered = false;
			unregister_trace_android_vh_customize_alloc_gfp(
				vh_customize_alloc_gfp, NULL);
			tracepoint_synchronize_unregister();
		}
	}
	mutex_unlock(&mask_reclaim_lock);
	return count;
}

static const struct proc_ops mask_reclaim_ops = {
	.proc_open	= mask_reclaim_open,
	.proc_read	= seq_read,
	.proc_write	= mask_reclaim_write,
	.proc_lseek	= seq_lseek,
	.proc_release	= single_release,
};

static int mask_kswapd_show(struct seq_file *m, void *v)
{
	seq_printf(m, "%d\n", READ_ONCE(g_mask_kswapd_reclaim_status));
	return 0;
}

static int mask_kswapd_open(struct inode *inode, struct file *file)
{
	return single_open(file, mask_kswapd_show, NULL);
}

static ssize_t mask_kswapd_write(struct file *file, const char __user *buf,
				 size_t count, loff_t *ppos)
{
	int val, ret;

	ret = parse_int_user(buf, count, &val);
	if (ret)
		return ret;
	if (val < 0 || val > 1)
		return -EINVAL;
	WRITE_ONCE(g_mask_kswapd_reclaim_status, val);
	return count;
}

static const struct proc_ops mask_kswapd_ops = {
	.proc_open	= mask_kswapd_open,
	.proc_read	= seq_read,
	.proc_write	= mask_kswapd_write,
	.proc_lseek	= seq_lseek,
	.proc_release	= single_release,
};

static int slowpath_orders_show(struct seq_file *m, void *v)
{
	unsigned int i;

	seq_puts(m, "order\tcount\n");
	for (i = 0; i < NR_PAGE_ORDERS; i++)
		seq_printf(m, "%u\t%lld\n", i, atomic64_read(&slowpath_orders[i]));
	seq_printf(m, "masked_reclaim\t%lld\nmasked_kswapd\t%lld\n",
		   atomic64_read(&masked_reclaim_cnt),
		   atomic64_read(&masked_kswapd_cnt));
	return 0;
}

static void apply_kswapd_affinity(bool restore_all)
{
	pg_data_t *pgdat = NODE_DATA(0);
	struct cpumask mask;
	unsigned int cpu, min_max_freq = UINT_MAX, max_freq = 0;
	unsigned int mode = restore_all ? 0U : READ_ONCE(kswapd_cpu_mode);
	int prime_cpu = -1;
	bool found_policy = false;

	if (!pgdat)
		return;
	cpumask_copy(&mask, cpumask_of_node(pgdat->node_id));
	if (mode == 1U || mode == 2U) {
		for_each_possible_cpu(cpu) {
			struct cpufreq_policy *pol = cpufreq_cpu_get(cpu);

			if (!pol)
				continue;
			found_policy = true;
			if (pol->cpuinfo.max_freq && pol->cpuinfo.max_freq < min_max_freq)
				min_max_freq = pol->cpuinfo.max_freq;
			if (pol->cpuinfo.max_freq > max_freq) {
				max_freq = pol->cpuinfo.max_freq;
				prime_cpu = (int)cpu;
			}
			cpufreq_cpu_put(pol);
		}
		if (mode == 1U) {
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
		} else if (prime_cpu >= 0 && max_freq > min_max_freq) {
			cpumask_clear_cpu(prime_cpu, &mask);
		} else if (!found_policy) {
			unsigned long min_cap = ULONG_MAX, max_cap = 0;
			int cap_prime = -1;

			for_each_possible_cpu(cpu) {
				unsigned long cap = arch_scale_cpu_capacity(cpu);

				if (cap && cap < min_cap)
					min_cap = cap;
				if (cap > max_cap) {
					max_cap = cap;
					cap_prime = (int)cpu;
				}
			}
			if (cap_prime >= 0 && max_cap > min_cap)
				cpumask_clear_cpu(cap_prime, &mask);
			else if (nr_cpu_ids == 8 && cpu_possible(7))
				cpumask_clear_cpu(7, &mask);
		}
	}
	if (cpumask_empty(&mask))
		return;

	{
		struct task_struct *kswapd;

		pgdat_kswapd_lock(pgdat);
		kswapd = pgdat->kswapd;
		if (kswapd)
			get_task_struct(kswapd);
		pgdat_kswapd_unlock(pgdat);

		if (kswapd) {
			set_cpus_allowed_ptr(kswapd, &mask);
			put_task_struct(kswapd);
		}
	}
}

static int cpu_mode_show(struct seq_file *m, void *v)
{
	pg_data_t *pgdat = NODE_DATA(0);

	seq_printf(m, "mode: %u\n", READ_ONCE(kswapd_cpu_mode));
	if (pgdat) {
		pgdat_kswapd_lock(pgdat);
		if (pgdat->kswapd)
			seq_printf(m, "cpus: %*pbl\n",
				   cpumask_pr_args(pgdat->kswapd->cpus_ptr));
		pgdat_kswapd_unlock(pgdat);
	}
	return 0;
}

static int cpu_mode_open(struct inode *inode, struct file *file)
{
	return single_open(file, cpu_mode_show, NULL);
}

static ssize_t cpu_mode_write(struct file *file, const char __user *buf,
			      size_t count, loff_t *ppos)
{
	int val, ret;

	ret = parse_int_user(buf, count, &val);
	if (ret)
		return ret;
	if (val < 0 || val > 2)
		return -EINVAL;
	WRITE_ONCE(kswapd_cpu_mode, (unsigned int)val);
	apply_kswapd_affinity(false);
	return count;
}

static const struct proc_ops cpu_mode_ops = {
	.proc_open	= cpu_mode_open,
	.proc_read	= seq_read,
	.proc_write	= cpu_mode_write,
	.proc_lseek	= seq_lseek,
	.proc_release	= single_release,
};

static int __init oplus_kswapd_opt_init(void)
{
	int ret;

	if (!oplus_mem_proc_dir)
		return -ENOENT;

	ret = register_trace_android_vh_alloc_pages_slowpath_end(
		vh_alloc_pages_slowpath_end, NULL);
	if (ret)
		return ret;

	mask_reclaim_entry = proc_create("costly_alloc_mask_reclaim", 0660,
					 oplus_mem_proc_dir, &mask_reclaim_ops);
	mask_kswapd_entry = proc_create("mask_kswapd_reclaim", 0660,
					oplus_mem_proc_dir, &mask_kswapd_ops);
	slowpath_entry = proc_create_single("kswapd_slowpath_orders", 0444,
					    oplus_mem_proc_dir,
					    slowpath_orders_show);
	cpu_mode_entry = proc_create("kswapd_cpu_mode", 0660,
				     oplus_mem_proc_dir, &cpu_mode_ops);
	if (!mask_reclaim_entry || !mask_kswapd_entry || !slowpath_entry ||
	    !cpu_mode_entry) {
		ret = -ENOMEM;
		goto err_proc;
	}
	proc_set_user(mask_reclaim_entry, GLOBAL_ROOT_UID, KGIDT_INIT(1000));
	proc_set_user(mask_kswapd_entry, GLOBAL_ROOT_UID, KGIDT_INIT(1000));
	proc_set_user(cpu_mode_entry, GLOBAL_ROOT_UID, KGIDT_INIT(1000));
	apply_kswapd_affinity(false);
	return 0;

err_proc:
	proc_remove(cpu_mode_entry);
	proc_remove(slowpath_entry);
	proc_remove(mask_kswapd_entry);
	proc_remove(mask_reclaim_entry);
	unregister_trace_android_vh_alloc_pages_slowpath_end(
		vh_alloc_pages_slowpath_end, NULL);
	mutex_lock(&mask_reclaim_lock);
	kopt_exiting = true;
	WRITE_ONCE(g_mask_reclaim_enabled, false);
	static_branch_disable(&costly_alloc_mask_reclaim);
	if (gfp_hook_registered) {
		gfp_hook_registered = false;
		unregister_trace_android_vh_customize_alloc_gfp(
			vh_customize_alloc_gfp, NULL);
	}
	mutex_unlock(&mask_reclaim_lock);
	tracepoint_synchronize_unregister();
	return ret;
}

static void __exit oplus_kswapd_opt_exit(void)
{
	apply_kswapd_affinity(true);
	proc_remove(cpu_mode_entry);
	proc_remove(slowpath_entry);
	proc_remove(mask_kswapd_entry);
	proc_remove(mask_reclaim_entry);
	unregister_trace_android_vh_alloc_pages_slowpath_end(
		vh_alloc_pages_slowpath_end, NULL);
	mutex_lock(&mask_reclaim_lock);
	kopt_exiting = true;
	WRITE_ONCE(g_mask_reclaim_enabled, false);
	static_branch_disable(&costly_alloc_mask_reclaim);
	if (gfp_hook_registered) {
		gfp_hook_registered = false;
		unregister_trace_android_vh_customize_alloc_gfp(
			vh_customize_alloc_gfp, NULL);
	}
	mutex_unlock(&mask_reclaim_lock);
	tracepoint_synchronize_unregister();
}

module_init(oplus_kswapd_opt_init);
module_exit(oplus_kswapd_opt_exit);

MODULE_SOFTDEP("pre: oplus_bsp_mm_osvelte");
MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("OPlus kswapd_opt delta (costly alloc mask + slowpath order stats)");
