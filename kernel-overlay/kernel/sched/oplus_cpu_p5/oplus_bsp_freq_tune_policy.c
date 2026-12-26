// SPDX-License-Identifier: GPL-2.0-only
/*
 * Marble /proc/oplus_cpu/inefficient frequency tune policy.
 * Uses oplus_uad_proc_dir() from oplus_bsp_uad.ko so /proc/oplus_cpu is never
 * duplicated and unload order is strictly enforced. Uses native Linux 6.6
 * CPUFREQ_INEFFICIENT_FREQ.
 */
#include <linux/cpu.h>
#include <linux/cpufreq.h>
#include <linux/cpumask.h>
#include <linux/cred.h>
#include <linux/marble_sa.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/proc_fs.h>
#include <linux/seq_file.h>
#include <linux/slab.h>
#include <linux/uaccess.h>

#define FTP_MAX_ENTRIES	16

struct ftp_entry {
	unsigned int cpu;
	unsigned long freq;
	cpumask_t related;
	bool we_set;
};

static DEFINE_MUTEX(ftp_lock);
static struct ftp_entry ftp_entries[FTP_MAX_ENTRIES];
static int ftp_num_entries;
static struct proc_dir_entry *ftp_entry;

static bool ftp_privileged(void)
{
	return uid_eq(current_uid(), GLOBAL_ROOT_UID) ||
	       uid_eq(current_uid(), KUIDT_INIT(1000));
}

static struct cpufreq_policy *ftp_get_policy(unsigned int cpu,
					     const cpumask_t *related)
{
	struct cpufreq_policy *pol = cpufreq_cpu_get(cpu);
	int c;

	if (pol)
		return pol;
	if (related) {
		for_each_cpu_and(c, related, cpu_online_mask) {
			pol = cpufreq_cpu_get(c);
			if (pol)
				return pol;
		}
	}
	for_each_online_cpu(c) {
		pol = cpufreq_cpu_get(c);
		if (!pol)
			continue;
		if (cpumask_test_cpu(cpu, pol->related_cpus))
			return pol;
		cpufreq_cpu_put(pol);
	}
	return NULL;
}

static bool ftp_has_opp(unsigned int cpu, unsigned long freq)
{
	struct cpufreq_policy *pol = ftp_get_policy(cpu, NULL);
	struct cpufreq_frequency_table *pos;
	bool found = false;

	if (!pol)
		return false;
	down_read(&pol->rwsem);
	if (pol->freq_table_sorted != CPUFREQ_TABLE_UNSORTED && pol->freq_table) {
		cpufreq_for_each_valid_entry(pos, pol->freq_table) {
			if (pos->frequency == freq) {
				found = true;
				break;
			}
		}
	}
	up_read(&pol->rwsem);
	cpufreq_cpu_put(pol);
	return found;
}

static int ftp_set_inefficient(unsigned int cpu, unsigned long freq,
			       cpumask_t *related, bool *we_set)
{
	struct cpufreq_policy *pol = ftp_get_policy(cpu, NULL);
	struct cpufreq_frequency_table *pos;

	*we_set = false;
	if (!pol)
		return -EINVAL;
	down_write(&pol->rwsem);
	if (pol->freq_table_sorted == CPUFREQ_TABLE_UNSORTED || !pol->freq_table) {
		up_write(&pol->rwsem);
		cpufreq_cpu_put(pol);
		return -EINVAL;
	}
	cpufreq_for_each_valid_entry(pos, pol->freq_table) {
		if (pos->frequency == freq) {
			if (!(pos->flags & CPUFREQ_INEFFICIENT_FREQ)) {
				pos->flags |= CPUFREQ_INEFFICIENT_FREQ;
				*we_set = true;
			}
			pol->efficiencies_available = true;
			cpumask_copy(related, pol->related_cpus);
			up_write(&pol->rwsem);
			cpufreq_cpu_put(pol);
			return 0;
		}
	}
	up_write(&pol->rwsem);
	cpufreq_cpu_put(pol);
	return -EINVAL;
}

static void ftp_clear_inefficient(const struct ftp_entry *e)
{
	struct cpufreq_policy *pol = ftp_get_policy(e->cpu, &e->related);
	struct cpufreq_frequency_table *pos;
	bool any = false;

	if (!pol)
		return;
	down_write(&pol->rwsem);
	if (pol->freq_table_sorted != CPUFREQ_TABLE_UNSORTED && pol->freq_table) {
		cpufreq_for_each_valid_entry(pos, pol->freq_table) {
			if (pos->frequency == e->freq)
				pos->flags &= ~CPUFREQ_INEFFICIENT_FREQ;
			if (pos->flags & CPUFREQ_INEFFICIENT_FREQ)
				any = true;
		}
		pol->efficiencies_available = any;
	}
	up_write(&pol->rwsem);
	cpufreq_cpu_put(pol);
}

