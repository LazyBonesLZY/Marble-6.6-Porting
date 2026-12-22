// SPDX-License-Identifier: GPL-2.0-only
/*
 * Marble P2 OPlus proactive_compact (/proc/oplus_mem/fragmentation_index)
 * + live kcompactd watermark tuning via android_vh_proactive_compact_wmark_high.
 * Uses Linux 6.6 NR_PAGE_ORDERS (no redefined MAX_ORDER=11).
 */
#include <linux/cpufreq.h>
#include <linux/cpumask.h>
#include <linux/cred.h>
#include <linux/marble_mm_osvelte.h>
#include <linux/math64.h>
#include <linux/mm.h>
#include <linux/mmzone.h>
#include <linux/module.h>
#include <linux/proc_fs.h>
#include <linux/sched/task.h>
#include <linux/seq_file.h>
#include <linux/uaccess.h>
#include <trace/hooks/compaction.h>

static unsigned int g_compaction_hpage_order = 4;
static unsigned int g_compaction_proactiveness = 20;
static bool kcompactd_little_pin = true;
static struct proc_dir_entry *frag_entry;

module_param_named(compaction_hpage_order, g_compaction_hpage_order, uint, 0644);
module_param_named(compaction_proactiveness, g_compaction_proactiveness, uint, 0644);
module_param(kcompactd_little_pin, bool, 0644);

static unsigned int extfrag_for_order(struct zone *zone, unsigned int suitable_order)
{
	unsigned int order;
	unsigned long free_pages = 0, suitable = 0;

	if (suitable_order >= NR_PAGE_ORDERS)
		suitable_order = NR_PAGE_ORDERS - 1;
	for (order = 0; order < NR_PAGE_ORDERS; order++) {
		unsigned long blocks = data_race(zone->free_area[order].nr_free);

		free_pages += blocks << order;
		if (order >= suitable_order)
			suitable += blocks << (order - suitable_order);
	}
	if (!free_pages)
		return 0;
	return div_u64((free_pages - (suitable << suitable_order)) * 100ULL, free_pages);
}

static unsigned int node_frag_score(pg_data_t *pgdat)
{
	unsigned int score = 0;
	int zid;

	for (zid = 0; zid < MAX_NR_ZONES; zid++) {
		struct zone *z = &pgdat->node_zones[zid];
		unsigned long weighted;

		if (!populated_zone(z))
			continue;
		weighted = z->present_pages * extfrag_for_order(z, READ_ONCE(g_compaction_hpage_order));
		score += div64_ul(weighted, pgdat->node_present_pages + 1);
	}
	return score;
}

static unsigned int frag_wmark_high(void)
{
	unsigned int proact = min(READ_ONCE(g_compaction_proactiveness), 100U);
	unsigned int low = max(100U - proact, 5U);

	return min(low + 10U, 100U);
}

static void vh_proactive_wmark_high(void *unused, int *wmark_high)
{
	if (!wmark_high)
		return;
	if (marble_osvelte_test_scene(MM_SCENE_DISPLAY_OFF)) {
		*wmark_high = 100;
		return;
	}
	*wmark_high = (int)frag_wmark_high();
}

static int frag_show(struct seq_file *m, void *unused)
{
	pg_data_t *pgdat = NODE_DATA(0);
	int is_frag = node_frag_score(pgdat) > frag_wmark_high() ? 1 : 0;

	seq_printf(m, "%d %u %u\n", is_frag,
		   READ_ONCE(g_compaction_hpage_order),
		   READ_ONCE(g_compaction_proactiveness));
	return 0;
}

static int frag_open(struct inode *inode, struct file *file)
{
	return single_open(file, frag_show, NULL);
}