static void ftp_clear_all_locked(void)
{
	int i;

	for (i = 0; i < ftp_num_entries; i++) {
		if (ftp_entries[i].we_set)
			ftp_clear_inefficient(&ftp_entries[i]);
	}
	ftp_num_entries = 0;
}

static ssize_t ftp_write(struct file *file, const char __user *buf,
			 size_t count, loff_t *ppos)
{
	char kbuf[192], *next, *token;
	struct ftp_entry staged[FTP_MAX_ENTRIES];
	int n = 0, ret = 0, i;

	if (!ftp_privileged())
		return -EPERM;
	if (!count || count >= sizeof(kbuf))
		return -EINVAL;
	if (copy_from_user(kbuf, buf, count))
		return -EFAULT;
	if (memchr(kbuf, '\0', count))
		return -EINVAL;
	kbuf[count] = '\0';

	next = strim(kbuf);
	if (!*next)
		return -EINVAL;

	while ((token = strsep(&next, ",")) != NULL) {
		char *cpu_str, *freq_str;
		unsigned int cpu;
		unsigned long freq;

		token = strim(token);
		if (!*token)
			continue;
		if (n >= FTP_MAX_ENTRIES)
			return -ENOSPC;
		freq_str = token;
		cpu_str = strsep(&freq_str, ":");
		if (!cpu_str || !freq_str)
			return -EINVAL;
		if (kstrtouint(cpu_str, 10, &cpu) || cpu >= nr_cpu_ids || !cpu_possible(cpu))
			return -EINVAL;
		if (kstrtoul(freq_str, 10, &freq) || !freq)
			return -EINVAL;
		staged[n].cpu = cpu;
		staged[n].freq = freq;
		n++;
	}

	if (!n)
		return -EINVAL;

	cpus_read_lock();
	for (i = 0; i < n; i++) {
		if (ftp_has_opp(staged[i].cpu, staged[i].freq))
			break;
	}
	if (i == n) {
		cpus_read_unlock();
		return -EINVAL;
	}

	mutex_lock(&ftp_lock);
	ftp_clear_all_locked();
	for (i = 0; i < n; i++) {
		bool we_set = false;

		cpumask_clear(&staged[i].related);
		if (ftp_set_inefficient(staged[i].cpu, staged[i].freq,
					&staged[i].related, &we_set)) {
			pr_warn_ratelimited("freq_tune_policy: cpu%u freq=%lu not found\n",
					    staged[i].cpu, staged[i].freq);
			continue;
		}
		staged[i].we_set = we_set;
		ftp_entries[ftp_num_entries++] = staged[i];
	}
	if (n && !ftp_num_entries)
		ret = -EINVAL;
	mutex_unlock(&ftp_lock);
	cpus_read_unlock();
	return ret ? ret : (ssize_t)count;
}

static int ftp_show(struct seq_file *m, void *v)
{
	int i;

	if (!ftp_privileged())
		return -EPERM;
	mutex_lock(&ftp_lock);
	for (i = 0; i < ftp_num_entries; i++) {
		seq_printf(m, "%u:%lu%s", ftp_entries[i].cpu, ftp_entries[i].freq,
			   (i == ftp_num_entries - 1) ? "\n" : ",");
	}
	mutex_unlock(&ftp_lock);
	return 0;
}

static int ftp_open(struct inode *inode, struct file *file)
{
	return single_open(file, ftp_show, NULL);
}

static const struct proc_ops ftp_fops = {
	.proc_open = ftp_open,
	.proc_read = seq_read,
	.proc_write = ftp_write,
	.proc_lseek = seq_lseek,
	.proc_release = single_release,
};

static int __init ftp_init(void)
{
	struct proc_dir_entry *parent = oplus_uad_proc_dir();

	if (!parent)
		return -ENODEV;
	ftp_entry = proc_create("inefficient", 0660, parent, &ftp_fops);
	if (!ftp_entry)
		return -ENOMEM;
	proc_set_user(ftp_entry, GLOBAL_ROOT_UID, KGIDT_INIT(1000));
	return 0;
}

static void __exit ftp_exit(void)
{
	proc_remove(ftp_entry);
	ftp_entry = NULL;
	cpus_read_lock();
	mutex_lock(&ftp_lock);
	ftp_clear_all_locked();
	mutex_unlock(&ftp_lock);
	cpus_read_unlock();
}

module_init(ftp_init);
module_exit(ftp_exit);
MODULE_SOFTDEP("pre: sched-walt oplus_bsp_uad");
MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("Marble ColorOS /proc/oplus_cpu/inefficient frequency policy");