static ssize_t frag_write(struct file *file, const char __user *buf, size_t count, loff_t *pos)
{
	char text[128];
	unsigned long val;

	if (!uid_eq(current_uid(), GLOBAL_ROOT_UID) && !uid_eq(current_uid(), KUIDT_INIT(1000)))
		return -EPERM;
	if (!count || count >= sizeof(text))
		return -EINVAL;
	if (copy_from_user(text, buf, count))
		return -EFAULT;
	if (memchr(text, '\0', count))
		return -EINVAL;
	text[count] = '\0';
	{
		char *cursor = strim(text);
		char *tok;
		unsigned int new_order = READ_ONCE(g_compaction_hpage_order);
		unsigned int new_proact = READ_ONCE(g_compaction_proactiveness);
		bool matched = false;

		while ((tok = strsep(&cursor, " \t\n,;")) != NULL) {
			if (!*tok)
				continue;
			if (!strncmp(tok, "compaction_hpage_order=",
				     strlen("compaction_hpage_order="))) {
				if (kstrtoul(tok + strlen("compaction_hpage_order="), 10, &val) ||
				    val >= NR_PAGE_ORDERS)
					return -EINVAL;
				new_order = (unsigned int)val;
				matched = true;
			} else if (!strncmp(tok, "compaction_proactiveness=",
					    strlen("compaction_proactiveness="))) {
				if (kstrtoul(tok + strlen("compaction_proactiveness="), 10, &val) ||
				    val > 100)
					return -EINVAL;
				new_proact = (unsigned int)val;
				matched = true;
			} else {
				return -EINVAL;
			}
		}
		if (!matched)
			return -EINVAL;
		WRITE_ONCE(g_compaction_hpage_order, new_order);
		WRITE_ONCE(g_compaction_proactiveness, new_proact);
		return count;
	}
}

static const struct proc_ops frag_ops = {
	.proc_open = frag_open,
	.proc_read = seq_read,
	.proc_write = frag_write,
	.proc_lseek = seq_lseek,
	.proc_release = single_release,
};

static void apply_kcompactd_affinity(bool restore_all)
{
	pg_data_t *pgdat = NODE_DATA(0);
	struct task_struct *kcompactd = pgdat ? READ_ONCE(pgdat->kcompactd) : NULL;
	struct cpumask mask;
	unsigned int cpu, min_max_freq = UINT_MAX;
	bool found_policy = false;

	if (!kcompactd)
		return;
	get_task_struct(kcompactd);
	if (restore_all || !READ_ONCE(kcompactd_little_pin)) {
		set_cpus_allowed_ptr(kcompactd, cpumask_of_node(pgdat->node_id));
		put_task_struct(kcompactd);
		return;
	}
	for_each_possible_cpu(cpu) {
		struct cpufreq_policy *pol = cpufreq_cpu_get(cpu);

		if (!pol)
			continue;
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
	if (!cpumask_empty(&mask))
		set_cpus_allowed_ptr(kcompactd, &mask);
	put_task_struct(kcompactd);
}

static int __init marble_proactive_init(void)
{
	int ret;

	ret = register_trace_android_vh_proactive_compact_wmark_high(vh_proactive_wmark_high, NULL);
	if (ret)
		return ret;
	if (oplus_mem_proc_dir) {
		frag_entry = proc_create("fragmentation_index", 0660, oplus_mem_proc_dir, &frag_ops);
		if (frag_entry)
			proc_set_user(frag_entry, GLOBAL_ROOT_UID, KGIDT_INIT(1000));
	}
	apply_kcompactd_affinity(false);
	return 0;
}

static void __exit marble_proactive_exit(void)
{
	apply_kcompactd_affinity(true);
	proc_remove(frag_entry);
	frag_entry = NULL;
	unregister_trace_android_vh_proactive_compact_wmark_high(vh_proactive_wmark_high, NULL);
	tracepoint_synchronize_unregister();
}

module_init(marble_proactive_init);
module_exit(marble_proactive_exit);
MODULE_LICENSE("GPL v2");
MODULE_DESCRIPTION("Marble ColorOS proactive compaction index and watermark hook");
